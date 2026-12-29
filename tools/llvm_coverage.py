#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""
Portable LLVM coverage runner for host tests.

This script configures/builds/runs the host test suite with LLVM source-based
coverage instrumentation, merges profile raws, and emits text + HTML reports.
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path


SCRIPT_DIR = Path(__file__).resolve().parent
PROJECT_ROOT = SCRIPT_DIR.parent

sys.path.insert(0, str(SCRIPT_DIR))
import host_toolchain  # noqa: E402  (sibling module in tools/)


def is_multi_config_generator(generator: str) -> bool:
    gen = generator.lower()
    return ("visual studio" in gen) or ("xcode" in gen) or ("multi-config" in gen)


def build_cov_command(
    llvm_cov: Path,
    mode: str,
    binaries: list[Path],
    profdata: Path,
    ignore_regex: str,
    extra: list[str] | None = None,
) -> list[str]:
    if not binaries:
        raise ValueError("At least one instrumented binary is required")
    cmd = [
        str(llvm_cov),
        mode,
        str(binaries[0]),
        f"-instr-profile={profdata}",
        f"-ignore-filename-regex={ignore_regex}",
    ]
    cmd.extend(f"-object={binary}" for binary in binaries[1:])
    if extra:
        cmd.extend(extra)
    return cmd


def run_command(cmd: list[str], cwd: Path, env: dict[str, str] | None = None) -> None:
    print("+", " ".join(cmd))
    subprocess.run(cmd, cwd=cwd, env=env, check=True)


def cmake_path_arg(path: Path | str) -> str:
    return str(path).replace("\\", "/")


def find_windows_kit_binary(name: str) -> Path | None:
    if os.name != "nt":
        return None
    kits_root = Path("C:/Program Files (x86)/Windows Kits/10/bin")
    if not kits_root.exists():
        return None
    matches = sorted(kits_root.glob(f"*/x64/{name}"), reverse=True)
    return matches[0] if matches else None


def find_espressif_cmake_tool(tool_name: str) -> Path | None:
    tools_root = Path("C:/Espressif/tools/cmake")
    if not tools_root.exists():
        return None
    matches = sorted(tools_root.glob(f"*/bin/{tool_name}"), reverse=True)
    return matches[0] if matches else None


def resolve_binary(
    name: str,
    explicit: str | None = None,
    fallback: Path | None = None,
) -> Path:
    if explicit:
        candidate = Path(explicit)
        if candidate.exists():
            return candidate
        raise FileNotFoundError(f"{name} not found at explicit path: {candidate}")

    path_hit = shutil.which(name)
    if path_hit:
        return Path(path_hit)

    if fallback and fallback.exists():
        return fallback

    raise FileNotFoundError(f"Unable to locate required tool: {name}")


def resolve_llvm_tools(llvm_bin_arg: str | None) -> tuple[Path, Path, Path, Path]:
    """clang, clang++, llvm-profdata and llvm-cov from one installation that targets the host.

    `--llvm-bin` is searched first, then PATH, then the platform's default LLVM directory.
    llvm-profdata and llvm-cov must read the profile format their own clang writes, so they
    are taken from beside the compiler, never separately from PATH.
    """
    extra_dirs = []
    if llvm_bin_arg:
        llvm_bin = Path(llvm_bin_arg)
        if not llvm_bin.exists():
            raise FileNotFoundError(f"LLVM bin directory not found: {llvm_bin}")
        extra_dirs.append(llvm_bin)

    clang = host_toolchain.find_host_clang(extra_dirs)
    if clang is None:
        raise FileNotFoundError("Unable to locate a clang/clang++ that targets this machine "
                                "(pass --llvm-bin)")
    tools = []
    for name in ("llvm-profdata", "llvm-cov"):
        tool = clang.tool(name)
        if tool is None:
            raise FileNotFoundError(f"Unable to locate required tool: {name} beside {clang.cxx}")
        tools.append(tool)
    return clang.c, clang.cxx, tools[0], tools[1]


