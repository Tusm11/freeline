"""
ctypes bindings for libfreeline.so.

The C core holds all state (mmap'd file) and all mutation logic. Python is
a thin wrapper: convert native types, call in, convert results back.

The .so is located by searching, in order:
  1. $FREELINE_LIB env var (absolute path)
  2. Next to this file: ../../core/libfreeline.so  (dev layout)
  3. Installed location: freeline/_lib/libfreeline.so
"""

from __future__ import annotations

import ctypes
import enum
import hashlib
import os
from dataclasses import dataclass
from pathlib import Path


# ---- Enums (must match freeline.h exactly) ----

class WindowKind(enum.IntEnum):
    RPM = 0
    RPD = 1
    TPM = 2
    MONTH = 3


class Status(enum.IntEnum):
    OK = 0
    WAIT = 1
    DENIED = 2
    NO_PROVIDER = 3
    IO = 4


# ---- Constants (must match freeline.h exactly) ----

MAX_PROVIDERS = 64
MAX_KEYS = 8
NAME_LEN = 32
W_COUNT = 4


# ---- ctypes structs (layout mirrors freeline.h) ----

class _Window(ctypes.Structure):
    _fields_ = [
        ("cap", ctypes.c_uint64),
        ("tokens", ctypes.c_uint64),
        ("period_ns", ctypes.c_uint64),
        ("last_refill_ns", ctypes.c_uint64),
    ]


class _KeyState(ctypes.Structure):
    _fields_ = [
        ("label", ctypes.c_char * NAME_LEN),
        ("key_hash", ctypes.c_uint8 * 16),
        ("active", ctypes.c_uint8),
        ("_pad", ctypes.c_uint8 * 7),
        ("windows", _Window * W_COUNT),
        ("in_flight", ctypes.c_uint32),
        ("concurrent_cap", ctypes.c_uint32),
        ("disabled_until_ns", ctypes.c_uint64),
        ("total_requests", ctypes.c_uint64),
        ("total_429s", ctypes.c_uint64),
        ("last_used_ns", ctypes.c_uint64),
    ]


class _Provider(ctypes.Structure):
    _fields_ = [
        ("name", ctypes.c_char * NAME_LEN),
        ("num_keys", ctypes.c_uint32),
        ("equiv_class", ctypes.c_uint32),
        ("keys", _KeyState * MAX_KEYS),
    ]


class _State(ctypes.Structure):
    _fields_ = [
        ("magic", ctypes.c_uint32),
        ("version", ctypes.c_uint32),
        ("num_providers", ctypes.c_uint32),
        ("_reserved", ctypes.c_uint32),
        ("created_ns", ctypes.c_uint64),
        ("updated_ns", ctypes.c_uint64),
        ("providers", _Provider * MAX_PROVIDERS),
    ]


class _Decision(ctypes.Structure):
    _fields_ = [
        ("status", ctypes.c_int),
        ("provider_idx", ctypes.c_uint32),
        ("key_idx", ctypes.c_uint32),
        ("retry_after_ns", ctypes.c_uint64),
        ("reason", ctypes.c_char * 64),
    ]


# ---- lib loader ----

def _lib_name() -> str:
    import sys
    if sys.platform == "win32":  return "freeline.dll"
    if sys.platform == "darwin": return "libfreeline.dylib"
    return "libfreeline.so"


def _find_lib() -> str:
    env = os.environ.get("FREELINE_LIB")
    if env:
        return env
    here = Path(__file__).resolve().parent
    name = _lib_name()
    candidates = [
        here.parent.parent / "core" / name,  # dev layout
        here / "_lib" / name,                 # packaged
    ]
    for c in candidates:
        if c.exists():
            return str(c)
    raise FileNotFoundError(
        f"{name} not found. Build it with `make -C core` (POSIX) or "
        f"`nmake /f core\\nmake.mak` (Windows), or set FREELINE_LIB."
    )


_LIB = ctypes.CDLL(_find_lib())

# Function signatures
_LIB.freeline_open.argtypes = [ctypes.c_char_p]
_LIB.freeline_open.restype  = ctypes.c_int

_LIB.freeline_close.argtypes = []
_LIB.freeline_close.restype  = None

_LIB.freeline_register_provider.argtypes = [ctypes.c_char_p, ctypes.c_uint32]
_LIB.freeline_register_provider.restype  = ctypes.c_int

_LIB.freeline_register_key.argtypes = [
    ctypes.c_char_p,                   # provider
    ctypes.c_char_p,                   # label
    ctypes.c_uint8 * 16,               # hash
    ctypes.c_uint64 * W_COUNT,         # caps
    ctypes.c_uint64 * W_COUNT,         # periods_ns
    ctypes.c_uint32,                   # concurrent_cap
]
_LIB.freeline_register_key.restype = ctypes.c_int

_LIB.freeline_check.argtypes = [ctypes.c_char_p, ctypes.c_uint64]
_LIB.freeline_check.restype  = _Decision

_LIB.freeline_commit.argtypes = [
    ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint64, ctypes.c_int
]
_LIB.freeline_commit.restype = None

