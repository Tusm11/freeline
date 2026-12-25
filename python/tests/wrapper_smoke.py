"""
Minimal CI smoke test for the Python wrapper. Run from the repo root:
    python python/tests/wrapper_smoke.py

Verifies that the installed `freeline` package can:
  - load the compiled DLL/so
  - open a state file
  - register a provider and a key
  - do one check -> commit cycle
  - read back the snapshot

If the C core or ctypes glue is broken on any platform, this fails loudly.
"""

from __future__ import annotations

import os
import sys
import tempfile

from freeline import Gateway, WindowKind, Status


def main() -> int:
    f = tempfile.NamedTemporaryFile(delete=False)
    f.close()
    path = f.name
    try:
        gw = Gateway(path)
        gw.register_provider("test", equiv_class=1)
        gw.register_key(
            "test", "main", "fake-key",
            caps={WindowKind.RPM: 5, WindowKind.TPM: 1000},
        )

        d = gw.check("test", token_cost=10)
        assert d.status == Status.OK, f"check failed: {d.reason}"

        gw.commit(d, actual_tokens=8, http_status=200)

        snap = gw.snapshot()
        assert snap["num_providers"] == 1
        k = snap["providers"][0]["keys"][0]
        assert k["total_requests"] == 1
        assert k["windows"]["RPM"]["tokens"] == 4   # 5 - 1 request
        assert k["windows"]["TPM"]["tokens"] == 992 # 1000 - 8

        gw.close()
        print("python wrapper smoke OK")
        return 0
    finally:
        try:
            os.unlink(path)
        except OSError:
            pass


if __name__ == "__main__":
    sys.exit(main())