def resolve_ninja(explicit: str | None) -> Path | None:
    if explicit:
        ninja = Path(explicit)
        if not ninja.exists():
            raise FileNotFoundError(f"Ninja not found at explicit path: {ninja}")
        return ninja

    path_hit = shutil.which("ninja")
    if path_hit:
        return Path(path_hit)

    if os.name == "nt":
        candidates = sorted(Path("C:/Espressif/tools/ninja").glob("*/ninja.exe"), reverse=True)
        if candidates:
            return candidates[0]
    return None


def collect_test_binaries(build_dir: Path, config: str, multi_config: bool) -> list[Path]:
    roots = [build_dir]
    if multi_config:
        roots.insert(0, build_dir / config)

    binaries: list[Path] = []
    for root in roots:
        if not root.exists():
            continue
        for path in root.rglob("*"):
            if not path.is_file():
                continue
            if "CMakeFiles" in path.parts:
                continue
            if not path.name.startswith("test_"):
                continue
            if os.name == "nt":
                if path.suffix.lower() != ".exe":
                    continue
            else:
                if not os.access(path, os.X_OK):
                    continue
            binaries.append(path.resolve())

    unique = sorted(set(binaries))
    if not unique:
        raise RuntimeError(f"No instrumented test binaries found under {build_dir}")
    return unique


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Run host tests with LLVM coverage instrumentation")
    parser.add_argument("--test-dir", default=str(PROJECT_ROOT / "test"),
                        help="Path to test source directory")
    parser.add_argument("--build-dir", default=str(PROJECT_ROOT / "test" / "build_llvm_cov"),
                        help="Path to CMake build directory")
    parser.add_argument("--generator", default=None,
                        help="CMake generator (default: Ninja if available)")
    parser.add_argument("--config", default="Debug",
                        help="Build config for multi-config generators")
    parser.add_argument("--cmake", default=None, help="Path to cmake executable")
    parser.add_argument("--ctest", default=None, help="Path to ctest executable")
    parser.add_argument("--ninja", default=None, help="Path to ninja executable")
    parser.add_argument("--llvm-bin", default=None,
                        help="Path to LLVM bin directory (contains clang/llvm-cov/llvm-profdata)")
    parser.add_argument("--clean", action="store_true", help="Delete build directory before configure")
    parser.add_argument("--skip-configure", action="store_true", help="Skip CMake configure step")
    parser.add_argument("--skip-build", action="store_true", help="Skip CMake build step")
    parser.add_argument("--skip-test", action="store_true", help="Skip CTest execution step")
    parser.add_argument("--no-html", action="store_true", help="Skip HTML report generation")
    parser.add_argument(
        "--ignore-regex",
        default=r"(^|[\\/])test[\\/]|[\\/]stubs[\\/]|^C:[\\/]Program Files|^/usr/",
        help="Regex passed to llvm-cov -ignore-filename-regex",
    )
    parser.add_argument("--extra-cmake-arg", action="append", default=[],
                        help="Additional raw CMake argument (can be specified multiple times)")
    return parser.parse_args()


