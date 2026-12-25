"""
freeline CLI.

Commands:
    freeline status            # pretty table of all providers/keys
    freeline status --json     # same, machine-readable
    freeline providers         # just list providers from the registry
    freeline tail              # live view, refreshes every N seconds
    freeline proxy             # start the OpenAI-compatible proxy

Reads the state file in read-only mode where it can — you can inspect
quota while the proxy is running or stopped.
"""

from __future__ import annotations

import argparse
import json
import os
import sys
import time
from pathlib import Path

from freeline._core import Gateway, WindowKind
from freeline.registry import load_registry, install_registry


DEFAULT_STATE  = os.environ.get("FREELINE_STATE",    str(Path.home() / ".freeline" / "state.bin"))
DEFAULT_REG    = os.environ.get("FREELINE_REGISTRY", str(Path(__file__).parent.parent.parent / "providers" / "registry.yaml"))


def _ensure_state_dir(path: str) -> None:
    Path(path).parent.mkdir(parents=True, exist_ok=True)


def _init_gateway() -> Gateway:
    _ensure_state_dir(DEFAULT_STATE)
    gw = Gateway(DEFAULT_STATE)
    if Path(DEFAULT_REG).exists():
        try:
            providers = load_registry(DEFAULT_REG)
            install_registry(gw, providers)
        except Exception as e:
            print(f"warning: registry load failed: {e}", file=sys.stderr)
    return gw


def _render_status_table(snap: dict) -> None:
    try:
        from rich.console import Console
        from rich.table import Table
    except ImportError:
        _render_status_plain(snap)
        return

    console = Console()
    if not snap["providers"]:
        console.print("[yellow]no providers registered — set API keys in your env and retry[/yellow]")
        return

    table = Table(title="freeline — quota status", show_lines=False, expand=False)
    table.add_column("provider", style="cyan", no_wrap=True, min_width=14)
    table.add_column("key",      no_wrap=True, min_width=12)
    table.add_column("class",    justify="right")
    table.add_column("inflt",    justify="right")
    table.add_column("RPM",      justify="right", min_width=10)
    table.add_column("RPD",      justify="right", min_width=12)
    table.add_column("TPM",      justify="right", min_width=14)
    table.add_column("MONTH",    justify="right", min_width=10)
    table.add_column("reqs",     justify="right")
    table.add_column("429s",     justify="right")

    for p in snap["providers"]:
        for k in p["keys"]:
            w = k["windows"]
            row = [
                p["name"], k["label"], str(p["equiv_class"]),
                str(k["in_flight"]),
                _window_cell(w.get("RPM")),
                _window_cell(w.get("RPD")),
                _window_cell(w.get("TPM")),
                _window_cell(w.get("MONTH")),
                str(k["total_requests"]),
                str(k["total_429s"]),
            ]
            if k["disabled_until_ns"] > time.time_ns():
                row = [f"[red]{c}[/red]" if not c.startswith("[") else c for c in row]
            table.add_row(*row)
    console.print(table)


def _window_cell(w: dict | None) -> str:
    if not w:
        return "-"
    used = w["cap"] - w["tokens"]
    pct = int((used / w["cap"]) * 100) if w["cap"] else 0
    s = f"{w['tokens']}/{w['cap']}"
    if pct >= 80:
        return f"[red]{s}[/red]"
    if pct >= 50:
        return f"[yellow]{s}[/yellow]"
    return s


def _render_status_plain(snap: dict) -> None:
    if not snap["providers"]:
        print("no providers registered")
        return
    print(f"{'provider':<20} {'key':<20} {'class':>5} {'inflt':>5} {'RPM':>12} {'RPD':>14} {'TPM':>14} {'reqs':>7} {'429s':>6}")
    for p in snap["providers"]:
        for k in p["keys"]:
            w = k["windows"]
            def cell(wi):
                if not wi: return "-"
                return f"{wi['tokens']}/{wi['cap']}"
            print(f"{p['name']:<20} {k['label']:<20} {p['equiv_class']:>5} {k['in_flight']:>5} "
                  f"{cell(w.get('RPM')):>12} {cell(w.get('RPD')):>14} {cell(w.get('TPM')):>14} "
                  f"{k['total_requests']:>7} {k['total_429s']:>6}")


# ---- commands ----

def cmd_status(args):
    gw = _init_gateway()
    try:
        snap = gw.snapshot()
        if args.json:
            print(json.dumps(snap, indent=2))
        else:
            _render_status_table(snap)
    finally:
        gw.close()


def cmd_providers(args):
    if not Path(DEFAULT_REG).exists():
        print(f"no registry at {DEFAULT_REG}", file=sys.stderr)
        sys.exit(1)
    providers = load_registry(DEFAULT_REG)
    for p in providers:
        have_key = "*" if p.api_key else " "
        print(f"  {have_key}  {p.name:<24} class={p.equiv_class}  key={p.api_key_env}")


def cmd_tail(args):
    gw = _init_gateway()
    try:
        while True:
            # Clear screen (ANSI). On terminals that don't honor it, just scrolls.
            print("\033[2J\033[H", end="")
            print(f"freeline — live  ({time.strftime('%H:%M:%S')})  — ctrl-c to exit")
            _render_status_table(gw.snapshot())
            time.sleep(args.interval)
    except KeyboardInterrupt:
        pass
    finally:
        gw.close()


def cmd_proxy(args):
    from freeline.proxy import run_proxy
    gw = _init_gateway()
    try:
        run_proxy(gw, host=args.host, port=args.port)
    finally:
        gw.close()


def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(prog="freeline", description="free-tier API quota gateway")
    sub = p.add_subparsers(dest="cmd", required=True)

    sp = sub.add_parser("status", help="show quota table")
    sp.add_argument("--json", action="store_true", help="output as JSON")
    sp.set_defaults(func=cmd_status)

    sp = sub.add_parser("providers", help="list providers from the registry")
    sp.set_defaults(func=cmd_providers)

    sp = sub.add_parser("tail", help="live-refresh status until ctrl-c")
    sp.add_argument("--interval", type=float, default=1.0, help="refresh seconds (default 1.0)")
    sp.set_defaults(func=cmd_tail)

    sp = sub.add_parser("proxy", help="start the OpenAI-compatible proxy")
    sp.add_argument("--host", default="127.0.0.1")
    sp.add_argument("--port", type=int, default=8080)
    sp.set_defaults(func=cmd_proxy)

    args = p.parse_args(argv)
    args.func(args)
    return 0


if __name__ == "__main__":
    sys.exit(main())
