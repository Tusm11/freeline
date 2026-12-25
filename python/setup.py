"""
setup.py for freeline wheel building.

freeline's C core is a plain shared library (not a Python C-extension), so
setuptools' Extension() isn't the right tool. Instead we invoke the C compiler
directly during build and drop the resulting .so/.dll/.dylib into
freeline/_lib/, which `_core.py` already knows how to find.

Run paths:
  - Editable dev (`pip install -e .`): builds and places the lib in the source
    tree; no reinstall needed when you change Python code afterwards.
  - Wheel build (`pip wheel` / cibuildwheel): same build, output goes into the
    wheel's package_data.
"""

from __future__ import annotations

import os
import platform
import shutil
import subprocess
import sys
from pathlib import Path

from setuptools import setup
from setuptools.command.build_py import build_py
from setuptools.command.develop import develop
from setuptools.dist import Distribution


class BinaryDistribution(Distribution):
    """Marks the wheel as platform-specific so it gets a linux_x86_64 /
    macosx_11_0_universal2 / win_amd64 tag instead of 'any'. Needed because
    we bundle a compiled .so/.dll/.dylib but don't use setuptools' Extension."""

    def has_ext_modules(self):
        return True


HERE = Path(__file__).parent.resolve()
# core/ lives one level up in the repo.
CORE = (HERE.parent / "core").resolve()
PKG_LIB = HERE / "freeline" / "_lib"


def _lib_name() -> str:
    if sys.platform == "win32":
        return "freeline.dll"
    if sys.platform == "darwin":
        return "libfreeline.dylib"
    return "libfreeline.so"


def _build_shared_lib() -> None:
    PKG_LIB.mkdir(parents=True, exist_ok=True)
    out = PKG_LIB / _lib_name()
    src = CORE / "freeline.c"

    if not src.exists():
        raise RuntimeError(
            f"freeline.c not found at {src}. "
            "If you're installing from an sdist, core/ should have been bundled; "
            "check MANIFEST.in."
        )

    if sys.platform == "win32":
        # MSVC. We don't shell out to nmake because nmake may not be on PATH
        # under cibuildwheel's build env, but cl is always set up.
        cmd = [
            "cl", "/nologo", "/O2", "/W3", "/std:c11",
            "/D_CRT_SECURE_NO_WARNINGS", "/DFREELINE_BUILDING_DLL",
            "/LD", str(src), f"/Fe:{out}",
        ]
        print("building freeline.dll:", " ".join(cmd))
        subprocess.check_call(cmd, cwd=PKG_LIB)
    else:
        cc = os.environ.get("CC", "cc")
        cmd = [
            cc, "-O2", "-Wall", "-std=c11", "-fPIC", "-shared",
            "-I", str(CORE),
            str(src),
            "-o", str(out),
        ]
        # macOS universal2 requires both arm64 and x86_64 binaries baked in.
        # cibuildwheel exports ARCHFLAGS="-arch x86_64 -arch arm64" for this.
        # Honor it; otherwise the wheel passes compile but fails the delocate
        # audit with "Failed to find any binary with the required architecture".
        archflags = os.environ.get("ARCHFLAGS", "").split()
        if archflags:
            cmd = cmd[:1] + archflags + cmd[1:]

        extra_cflags = os.environ.get("CFLAGS", "").split()
        extra_ldflags = os.environ.get("LDFLAGS", "").split()
        if extra_cflags:
            cmd = cmd[:1] + extra_cflags + cmd[1:]
        if extra_ldflags:
            cmd = cmd[:-2] + extra_ldflags + cmd[-2:]
        print("building shared lib:", " ".join(cmd))
        subprocess.check_call(cmd)

    print(f"-> {out} ({out.stat().st_size} bytes)")


class BuildPyWithLib(build_py):
    def run(self):
        _build_shared_lib()
        super().run()


class DevelopWithLib(develop):
    def run(self):
        _build_shared_lib()
        super().run()


setup(
    cmdclass={
        "build_py": BuildPyWithLib,
        "develop":  DevelopWithLib,
    },
    distclass=BinaryDistribution,
)
