#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Find an LLVM toolchain that builds for this machine.

The first clang++ on PATH is not always usable for host code: an activated ESP-IDF shell
puts Espressif's clang first, and that one only targets RISC-V and Xtensa. The host tiers
(tools/run_tests.py) and the coverage runner (tools/llvm_coverage.py) therefore ask each
candidate what it targets and take the first that targets the host.
"""

from __future__ import annotations

import os
import platform
import subprocess
from dataclasses import dataclass
from pathlib import Path

EXE = ".exe" if os.name == "nt" else ""
WINDOWS_LLVM = Path("C:/Program Files/LLVM/bin")
_ARCH_ALIASES = {"amd64": "x86_64", "x64": "x86_64", "arm64": "aarch64"}


@dataclass(frozen=True)
class HostClang:
    c: Path
    cxx: Path
    from_path: bool  # found on PATH (True) or in a platform default directory (False)

    def tool(self, name: str) -> Path | None:
        """A sibling LLVM tool (llvm-cov, llvm-profdata, llvm-rc) of the same installation.

        Distributions that suffix the PATH names with a version (llvm-cov-22) keep the plain
        names beside the real compiler, which the clang++ on PATH is a symlink to.
        """
        for directory in dict.fromkeys((self.cxx.parent, self.cxx.resolve().parent)):
            candidate = directory / (name + EXE)
            if candidate.is_file():
                return candidate
        return None


def normalise_arch(name: str) -> str:
    arch = name.strip().lower()
    return _ARCH_ALIASES.get(arch, arch)


def targets_host(compiler: Path, host_machine: str | None = None) -> bool:
    """True when `compiler -dumpmachine` names this machine's architecture."""
    try:
        triple = subprocess.run([str(compiler), "-dumpmachine"], capture_output=True, text=True,
                                timeout=20, check=True).stdout
    except (OSError, subprocess.SubprocessError):
        return False
    return normalise_arch(triple.split("-", 1)[0]) == normalise_arch(host_machine or platform.machine())


def default_llvm_dirs() -> list[Path]:
    if os.name == "nt":
        return [WINDOWS_LLVM]

    def version(directory: Path) -> int:
        suffix = directory.parent.name.rpartition("-")[2]
        return int(suffix) if suffix.isdigit() else 0

    return sorted(Path("/usr/lib").glob("llvm-*/bin"), key=version, reverse=True)


def find_host_clang(extra_dirs: list[Path] | None = None) -> HostClang | None:
    """The first clang/clang++ pair that targets the host: `extra_dirs`, PATH, then defaults."""
    path_dirs = [Path(entry) for entry in os.environ.get("PATH", "").split(os.pathsep) if entry]
    searched = [(directory, False) for directory in (extra_dirs or [])]
    searched += [(directory, True) for directory in path_dirs]
    searched += [(directory, False) for directory in default_llvm_dirs()]
    for directory, from_path in searched:
        c = directory / ("clang" + EXE)
        cxx = directory / ("clang++" + EXE)
        if c.is_file() and cxx.is_file() and targets_host(cxx):
            return HostClang(c=c, cxx=cxx, from_path=from_path)
    return None
