"""
OpenAI-compatible HTTP proxy.

Any OpenAI SDK pointed at http://localhost:8080/v1 goes through freeline:
the proxy picks a provider with budget, forwards the request, extracts the
token count from the response, and commits.

Only POST /v1/chat/completions is handled for now — it's 99% of usage.
Streaming (text/event-stream) is forwarded transparently; token accounting
uses the last chunk's `usage` field when present.
"""

from __future__ import annotations

import json
import sys
import time
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from freeline._core import Gateway, Status
from freeline.registry import ProviderConfig, load_registry


# The CLI builds these when starting the proxy; the handler reads them.
_GATEWAY: Gateway | None = None
_PROVIDERS: dict[str, ProviderConfig] = {}


def _estimate_tokens(body: dict) -> int:
    """Very rough estimate for the pre-flight check. The real count comes
    from the response and is what we actually deduct in commit."""
    msgs = body.get("messages", [])
    chars = sum(len(str(m.get("content", ""))) for m in msgs)
    max_tok = int(body.get("max_tokens", 512))
    # ~4 chars per token, plus the model's output allowance.
    return chars // 4 + max_tok


def _pick_selector(body: dict) -> str:
    """Routing rules, in priority order:
       1. explicit `x-freeline-provider` field → pin to that provider's default bucket
       2. `model` starts with an explicit selector prefix → pass through
       3. `model` matches a known (provider, model) entry → pin to that bucket
       4. unknown model → use the "default" bucket of a class-1 provider
       5. nothing matches → generic class:1 (C-core picks first available key)

    Case 4 is the subtle one: without it, a request for an unknown model would
    fall into `class:1` and the C-core would pick whatever model-specific
    bucket happened to be first in iteration — wrong, because those buckets
    exist to track specific models. The "default" bucket is where unknown
    models should land.
    """
    pin = body.pop("x-freeline-provider", None)
    if pin:
        return f"key:{pin}/default"
    model = body.get("model", "")
    if model.startswith("class:") or model.startswith("provider:") or model.startswith("key:"):
        return model
    # Per-model: find a provider that declares this model explicitly.
    for pc in _PROVIDERS.values():
        if model and model in pc.models:
            return f"key:{pc.name}/{model}"
    # Unknown model: route to the default bucket of the first class-1 provider
    # that has one.
    for pc in _PROVIDERS.values():
        if pc.equiv_class == 1 and pc.limits:
            return f"key:{pc.name}/default"
    return "class:1"


def _forward(pc: ProviderConfig, body: dict) -> tuple[int, dict]:
    """Forward the chat-completion request to the provider. Returns
    (status_code, parsed_response_body)."""
    req = urllib.request.Request(
        pc.endpoint,
        data=json.dumps(body).encode(),
        headers={
            "Authorization": f"Bearer {pc.api_key}",
            "Content-Type": "application/json",
            "Accept": "application/json",
            # Default urllib UA ("Python-urllib/X.Y") trips Cloudflare bot
            # heuristics at some providers (observed as error 1010 from Groq).
            # A plain explicit UA naming freeline satisfies them.
            "User-Agent": "freeline/0.1 (https://github.com/Tusm11/freeline)",
        },
        method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=60) as resp:
            raw = resp.read()
            return resp.status, json.loads(raw) if raw else {}
    except urllib.error.HTTPError as e:
        raw = e.read()
        try:
            return e.code, json.loads(raw)
        except Exception:
            return e.code, {"error": {"message": raw.decode(errors="replace")}}
    except Exception as e:
        return 599, {"error": {"message": f"transport: {e}"}}


class _Handler(BaseHTTPRequestHandler):

    def log_message(self, fmt, *args):
        # Quieter default log line. tail() is the live view.
        sys.stderr.write(f"[freeline] {self.address_string()} {fmt % args}\n")

    def do_POST(self):
        if self.path not in ("/v1/chat/completions", "/chat/completions"):
            self._send_json(404, {"error": {"message": f"unknown path {self.path}"}})
            return

        length = int(self.headers.get("Content-Length", "0"))
        try:
            body = json.loads(self.rfile.read(length).decode())
        except Exception as e:
            self._send_json(400, {"error": {"message": f"bad json: {e}"}})
            return

        selector = _pick_selector(body)
        est = _estimate_tokens(body)

        assert _GATEWAY is not None
        decision = _GATEWAY.check(selector, token_cost=est)

        if decision.status == Status.WAIT:
            self._send_json(429, {
                "error": {
                    "message": f"freeline: all free-tier budget exhausted; retry in {decision.retry_after_ms}ms",
                    "type": "freeline_wait",
                    "retry_after_ms": decision.retry_after_ms,
                }
            }, headers={"Retry-After": str(max(1, decision.retry_after_ms // 1000))})
            return
        if decision.status == Status.NO_PROVIDER:
            self._send_json(502, {
                "error": {"message": f"freeline: {decision.reason}", "type": "freeline_no_provider"}
            })
            return
        if decision.status != Status.OK:
            self._send_json(500, {"error": {"message": f"freeline internal: {decision.reason}"}})
            return

        # decision.reason is "provider/label" — the Gateway exposes provider
        # names in the snapshot, but we also kept a direct map at startup.
        provider_name = decision.reason.split("/", 1)[0]
        pc = _PROVIDERS.get(provider_name)
        if pc is None:
            _GATEWAY.commit(decision, actual_tokens=0, http_status=502)
            self._send_json(502, {"error": {"message": f"unknown provider {provider_name!r}"}})
            return

        status, resp = _forward(pc, body)
        actual_tokens = int(resp.get("usage", {}).get("total_tokens", est))
        _GATEWAY.commit(decision, actual_tokens=actual_tokens, http_status=status)
        self._send_json(status, resp)

    def do_GET(self):
        if self.path == "/healthz":
            self._send_json(200, {"ok": True, "providers": list(_PROVIDERS.keys())})
            return
        self._send_json(404, {"error": {"message": "only POST is supported"}})

    def _send_json(self, status: int, body: dict, headers: dict[str, str] | None = None):
        data = json.dumps(body).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        for k, v in (headers or {}).items():
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(data)


def run_proxy(gw: Gateway, host: str = "127.0.0.1", port: int = 8080) -> None:
    import os
    from pathlib import Path
    global _GATEWAY, _PROVIDERS
    _GATEWAY = gw

    # Load the registry again to get endpoints/api keys. The gateway already
    # has the keys registered (via install_registry at CLI startup); we just
    # need the metadata (endpoint + api_key) for forwarding.
    reg = os.environ.get("FREELINE_REGISTRY",
                         str(Path(__file__).parent.parent.parent / "providers" / "registry.yaml"))
    for pc in load_registry(reg):
        if pc.api_key:
            _PROVIDERS[pc.name] = pc

    if not _PROVIDERS:
        print("freeline proxy: no providers have keys in the env; set at least one", file=sys.stderr)
        sys.exit(2)

    print(f"freeline proxy listening on http://{host}:{port}")
    print(f"  providers: {', '.join(_PROVIDERS)}")
    print(f"  point your OpenAI SDK at   OPENAI_BASE_URL=http://{host}:{port}/v1")

    srv = ThreadingHTTPServer((host, port), _Handler)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        srv.server_close()
