#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run the automated test tiers and print one summary.

Tiers:
  static    Python source/contract suites only (no compiler). Fast; for docs/tooling edits.
  host      Host C++ suites + every Python suite registered in test/CMakeLists.txt (ctest).
  firmware  tools/build_pipeline.py for each board (needs an activated ESP-IDF shell).

"all" runs host, which includes the static suites. Add --firmware to "all", or ask for the
firmware tier explicitly; it is slow and needs IDF.

Run it from the activated ESP-IDF 6.1 shell (Linux or Windows): that `python` has PyYAML. Exit
status is non-zero if any tier failed; with --strict a skipped tier fails too, so a missing
toolchain cannot pass green.

Note: the host and firmware tiers each regenerate components/core/generated/ for their own
board (bitaxe_gamma, the board being built). Each tier reconfigures before building, so they
can run in any order, but a firmware build directory built before a host run must be rebuilt
through build_pipeline.py, never with a bare `idf.py build`.

A repository that lays a source root over this one imports this module: it names its root in
PM_EXTRA_ROOTS, so the suites that check whole source trees cover it, and passes its own tiers
to main().
"""

from __future__ import annotations

import argparse
import os
import pathlib
import shutil
import subprocess
import sys
import time

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
TEST_DIR = REPO_ROOT / "test"
HOST_BUILD = TEST_DIR / "build"

# Python suites that only read source text / run generators: the "static" tier.
STATIC_SUITES = [
    "test_misra_compliance.py",
    "test_component_manifests.py",
    "test_system_integration.py",
    "test_http_api_integration.py",
    "test_runtime_stability_audit.py",
    "test_build_pipeline.py",
    "test_generate_timezone_assets.py",
    "test_llvm_coverage_tool.py",
    "test_check_ext_ram_bss.py",
]

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import host_toolchain  # noqa: E402  (sibling module in tools/)


class Result:
    def __init__(self, tier: str) -> None:
        self.tier = tier
        self.status = "PASS"
        self.notes: list[str] = []
        self.seconds = 0.0

    def fail(self, note: str) -> None:
        self.status = "FAIL"
        self.notes.append(note)

    def skip(self, note: str) -> None:
        if self.status == "PASS":
            self.status = "SKIP"
        self.notes.append(note)


def run(command: list[str], cwd: pathlib.Path) -> bool:
    print(f"\n$ {' '.join(command)}", flush=True)
    return subprocess.run(command, cwd=cwd).returncode == 0


def compiler_args() -> list[str]:
    """Pick clang explicitly when CMake would otherwise default to MSVC (which cannot build
    the UI harness and is not what the host suites are tested with).

    Only a clang that targets this machine counts: an activated ESP-IDF shell puts
    Espressif's cross-only clang first on PATH. With none found, CMake picks its default."""
    if os.environ.get("CXX"):
        return []
    clang = host_toolchain.find_host_clang()
    if clang is None:
        return []
    args = [f"-DCMAKE_C_COMPILER={clang.c.as_posix()}", f"-DCMAKE_CXX_COMPILER={clang.cxx.as_posix()}"]
    resource_compiler = clang.tool("llvm-rc")
    if os.name == "nt" and not clang.from_path and resource_compiler is not None:
        args.append(f"-DCMAKE_RC_COMPILER={resource_compiler.as_posix()}")
    return args


def configure(source: pathlib.Path, build: pathlib.Path, extra: list[str]) -> bool:
    command = ["cmake", "-S", str(source), "-B", str(build), f"-DPython3_EXECUTABLE={sys.executable}"]
    if not (build / "CMakeCache.txt").exists():
        if shutil.which("ninja"):
            command += ["-G", "Ninja"]
        command += compiler_args()
    return run(command + extra, REPO_ROOT)


def check_python_deps(result: Result, modules: tuple[str, ...] = ("yaml",)) -> bool:
    missing = []
    for module in modules:
        try:
            __import__(module)
        except ImportError:
            missing.append(module)
    if missing:
        result.fail(f"{sys.executable} lacks {', '.join(missing)}; run from the activated ESP-IDF shell "
                    "(BUILD.md section 1 lists the packages to add)")
        return False
    return True