def main() -> int:
    args = parse_args()

    test_dir = Path(args.test_dir).resolve()
    build_dir = Path(args.build_dir).resolve()
    profiles_dir = build_dir / "profiles"
    profdata_path = build_dir / "coverage.profdata"
    html_dir = build_dir / "coverage_html"

    clang, clangxx, llvm_profdata, llvm_cov = resolve_llvm_tools(args.llvm_bin)
    ninja = resolve_ninja(args.ninja)

    default_generator = "Ninja" if ninja is not None else (
        "Visual Studio 17 2022" if os.name == "nt" else "Unix Makefiles")
    generator = args.generator or default_generator
    multi_config = is_multi_config_generator(generator)

    cmake_fallback = find_espressif_cmake_tool("cmake.exe") if os.name == "nt" else None
    ctest_fallback = find_espressif_cmake_tool("ctest.exe") if os.name == "nt" else None
    cmake = resolve_binary("cmake", args.cmake, cmake_fallback)
    ctest = resolve_binary("ctest", args.ctest, ctest_fallback)

    if args.clean and build_dir.exists():
        shutil.rmtree(build_dir)

    coverage_compile_flags = "-fprofile-instr-generate -fcoverage-mapping -O0 -g"
    coverage_link_flags = "-fprofile-instr-generate"

    if not args.skip_configure:
        configure_cmd = [
            str(cmake),
            "-S",
            str(test_dir),
            "-B",
            str(build_dir),
            "-G",
            generator,
            f"-DCMAKE_C_COMPILER={cmake_path_arg(clang)}",
            f"-DCMAKE_CXX_COMPILER={cmake_path_arg(clangxx)}",
            f"-DCMAKE_C_FLAGS={coverage_compile_flags}",
            f"-DCMAKE_CXX_FLAGS={coverage_compile_flags}",
            f"-DCMAKE_EXE_LINKER_FLAGS={coverage_link_flags}",
            f"-DCMAKE_SHARED_LINKER_FLAGS={coverage_link_flags}",
        ]
        if ninja and generator.lower().startswith("ninja"):
            configure_cmd.append(f"-DCMAKE_MAKE_PROGRAM={cmake_path_arg(ninja)}")
        if os.name == "nt":
            rc = find_windows_kit_binary("rc.exe")
            mt = find_windows_kit_binary("mt.exe")
            if rc is not None:
                configure_cmd.append(f"-DCMAKE_RC_COMPILER={cmake_path_arg(rc)}")
            if mt is not None:
                configure_cmd.append(f"-DCMAKE_MT={cmake_path_arg(mt)}")
        configure_cmd.extend(args.extra_cmake_arg)
        run_command(configure_cmd, cwd=PROJECT_ROOT)

    if not args.skip_build:
        build_cmd = [str(cmake), "--build", str(build_dir)]
        if multi_config:
            build_cmd.extend(["--config", args.config])
        run_command(build_cmd, cwd=PROJECT_ROOT)

    if not args.skip_test:
        profiles_dir.mkdir(parents=True, exist_ok=True)
        test_env = os.environ.copy()
        test_env["LLVM_PROFILE_FILE"] = str(profiles_dir / "%p_%m.profraw")
        ctest_cmd = [str(ctest), "--test-dir", str(build_dir), "--output-on-failure"]
        if multi_config:
            ctest_cmd.extend(["-C", args.config])
        run_command(ctest_cmd, cwd=PROJECT_ROOT, env=test_env)

    raw_profiles = sorted(profiles_dir.glob("*.profraw"))
    if not raw_profiles:
        raise RuntimeError(f"No .profraw files found in {profiles_dir}")

    merge_cmd = [str(llvm_profdata), "merge", "-sparse"]
    merge_cmd.extend(str(path) for path in raw_profiles)
    merge_cmd.extend(["-o", str(profdata_path)])
    run_command(merge_cmd, cwd=PROJECT_ROOT)

    binaries = collect_test_binaries(build_dir, args.config, multi_config)
    report_cmd = build_cov_command(llvm_cov, "report", binaries, profdata_path, args.ignore_regex)
    run_command(report_cmd, cwd=PROJECT_ROOT)

    if not args.no_html:
        html_dir.mkdir(parents=True, exist_ok=True)
        show_cmd = build_cov_command(
            llvm_cov,
            "show",
            binaries,
            profdata_path,
            args.ignore_regex,
            extra=["-format=html", f"-output-dir={html_dir}"],
        )
        run_command(show_cmd, cwd=PROJECT_ROOT)

    print("\nCoverage artifacts:")
    print(f"  Profdata: {profdata_path}")
    print(f"  Raw profiles: {profiles_dir}")
    if not args.no_html:
        print(f"  HTML report: {html_dir / 'index.html'}")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except subprocess.CalledProcessError as exc:
        print(f"Command failed with exit code {exc.returncode}", file=sys.stderr)
        raise SystemExit(exc.returncode)
    except Exception as exc:  # noqa: BLE001
        print(f"ERROR: {exc}", file=sys.stderr)
        raise SystemExit(1)