_LIB.freeline_snapshot.argtypes = [ctypes.POINTER(_State)]
_LIB.freeline_snapshot.restype  = ctypes.c_int


# ---- Public API ----

@dataclass
class Decision:
    status: Status
    provider_idx: int
    key_idx: int
    retry_after_ms: int
    reason: str

    @property
    def ok(self) -> bool:
        return self.status == Status.OK


class Gateway:
    """
    Front door to the quota engine. One per process.

    Typical use:
        gw = Gateway("/var/lib/freeline.state")
        gw.register_provider("groq", equiv_class=1)
        gw.register_key("groq", "groq-main", api_key,
                        caps={WindowKind.RPM: 30, WindowKind.RPD: 14400,
                              WindowKind.TPM: 6000})
        d = gw.check("groq", token_cost=250)
        if d.ok:
            try:
                resp = call_provider(...)
                gw.commit(d, actual_tokens=resp.usage.total_tokens, http_status=200)
            except HttpError as e:
                gw.commit(d, actual_tokens=0, http_status=e.status)
    """

    _DEFAULT_PERIODS_NS = {
        WindowKind.RPM:   60        * 10**9,
        WindowKind.RPD:   86400     * 10**9,
        WindowKind.TPM:   60        * 10**9,
        WindowKind.MONTH: 30 * 86400 * 10**9,  # period_ns unused for MONTH; kept nonzero
    }

    def __init__(self, state_path: str):
        rc = _LIB.freeline_open(state_path.encode())
        if rc != 0:
            raise RuntimeError(f"freeline_open failed for {state_path}")
        self._state_path = state_path

    def close(self):
        _LIB.freeline_close()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    # ---- registration ----

    def register_provider(self, name: str, equiv_class: int = 0) -> None:
        if _LIB.freeline_register_provider(name.encode(), equiv_class) != 0:
            raise RuntimeError(f"register_provider({name!r}) failed")

    def register_key(
        self,
        provider: str,
        label: str,
        api_key: str,
        caps: dict[WindowKind, int],
        periods_ns: dict[WindowKind, int] | None = None,
        concurrent_cap: int = 0,
    ) -> None:
        caps_arr = (ctypes.c_uint64 * W_COUNT)(0, 0, 0, 0)
        periods_arr = (ctypes.c_uint64 * W_COUNT)(0, 0, 0, 0)
        for wk, cap in caps.items():
            caps_arr[wk] = cap
            periods_arr[wk] = (periods_ns or {}).get(wk, self._DEFAULT_PERIODS_NS[wk])

        digest = hashlib.sha256(api_key.encode()).digest()[:16]
        hash_arr = (ctypes.c_uint8 * 16)(*digest)

        rc = _LIB.freeline_register_key(
            provider.encode(), label.encode(), hash_arr,
            caps_arr, periods_arr, concurrent_cap,
        )
        if rc != 0:
            raise RuntimeError(f"register_key({provider!r}, {label!r}) failed")

    # ---- hot path ----

    def check(self, selector: str, token_cost: int = 1) -> Decision:
        d = _LIB.freeline_check(selector.encode(), token_cost)
        return Decision(
            status=Status(d.status),
            provider_idx=int(d.provider_idx),
            key_idx=int(d.key_idx),
            retry_after_ms=int(d.retry_after_ns // 1_000_000),
            reason=d.reason.decode(errors="replace"),
        )

    def commit(self, decision: Decision, actual_tokens: int, http_status: int) -> None:
        _LIB.freeline_commit(
            decision.provider_idx, decision.key_idx, actual_tokens, http_status
        )

    # ---- introspection ----

    def snapshot(self) -> dict:
        """Returns a plain-dict view of the state, for status/tail/JSON output."""
        st = _State()
        if _LIB.freeline_snapshot(ctypes.byref(st)) != 0:
            raise RuntimeError("snapshot failed")

        providers = []
        for pi in range(st.num_providers):
            p = st.providers[pi]
            keys = []
            for ki in range(p.num_keys):
                k = p.keys[ki]
                windows = {}
                for wi, wk in enumerate(WindowKind):
                    w = k.windows[wi]
                    if w.cap == 0:
                        continue
                    windows[wk.name] = {
                        "cap": int(w.cap),
                        "tokens": int(w.tokens),
                        "period_ns": int(w.period_ns),
                    }
                keys.append({
                    "label": k.label.decode(errors="replace"),
                    "active": bool(k.active),
                    "in_flight": int(k.in_flight),
                    "concurrent_cap": int(k.concurrent_cap),
                    "disabled_until_ns": int(k.disabled_until_ns),
                    "total_requests": int(k.total_requests),
                    "total_429s": int(k.total_429s),
                    "windows": windows,
                })
            providers.append({
                "name": p.name.decode(errors="replace"),
                "equiv_class": int(p.equiv_class),
                "keys": keys,
            })
        return {
            "version": int(st.version),
            "num_providers": int(st.num_providers),
            "updated_ns": int(st.updated_ns),
            "providers": providers,
        }
