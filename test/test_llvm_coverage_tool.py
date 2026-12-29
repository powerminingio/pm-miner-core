#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Unit tests for tools/llvm_coverage.py helper logic."""

import importlib.util
import os
import pathlib
import subprocess
import tempfile
import unittest
from unittest import mock


ROOT_DIR = pathlib.Path(
    os.path.relpath(pathlib.Path(__file__).resolve().parents[1], pathlib.Path.cwd())
)
MODULE_PATH = ROOT_DIR / "tools" / "llvm_coverage.py"
RUN_TESTS_PATH = ROOT_DIR / "tools" / "run_tests.py"


def load_module(path=MODULE_PATH):
    spec = importlib.util.spec_from_file_location(path.stem, path)
    assert spec is not None
    assert spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class LlvmCoverageToolTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.mod = load_module()

    def test_is_multi_config_generator(self):
        self.assertTrue(self.mod.is_multi_config_generator("Visual Studio 17 2022"))
        self.assertTrue(self.mod.is_multi_config_generator("Ninja Multi-Config"))
        self.assertFalse(self.mod.is_multi_config_generator("Ninja"))

    def test_cmake_path_arg_normalizes_backslashes(self):
        converted = self.mod.cmake_path_arg(r"C:\Program Files\LLVM\bin\clang++.exe")
        self.assertEqual(converted, "C:/Program Files/LLVM/bin/clang++.exe")

    def test_build_cov_command_single_binary(self):
        expected_tool = pathlib.Path("/tool/llvm-cov")
        expected_prof = pathlib.Path("/tmp/coverage.profdata")
        cmd = self.mod.build_cov_command(
            expected_tool,
            "report",
            [pathlib.Path("/tmp/test_a")],
            expected_prof,
            "ignore-this",
        )
        self.assertEqual(pathlib.Path(cmd[0]), expected_tool)
        self.assertIn("report", cmd)
        self.assertIn(f"-instr-profile={expected_prof}", cmd)
        self.assertIn("-ignore-filename-regex=ignore-this", cmd)
        self.assertNotIn(f"-object={pathlib.Path('/tmp/test_a')}", cmd)

    def test_build_cov_command_multiple_binaries(self):
        expected_b = pathlib.Path("/tmp/test_b")
        expected_c = pathlib.Path("/tmp/test_c")
        cmd = self.mod.build_cov_command(
            pathlib.Path("/tool/llvm-cov"),
            "show",
            [pathlib.Path("/tmp/test_a"), expected_b, expected_c],
            pathlib.Path("/tmp/coverage.profdata"),
            "ignore-this",
            extra=["-format=html"],
        )
        self.assertIn(f"-object={expected_b}", cmd)
        self.assertIn(f"-object={expected_c}", cmd)
        self.assertIn("-format=html", cmd)

    def test_collect_test_binaries_ignores_cmakefiles_tree(self):
        with tempfile.TemporaryDirectory() as tmpdir:
            root = pathlib.Path(tmpdir)
            cmakefiles = root / "CMakeFiles"
            cmakefiles.mkdir()

            if os.name == "nt":
                keep_a = root / "test_alpha.exe"
                keep_b = root / "Debug" / "test_beta.exe"
                skip_c = cmakefiles / "test_skip.exe"
            else:
                keep_a = root / "test_alpha"
                keep_b = root / "Debug" / "test_beta"
                skip_c = cmakefiles / "test_skip"
            keep_b.parent.mkdir(parents=True, exist_ok=True)

            keep_a.write_text("dummy", encoding="utf-8")
            keep_b.write_text("dummy", encoding="utf-8")
            skip_c.write_text("dummy", encoding="utf-8")

            if os.name != "nt":
                keep_a.chmod(0o755)
                keep_b.chmod(0o755)
                skip_c.chmod(0o755)

            bins = self.mod.collect_test_binaries(root, "Debug", True)
            resolved = {str(p) for p in bins}
            self.assertIn(str(keep_a.resolve()), resolved)
            self.assertIn(str(keep_b.resolve()), resolved)
            self.assertNotIn(str(skip_c.resolve()), resolved)


