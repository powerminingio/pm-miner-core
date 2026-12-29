#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""
Compatibility tests for component manifests against the build pipeline.
"""

import os
import pathlib
import re
import subprocess
import sys
import tempfile
import unittest

import yaml


ROOT_DIR = pathlib.Path(
    os.path.relpath(pathlib.Path(__file__).resolve().parents[1], pathlib.Path.cwd())
)
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from pipeline_loader import PIPELINE_PATH, load_build_pipeline  # noqa: E402
from source_text import EXTRA_ROOTS, SOURCE_ROOTS  # noqa: E402

pipeline = load_build_pipeline()
BOARD_PATHS = tuple(sorted(pipeline.board_files().values()))


def list_manifest_paths():
    """Return all component manifest paths (including nested driver manifests)."""
    return sorted(path for root in SOURCE_ROOTS for path in (root / "components").glob("**/manifest.yaml"))


def load_yaml(path):
    """Load a YAML file as a Python dict."""
    return yaml.safe_load(path.read_text(encoding="utf-8"))


class ComponentManifestCompatibilityTests(unittest.TestCase):
    def test_manifest_discovery_matches_filesystem(self):
        manifest_paths = list_manifest_paths()
        self.assertGreater(len(manifest_paths), 0, msg="No component manifests found")

        manifest_names = []
        for manifest_path in manifest_paths:
            data = load_yaml(manifest_path)
            manifest_names.append(data["component"]["name"])

        duplicates = sorted({name for name in manifest_names if manifest_names.count(name) > 1})
        self.assertEqual(
            duplicates,
            [],
            msg=f"Duplicate component.name values across manifests: {duplicates}",
        )

        loaded = pipeline.load_manifests(*pipeline.component_dirs())
        self.assertEqual(
            len(loaded),
            len(manifest_paths),
            msg="load_manifests() did not return exactly one entry per manifest file",
        )

        expected_names = set(manifest_names)
        self.assertEqual(set(loaded.keys()), expected_names)

    def test_all_manifests_pass_schema_validation(self):
        manifests = pipeline.load_manifests(*pipeline.component_dirs())
        all_errors = []

        for name, data in manifests.items():
            all_errors.extend(pipeline.validate_manifest(data, data.get("_path", name)))

        self.assertEqual(all_errors, [], msg="\n".join(all_errors))

    def test_manifest_referenced_source_files_exist(self):
        missing = []

        for manifest_path in list_manifest_paths():
            data = load_yaml(manifest_path)
            component_dir = manifest_path.parent

            for driver_name, driver in data.get("drivers", {}).items():
                for source in driver.get("sources", []):
                    if not (component_dir / source).exists():
                        missing.append(
                            f"{manifest_path}: missing driver source '{driver_name}:{source}'"
                        )

        self.assertEqual(missing, [], msg="\n".join(missing))

    def test_manifests_leave_framework_sources_and_dependencies_to_cmake(self):
        # CMake owns each component's sources and requirements, so a manifest must not repeat them;
        # drivers.*.sources stays (the driver list the generator reads).
        repeated = []
        for manifest_path in list_manifest_paths():
            data = load_yaml(manifest_path) or {}
            for key in ("framework_sources", "requires"):
                if key in data:
                    repeated.append(f"{manifest_path}: {key}")
        self.assertEqual(repeated, [], msg="\n".join(repeated))

    def test_real_boards_and_manifests_pass_cross_validation(self):
        manifests = pipeline.load_manifests(*pipeline.component_dirs())

        for board_path in BOARD_PATHS:
            with self.subTest(board=board_path.name):
                board_config, _ = pipeline.drop_unprovided_parts(load_yaml(board_path), manifests)
                errors = []

                errors.extend(pipeline.validate_board_config(board_config, manifests))
                for name, manifest in manifests.items():
                    errors.extend(pipeline.validate_manifest(manifest, manifest.get("_path", name)))
                errors.extend(pipeline.validate_gpio_conflicts(board_config))
                errors.extend(pipeline.validate_i2c_conflicts(board_config, manifests))
                errors.extend(pipeline.validate_uart_bus_references(board_config))
                errors.extend(pipeline.validate_driver_availability(board_config, manifests))

                init_order, cycle_err = pipeline.topological_sort(manifests)
                if cycle_err:
                    errors.append(cycle_err)

                self.assertEqual(errors, [], msg="\n".join(errors))

#Verify critical dependency edges from manifests are preserved. vr, asic, display
# and power_domain are sequenced by systemInit() itself (InitOrderEdgeTests), so only
# edges into the generated loop's types are pinned.
                order_idx = {phase: idx for idx, phase in enumerate(init_order)}
                self.assertLess(order_idx["vr"], order_idx["thermal_sensor"])
                self.assertLess(order_idx["thermal_sensor"], order_idx["thermal"])
                self.assertLess(order_idx["asic"], order_idx["mining"])
                self.assertLess(order_idx["thermal"], order_idx["mining"])
                self.assertLess(order_idx["mining"], order_idx["wifi"])
                self.assertLess(order_idx["wifi"], order_idx["bluetooth"])
                self.assertLess(order_idx["wifi"], order_idx["web_ui"])

    def test_pipeline_cli_accepts_real_manifest_set_for_all_boards(self):
        for board_path in BOARD_PATHS:
            with self.subTest(board=board_path.name):
                with tempfile.TemporaryDirectory() as tmp_dir:
                    output_dir = pathlib.Path(tmp_dir) / "generated"
                    cmd = [
                        sys.executable,
                        str(PIPELINE_PATH),
                        "--board",
                        str(board_path),
                        "--output",
                        str(output_dir),
                    ]
                    for root in EXTRA_ROOTS:
                        cmd += ["--extra-root", str(root)]

                    result = subprocess.run(cmd, capture_output=True, text=True, check=False)
                    self.assertEqual(
                        result.returncode,
                        0,
                        msg=f"pipeline failed:\nstdout:\n{result.stdout}\nstderr:\n{result.stderr}",
                    )

                    for generated in (
                        "board_config.h",
                        "board_config.cpp",
                        "component_manifest.h",
                        "init_order.h",
                        "active_drivers.cmake",
                        "nvs_defaults.csv",
                        "nvs_defaults_apply.h",
                        "nvs_defaults_apply.cpp",
                    ):
                        self.assertTrue((output_dir / generated).exists(), msg=f"missing {generated}")


class InitOrderEdgeTests(unittest.TestCase):
    """system_init sequences some phases itself and skips them in the kInitOrder loop;
    an init_after on those phases would claim an order the firmware does not follow."""

    def test_self_sequenced_phases_declare_no_init_after(self):
        system_init = (ROOT_DIR / "main" / "system_init.cpp").read_text(encoding="utf-8")
        loop_start = system_init.index("GeneratedConfig::kInitOrder[i]")
        skip_block = system_init[loop_start : system_init.index("continue;", loop_start)]
        skipped = set(re.findall(r'strcmp\(type, "([a-z_0-9]+)"\) == 0', skip_block))
        self.assertEqual(skipped, {"vr", "asic", "display", "power_domain"})

        offenders = []
        for path in list_manifest_paths():
            manifest = load_yaml(path) or {}
            for entry in manifest.get("provides") or []:
                if entry.get("type") in skipped and "init_after" in entry:
                    offenders.append(f"{path}: provides {entry['type']}")
            for name, driver in (manifest.get("drivers") or {}).items():
                if driver.get("init_phase") in skipped and "init_after" in driver:
                    offenders.append(f"{path}: drivers.{name}")
        self.assertEqual(offenders, [])


if __name__ == "__main__":
    unittest.main(verbosity=2)