def run_static(result: Result, test_dir: pathlib.Path, suites: list[str]) -> None:
    """Run the Python suites of one test directory."""
    for suite in suites:
        if not run([sys.executable, suite], test_dir):
            result.fail(suite)


def run_host(result: Result, test_dir: pathlib.Path, build: pathlib.Path, jobs: int) -> None:
    """Configure, build and run one host test project."""
    if not configure(test_dir, build, []):
        result.fail("cmake configure")
        return
    if not run(["cmake", "--build", str(build)], REPO_ROOT):
        result.fail("build")
        return
    ctest = ["ctest", "--test-dir", str(build), "--output-on-failure"]
    if jobs > 1:
        ctest += ["-j", str(jobs)]
    if not run(ctest, REPO_ROOT):
        result.fail("ctest (see failures above)")


def run_firmware(result: Result, args: argparse.Namespace, pipeline: pathlib.Path, boards: list[str]) -> None:
    """Build the boards with one build_pipeline.py."""
    if not os.environ.get("IDF_PATH") or shutil.which("idf.py") is None:
        result.skip("no ESP-IDF environment (activate ESP-IDF first: BUILD.md section 1)")
        return
    for board in args.board or boards:
        command = [sys.executable, str(pipeline), board]
        if args.debug_inject:
            command.append("--debug-inject")
        if args.production_test:
            command.append("--production-test")
        if not run(command, REPO_ROOT):
            result.fail(board)


def tier_static(_args: argparse.Namespace) -> Result:
    result = Result("static")
    if check_python_deps(result):
        run_static(result, TEST_DIR, STATIC_SUITES)
    return result


def tier_host(args: argparse.Namespace) -> Result:
    result = Result("host")
    if check_python_deps(result):
        run_host(result, TEST_DIR, HOST_BUILD, args.jobs)
    return result


def tier_firmware(args: argparse.Namespace) -> Result:
    result = Result("firmware")
    run_firmware(result, args, REPO_ROOT / "tools" / "build_pipeline.py",
                 sorted(path.stem for path in (REPO_ROOT / "boards").glob("*.yaml")))
    return result


TIERS = {
    "static": tier_static,
    "host": tier_host,
    "firmware": tier_firmware,
}


def main(tiers=None, everything=("host",), description=__doc__) -> int:
    """Run the tiers the command line asks for; "all" stands for the ones in `everything`."""
    tiers = tiers or TIERS
    parser = argparse.ArgumentParser(description=description, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--tier", action="append", choices=[*tiers, "all"],
                        help="Tier to run (repeatable). Default: all")
    parser.add_argument("--firmware", action="store_true", help="With 'all': also build firmware")
    parser.add_argument("--board", action="append",
                        help="Firmware tier: board to build (repeatable). Default: every board")
    image_kind = parser.add_mutually_exclusive_group()
    image_kind.add_argument("--debug-inject", action="store_true",
                            help="Firmware tier: build fault-injection test images")
    image_kind.add_argument("--production-test", action="store_true",
                            help="Firmware tier: build production-test (QC) images")
    parser.add_argument("--jobs", type=int, default=1, help="Host tier: parallel ctest jobs")
    parser.add_argument("--strict", action="store_true", help="A skipped tier fails the run (CI)")
    args = parser.parse_args()

    requested = args.tier or ["all"]
    order: list[str] = []
    for tier in requested:
        expanded = [*everything] + (["firmware"] if args.firmware else []) if tier == "all" else [tier]
        for name in expanded:
            if name not in order:
                order.append(name)

    results: list[Result] = []
    for name in order:
        started = time.monotonic()
        result = tiers[name](args)
        result.seconds = time.monotonic() - started
        results.append(result)

    print("\n== summary")
    for result in results:
        notes = f"  ({'; '.join(result.notes)})" if result.notes else ""
        print(f"{result.tier:<9} {result.status:<4} {result.seconds:7.1f}s{notes}")
    failing = ("FAIL", "SKIP") if args.strict else ("FAIL",)
    return 1 if any(result.status in failing for result in results) else 0


if __name__ == "__main__":
    sys.exit(main())