class HostToolchainTests(unittest.TestCase):
    """An activated ESP-IDF shell puts Espressif's cross-only clang first on PATH; the host
    tiers and the coverage runner must pass it over for a clang that targets this machine."""

    @classmethod
    def setUpClass(cls):
        cls.coverage = load_module()
        cls.toolchain = cls.coverage.host_toolchain
        cls.exe = cls.toolchain.EXE

    def _llvm_dir(self, root, name, tools=("clang", "clang++", "llvm-profdata", "llvm-cov")):
        directory = pathlib.Path(root) / name
        directory.mkdir()
        for tool in tools:
            (directory / (tool + self.exe)).write_text("", encoding="utf-8")
        return directory

    def _search(self, path_dirs, defaults=()):
        """Patch PATH, the platform default directories and the target probe: a compiler in a
        directory named cross* reports a RISC-V target, any other the host."""
        return (
            mock.patch.dict(os.environ, {"PATH": os.pathsep.join(str(d) for d in path_dirs)}),
            mock.patch.object(self.toolchain, "default_llvm_dirs", return_value=list(defaults)),
            mock.patch.object(self.toolchain, "targets_host",
                              side_effect=lambda cxx, host=None: not cxx.parent.name.startswith("cross")),
        )

    def test_arch_names_are_normalised(self):
        for name in ("x86_64", "AMD64", "x64"):
            self.assertEqual(self.toolchain.normalise_arch(name), "x86_64")
        for name in ("aarch64", "arm64"):
            self.assertEqual(self.toolchain.normalise_arch(name), "aarch64")

    def test_target_is_read_from_dumpmachine(self):
        def dumpmachine(triple):
            return mock.patch.object(self.toolchain.subprocess, "run",
                                     return_value=subprocess.CompletedProcess([], 0, stdout=triple + "\n"))

        compiler = pathlib.Path("clang++")
        with dumpmachine("riscv32-esp-unknown-elf"):
            self.assertFalse(self.toolchain.targets_host(compiler, "x86_64"))
        with dumpmachine("x86_64-pc-linux-gnu"):
            self.assertTrue(self.toolchain.targets_host(compiler, "x86_64"))
        with dumpmachine("x86_64-pc-windows-msvc"):
            self.assertTrue(self.toolchain.targets_host(compiler, "AMD64"))
        with dumpmachine("arm64-apple-darwin25.0.0"):
            self.assertTrue(self.toolchain.targets_host(compiler, "arm64"))
        with mock.patch.object(self.toolchain.subprocess, "run", side_effect=OSError("not executable")):
            self.assertFalse(self.toolchain.targets_host(compiler, "x86_64"))

    def test_cross_only_clang_first_on_path_is_passed_over(self):
        with tempfile.TemporaryDirectory() as tmpdir:
            cross = self._llvm_dir(tmpdir, "cross-esp-clang")
            host = self._llvm_dir(tmpdir, "host-llvm")
            env, defaults, probe = self._search([cross, host])
            with env, defaults, probe:
                found = self.toolchain.find_host_clang()
            self.assertIsNotNone(found)
            self.assertEqual(found.cxx, host / ("clang++" + self.exe))
            self.assertEqual(found.c, host / ("clang" + self.exe))
            self.assertTrue(found.from_path)

    def test_default_directory_is_used_when_path_has_no_host_clang(self):
        with tempfile.TemporaryDirectory() as tmpdir:
            cross = self._llvm_dir(tmpdir, "cross-esp-clang")
            default = self._llvm_dir(tmpdir, "default-llvm")
            env, defaults, probe = self._search([cross], defaults=[default])
            with env, defaults, probe:
                found = self.toolchain.find_host_clang()
            self.assertEqual(found.cxx, default / ("clang++" + self.exe))
            self.assertFalse(found.from_path)
            env, defaults, probe = self._search([cross])
            with env, defaults, probe:
                self.assertIsNone(self.toolchain.find_host_clang())

    def test_run_tests_hands_cmake_the_host_clang_by_absolute_path(self):
        runner = load_module(RUN_TESTS_PATH)
        with tempfile.TemporaryDirectory() as tmpdir:
            cross = self._llvm_dir(tmpdir, "cross-esp-clang")
            host = self._llvm_dir(tmpdir, "host-llvm")
            env, defaults, probe = self._search([cross, host])
            with env, defaults, probe, mock.patch.dict(os.environ, {"CXX": ""}):
                args = runner.compiler_args()
            self.assertEqual(args[:2], [
                f"-DCMAKE_C_COMPILER={(host / ('clang' + self.exe)).as_posix()}",
                f"-DCMAKE_CXX_COMPILER={(host / ('clang++' + self.exe)).as_posix()}",
            ])
            env, defaults, probe = self._search([cross])
            with env, defaults, probe, mock.patch.dict(os.environ, {"CXX": ""}):
                self.assertEqual(runner.compiler_args(), [])

    def test_coverage_tools_come_from_the_compiler_installation(self):
        with tempfile.TemporaryDirectory() as tmpdir:
            cross = self._llvm_dir(tmpdir, "cross-esp-clang")
            host = self._llvm_dir(tmpdir, "host-llvm")
            env, defaults, probe = self._search([cross, host])
            with env, defaults, probe:
                clang, clangxx, profdata, cov = self.coverage.resolve_llvm_tools(None)
            self.assertEqual(clangxx, host / ("clang++" + self.exe))
            self.assertEqual(profdata, host / ("llvm-profdata" + self.exe))
            self.assertEqual(cov, host / ("llvm-cov" + self.exe))

    def test_llvm_bin_argument_wins_over_path(self):
        with tempfile.TemporaryDirectory() as tmpdir:
            on_path = self._llvm_dir(tmpdir, "path-llvm")
            chosen = self._llvm_dir(tmpdir, "chosen-llvm")
            env, defaults, probe = self._search([on_path])
            with env, defaults, probe:
                tools = self.coverage.resolve_llvm_tools(str(chosen))
            self.assertEqual({tool.parent for tool in tools}, {chosen})

    def test_missing_coverage_tool_is_reported_not_taken_from_elsewhere(self):
        with tempfile.TemporaryDirectory() as tmpdir:
            bare = self._llvm_dir(tmpdir, "bare-llvm", tools=("clang", "clang++"))
            other = self._llvm_dir(tmpdir, "other-llvm", tools=("llvm-profdata", "llvm-cov"))
            env, defaults, probe = self._search([bare, other])
            with env, defaults, probe, self.assertRaises(FileNotFoundError):
                self.coverage.resolve_llvm_tools(None)

    @unittest.skipIf(os.name == "nt", "symlinked compiler layout is the Linux distribution case")
    def test_version_suffixed_distribution_keeps_plain_names_beside_the_real_compiler(self):
        # Debian/Ubuntu: /usr/bin/clang++ -> ../lib/llvm-NN/bin/clang++, and /usr/bin has only
        # llvm-cov-NN; the unsuffixed tools sit beside the real compiler.
        with tempfile.TemporaryDirectory() as tmpdir:
            real = self._llvm_dir(tmpdir, "llvm-22")
            usr_bin = pathlib.Path(tmpdir) / "usr-bin"
            usr_bin.mkdir()
            for name in ("clang", "clang++"):
                (usr_bin / name).symlink_to(real / name)
            env, defaults, probe = self._search([usr_bin])
            with env, defaults, probe:
                clang, clangxx, profdata, cov = self.coverage.resolve_llvm_tools(None)
            self.assertEqual(clangxx, usr_bin / "clang++")
            self.assertEqual(profdata, (real / "llvm-profdata").resolve())
            self.assertEqual(cov, (real / "llvm-cov").resolve())

    def test_system_headers_are_left_out_of_the_report(self):
        import re

        pattern = None
        for line in MODULE_PATH.read_text(encoding="utf-8").splitlines():
            if "default=r\"" in line and "stubs" in line:
                pattern = line.split('default=r"', 1)[1].rsplit('"', 1)[0]
        self.assertIsNotNone(pattern)
        self.assertTrue(re.search(pattern, "/usr/include/c++/15/vector"))
        self.assertTrue(re.search(pattern, "C:/Program Files/LLVM/lib/clang/22/include/stddef.h"))
        self.assertFalse(re.search(pattern, "/home/dev/pm-miner/components/pool/pool_transport.cpp"))


if __name__ == "__main__":
    unittest.main()
