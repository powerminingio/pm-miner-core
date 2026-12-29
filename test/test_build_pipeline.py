#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""
Unit tests for tools/build_pipeline.py.
"""

import argparse
import contextlib
import copy
import importlib.util
import io
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest
from unittest import mock

import yaml


ROOT_DIR = pathlib.Path(
    os.path.relpath(pathlib.Path(__file__).resolve().parents[1], pathlib.Path.cwd())
)
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from pipeline_loader import PIPELINE_PATH, grouped_vrs, load_build_pipeline  # noqa: E402,F401

pipeline = load_build_pipeline()


class BuildPipelineTests(unittest.TestCase):
    def test_validate_manifest_requires_driver_fields(self):
        manifest = {
            "component": {"name": "asic", "namespace": "PMAsic"},
            "drivers": {"bm1370": {}},
        }
        errors = pipeline.validate_manifest(manifest, "components/asic/manifest.yaml")
        self.assertTrue(any("drivers.bm1370.sources is required" in err for err in errors))
        self.assertTrue(any("drivers.bm1370.init_phase is required" in err for err in errors))

    def test_validate_manifest_allows_board_limited_vr_driver(self):
        manifest = {
            "component": {"name": "tps536", "namespace": "PMVoltageRegulator"},
            "drivers": {
                "tps53647": {
                    "sources": ["tps536_driver.cpp"],
                    "config_struct": "VRConfig",
                    "init_phase": "vr",
                    "limits_source": "board",
                }
            },
        }
        errors = pipeline.validate_manifest(manifest, "components/voltage_regulator/tps536/manifest.yaml")
        self.assertFalse(any(".voltage_ranges is required" in err for err in errors), msg=str(errors))
        self.assertFalse(any(".max_current is required" in err for err in errors), msg=str(errors))

    def test_validate_manifest_rejects_unknown_vr_limits_source(self):
        manifest = {
            "component": {"name": "tps536", "namespace": "PMVoltageRegulator"},
            "drivers": {
                "tps53647": {
                    "sources": ["tps536_driver.cpp"],
                    "config_struct": "VRConfig",
                    "init_phase": "vr",
                    "limits_source": "chip",
                }
            },
        }
        errors = pipeline.validate_manifest(manifest, "components/voltage_regulator/tps536/manifest.yaml")
        self.assertTrue(any(".limits_source must be 'driver' or 'board'" in err for err in errors))

    def test_validate_manifest_rejects_unknown_vr_power_good_value(self):
        # A required power-good pin is a board_fields entry, so the manifest key only knows optional
        # and unsupported.
        manifest = {
            "component": {"name": "dumb_vr", "namespace": "PMVoltageRegulator"},
            "drivers": {
                "dumb": {
                    "sources": ["dumb_vr_driver.cpp"],
                    "config_struct": "VRConfig",
                    "init_phase": "vr",
                    "limits_source": "board",
                    "voltage_interface": "none",
                    "power_good": "required",
                }
            },
        }
        errors = pipeline.validate_manifest(manifest, "components/voltage_regulator/dumb/manifest.yaml")
        self.assertTrue(any(".power_good must be 'optional' or 'unsupported'" in err for err in errors),
                        msg=str(errors))

    def test_validate_manifest_allows_fixed_i2c_vr_driver(self):
        manifest = {
            "component": {"name": "ds4412", "namespace": "PMVoltageRegulator"},
            "drivers": {
                "ds4412": {
                    "sources": ["ds4412_driver.cpp"],
                    "config_struct": "VRConfig",
                    "init_phase": "vr",
                    "limits_source": "board",
                    "fixed_i2c_address": 0x48,
                    "board_fields": [
                        "fs0_resistor_ohms",
                        "fs1_resistor_ohms",
                        "output",
                        "feedback_upper_resistor_ohms",
                    ],
                }
            },
        }
        errors = pipeline.validate_manifest(
            manifest, "components/voltage_regulator/ds4412/manifest.yaml"
        )
        self.assertEqual(errors, [], msg=str(errors))

    def test_validate_manifest_rejects_invalid_fixed_i2c_address(self):
        manifest = {
            "component": {"name": "ds4412", "namespace": "PMVoltageRegulator"},
            "drivers": {
                "ds4412": {
                    "sources": ["ds4412_driver.cpp"],
                    "config_struct": "VRConfig",
                    "init_phase": "vr",
                    "limits_source": "board",
                    "fixed_i2c_address": 0x02,
                }
            },
        }
        errors = pipeline.validate_manifest(
            manifest, "components/voltage_regulator/ds4412/manifest.yaml"
        )
        self.assertTrue(any(".fixed_i2c_address must be" in err for err in errors))

    def test_load_manifests_skips_malformed_entries(self):
        with tempfile.TemporaryDirectory() as tmp_dir:
            components_dir = pathlib.Path(tmp_dir)

            bad_dir = components_dir / "bad_component"
            bad_dir.mkdir(parents=True, exist_ok=True)
            (bad_dir / "manifest.yaml").write_text("drivers: {}\n", encoding="utf-8")

            good_dir = components_dir / "good_component"
            good_dir.mkdir(parents=True, exist_ok=True)
            (good_dir / "manifest.yaml").write_text(
                textwrap.dedent(
                    """
                    component:
                      name: good_component
                      namespace: PMGood
                    drivers:
                      good_driver:
                        sources:
                          - good_driver.cpp
                        init_phase: good
                    """
                ).strip()
                + "\n",
                encoding="utf-8",
            )

            manifests = pipeline.load_manifests(str(components_dir))
            self.assertIn("good_component", manifests)
            self.assertNotIn("bad_component", manifests)

    def test_validate_gpio_conflicts_detects_pin_reuse(self):
        board_cfg = {
            "i2c": {"buses": [{"id": "main", "sda": 8, "scl": 9}]},
            "uart": {"buses": [{"id": "uart1", "tx": 8, "rx": 18, "baud_rate": 115200}]},
            "asic": [{"name": "asic0", "reset_pin": 5}],
        }
        errors = pipeline.validate_gpio_conflicts(board_cfg)
        self.assertEqual(len(errors), 1)
        self.assertIn("GPIO conflict: 8 used by i2c.main.sda and uart.uart1.tx", errors[0])

    def test_validate_gpio_conflicts_includes_asic_mode_pin(self):
        board_cfg = {
            "uart": {"buses": [{"id": "uart1", "tx": 17, "rx": 18, "baud_rate": 115200}]},
            "asic": [{"name": "asic0", "reset_pin": 5, "mode_pin": 17}],
        }
        errors = pipeline.validate_gpio_conflicts(board_cfg)
        self.assertEqual(len(errors), 1)
        self.assertIn("uart.uart1.tx", errors[0])
        self.assertIn("asic.asic0.mode_pin", errors[0])

    def test_validate_gpio_conflicts_allows_missing_asic_reset_pin(self):
        board_cfg = {
            "asic": [{"name": "asic0", "mode_pin": "GPIO1"}],
        }
        errors = pipeline.validate_gpio_conflicts(board_cfg)
        self.assertEqual(errors, [])

    def test_validate_gpio_conflicts_ignores_gpio_num_nc(self):
        board_cfg = {
            "asic": [
                {"name": "asic0", "reset_pin": "GPIO_NUM_NC"},
                {"name": "asic1", "reset_pin": "GPIO_NUM_NC"},
            ],
            "voltage_regulator": grouped_vrs(auxiliary=[
                {"name": "vr0", "enable_pin": "GPIO_NUM_NC"},
            ]),
        }
        errors = pipeline.validate_gpio_conflicts(board_cfg)
        self.assertEqual(
            errors,
            [],
            msg=(
                "GPIO_NUM_NC is a sentinel for unconnected pins and must not participate "
                "in GPIO conflict detection."
            ),
        )

    def test_validate_gpio_conflicts_normalizes_gpio_symbolic_forms(self):
        board_cfg = {
            "i2c": {"buses": [{"id": "main", "sda": "GPIO5", "scl": 9}]},
            "asic": [{"name": "asic0", "reset_pin": 5}],
            "voltage_regulator": grouped_vrs(auxiliary=[{"name": "vr0", "enable_pin": "GPIO_NUM_5"}]),
        }
        errors = pipeline.validate_gpio_conflicts(board_cfg)

#All forms of the same physical pin must collide:
# 5, GPIO5, and GPIO_NUM_5 are equivalent.
        self.assertEqual(
            len(errors),
            2,
            msg=(
                "GPIO conflict detection should normalize numeric and symbolic pin forms "
                "(e.g., 5, GPIO5, GPIO_NUM_5)."
            ),
        )
        self.assertTrue(any("i2c.main.sda" in err for err in errors))
        self.assertTrue(any("asic.asic0.reset_pin" in err for err in errors))
        self.assertTrue(any("vr.vr0.enable_pin" in err for err in errors))

    def test_validate_gpio_conflicts_includes_st7789_i80_data_pins(self):
        board_cfg = {
            "display": [
                {
                    "platform": "st7789",
                    "name": "disp0",
                    "interface": "i80",
                    "dc_pin": 7,
                    "cs_pin": 6,
                    "wr_pin": 8,
                    "data_pins": [39, 40, 41, 42, 45, 46, 47, 48],
                }
            ],
            "asic": [{"name": "asic0", "reset_pin": 39}],
        }
        errors = pipeline.validate_gpio_conflicts(board_cfg)
        self.assertEqual(len(errors), 1)
        self.assertIn("display.disp0.data_pins[0]", errors[0])
        self.assertIn("asic.asic0.reset_pin", errors[0])

    def test_validate_gpio_conflicts_includes_st7789_i80_control_pins(self):
        board_cfg = {
            "display": [
                {
                    "platform": "st7789",
                    "name": "disp0",
                    "interface": "i80",
                    "dc_pin": 7,
                    "cs_pin": 6,
                    "wr_pin": 8,
                    "rd_pin": 9,
                    "power_pin": 15,
                    "data_pins": [39, 40, 41, 42, 45, 46, 47, 48],
                }
            ],
            "voltage_regulator": grouped_vrs(auxiliary=[{"name": "vr0", "enable_pin": 15}]),
        }
        errors = pipeline.validate_gpio_conflicts(board_cfg)
        self.assertEqual(len(errors), 1)
        self.assertIn("display.disp0.power_pin", errors[0])
        self.assertIn("vr.vr0.enable_pin", errors[0])

    def test_validate_uart_bus_references_accepts_declared_bus(self):
        board_cfg = {
            "uart": {"buses": [{"id": "uart1", "tx": 17, "rx": 18, "baud_rate": 115200}]},
            "asic": [{"name": "asic0", "uart_bus": "uart1"}],
        }
        self.assertEqual(pipeline.validate_uart_bus_references(board_cfg), [])

    def test_validate_uart_bus_references_rejects_unknown_bus(self):
        board_cfg = {
            "uart": {"buses": [{"id": "uart1", "tx": 17, "rx": 18, "baud_rate": 115200}]},
            "asic": [{"name": "asic0", "uart_bus": "uart2"}],
        }
        errors = pipeline.validate_uart_bus_references(board_cfg)
        self.assertEqual(len(errors), 1)
        self.assertIn("asic[0]: uart_bus 'uart2' not found in uart.buses", errors[0])

    def test_validate_i2c_conflicts_rejects_non_combo_sharing(self):
        board_cfg = {
            "voltage_regulator": grouped_vrs(hash_engine=[{"name": "vr0", "i2c_bus": "main", "i2c_address": 0x2C}]),
            "thermal": {
                "sensors": [{"name": "temp0", "i2c_bus": "main", "i2c_address": 0x2C}],
                "fans": [{"name": "fan0", "i2c_bus": "main", "i2c_address": 0x2C}],
            },
        }
        errors = pipeline.validate_i2c_conflicts(board_cfg)
        self.assertEqual(len(errors), 1)
        self.assertIn("I2C conflict: bus=main addr=0x2c shared by", errors[0])

        two_way_cfg = {
            "voltage_regulator": grouped_vrs(hash_engine=[{"name": "vr0", "i2c_bus": "main", "i2c_address": 0x2C}]),
            "thermal": {
                "sensors": [{"name": "temp0", "i2c_bus": "main", "i2c_address": 0x2C}],
                "fans": [],
            },
        }
        two_way_errors = pipeline.validate_i2c_conflicts(two_way_cfg)
        self.assertEqual(len(two_way_errors), 1)
        self.assertIn("vr.vr0", two_way_errors[0])
        self.assertIn("sensor.temp0", two_way_errors[0])

    def test_validate_i2c_conflicts_counts_display_users(self):
        board_cfg = {
            "voltage_regulator": grouped_vrs(hash_engine=[{"name": "vr0", "i2c_bus": "main", "i2c_address": 0x3C}]),
            "thermal": {"sensors": [{"name": "temp0", "i2c_bus": "main", "i2c_address": 0x3C}], "fans": []},
            "display": [{"name": "disp0", "i2c_bus": "main", "i2c_address": 0x3C}],
        }
        errors = pipeline.validate_i2c_conflicts(board_cfg)
        self.assertEqual(len(errors), 1)
        self.assertIn("display.disp0", errors[0])

        two_way_cfg = {
            "voltage_regulator": grouped_vrs(),
            "thermal": {"sensors": [{"name": "temp0", "i2c_bus": "main", "i2c_address": 0x3C}], "fans": []},
            "display": [{"name": "disp0", "i2c_bus": "main", "i2c_address": 0x3C}],
        }
        two_way_errors = pipeline.validate_i2c_conflicts(two_way_cfg)
        self.assertEqual(len(two_way_errors), 1)
        self.assertIn("sensor.temp0", two_way_errors[0])
        self.assertIn("display.disp0", two_way_errors[0])

    def test_validate_i2c_conflicts_allows_exact_sensor_fan_combo(self):
        board_cfg = {
            "voltage_regulator": grouped_vrs(),
            "thermal": {
                "sensors": [{"name": "temp0", "i2c_bus": "main", "i2c_address": 0x4C}],
                "fans": [{"name": "fan0", "i2c_bus": "main", "i2c_address": 0x4C}],
            },
            "display": [],
        }
        self.assertEqual(pipeline.validate_i2c_conflicts(board_cfg), [])

    def test_validate_i2c_conflicts_allows_emc2302_channel_sharing(self):
        board_cfg = {
            "voltage_regulator": grouped_vrs(),
            "thermal": {
                "sensors": [],
                "fans": [
                    {
                        "platform": "emc2302",
                        "name": "fan0",
                        "i2c_bus": "main",
                        "i2c_address": 0x2E,
                        "pwm_channel": 0,
                    },
                    {
                        "platform": "emc2302",
                        "name": "fan1",
                        "i2c_bus": "main",
                        "i2c_address": 0x2E,
                        "pwm_channel": 1,
                    },
                ],
            },
            "display": [],
        }
        self.assertEqual(pipeline.validate_i2c_conflicts(board_cfg), [])

    def test_i2c_fan_sharing_follows_the_manifest_fan_channels(self):
        # The exemption is a manifest trait, not a platform name.
        def two_fans(platform):
            return {
                "voltage_regulator": grouped_vrs(),
                "thermal": {
                    "sensors": [],
                    "fans": [
                        {"platform": platform, "name": "fan0", "i2c_bus": "main",
                         "i2c_address": 0x2E, "pwm_channel": 0},
                        {"platform": platform, "name": "fan1", "i2c_bus": "main",
                         "i2c_address": 0x2E, "pwm_channel": 1},
                    ],
                },
                "display": [],
            }

        manifests = {
            "dual": {"drivers": {"dual_fan": {"fan_channels": 2}}},
            "single": {"drivers": {"single_fan": {}}},
        }
        pipeline.set_active_driver_specs(manifests)
        try:
            self.assertEqual(pipeline.validate_i2c_conflicts(two_fans("dual_fan")), [])
            errors = pipeline.validate_i2c_conflicts(two_fans("single_fan"))
        finally:
            pipeline._ACTIVE_DRIVER_SPECS = None
        self.assertEqual(len(errors), 1)
        self.assertIn("I2C conflict", errors[0])
        self.assertEqual(pipeline.fan_channel_count("emc2302"), 2)

    def test_validate_i2c_conflicts_ignores_spi_display_without_i2c(self):
        board_cfg = {
            "voltage_regulator": grouped_vrs(),
            "thermal": {
                "sensors": [{"name": "temp0", "i2c_bus": "main", "i2c_address": 0x4C}],
                "fans": [],
            },
            "display": [
                {
                    "platform": "st7789",
                    "name": "disp0",
                    "spi_host": "SPI2_HOST",
                    "mosi_pin": 11,
                    "sclk_pin": 12,
                    "dc_pin": 13,
                    "cs_pin": 14,
                }
            ],
        }
        self.assertEqual(pipeline.validate_i2c_conflicts(board_cfg), [])

    def test_validate_i2c_conflicts_ignores_dumb_vr_without_i2c_address(self):
        board_cfg = {
            "voltage_regulator": grouped_vrs(auxiliary=[
                {"platform": "dumb", "name": "aux_vr", "enable_pin": 7}
            ]),
            "thermal": {
                "sensors": [{"name": "temp0", "i2c_bus": "main", "i2c_address": 0x4C}],
                "fans": [{"name": "fan0", "i2c_bus": "main", "i2c_address": 0x4C}],
            },
            "display": [],
        }
        self.assertEqual(pipeline.validate_i2c_conflicts(board_cfg), [])

    def test_validate_driver_availability_reports_missing_platform(self):
        board_cfg = {
            "asic": [{"platform": "bm1370"}],
            "voltage_regulator": grouped_vrs(),
            "thermal": {"sensors": [], "fans": []},
            "display": [],
        }
        manifests = {
            "asic": {
                "component": {"name": "asic", "namespace": "PMAsic"},
                "drivers": {"other_driver": {"sources": ["x.cpp"], "init_phase": "asic"}},
            }
        }
        errors = pipeline.validate_driver_availability(board_cfg, manifests)
        self.assertEqual(len(errors), 1)
        self.assertIn("Board references platform 'bm1370' but no manifest declares this driver", errors[0])

    def test_validate_driver_availability_accepts_tps53647_platform(self):
        board_cfg = {
            "asic": [],
            "voltage_regulator": grouped_vrs(hash_engine=[{"platform": "tps53647"}]),
            "thermal": {"sensors": [], "fans": []},
            "display": [],
        }
        manifests = {
            "tps536": {
                "component": {"name": "tps536", "namespace": "PMVoltageRegulator"},
                "drivers": {
                    "tps53679": {"sources": ["tps536_driver.cpp"], "init_phase": "vr"},
                    "tps53647": {"sources": ["tps536_driver.cpp"], "init_phase": "vr"},
                },
            }
        }
        errors = pipeline.validate_driver_availability(board_cfg, manifests)
        self.assertEqual(errors, [])

    def test_validate_board_config_rejects_unknown_default_mining_mode(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "mining_modes": {
                "default_mode": "not_a_mode",
                "presets": [
                    {"id": "quiet", "frequency_mhz": 400, "voltage_mv": 320},
                    {"id": "turbo", "frequency_mhz": 500, "voltage_mv": 340},
                ],
            },
        }

        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("mining_modes.default_mode must reference one of mining_modes.presets[].id" in err
                for err in errors),
            msg=str(errors),
        )

    def test_validate_board_config_rejects_out_of_range_spdlog_window_lsb(self):
        # SPDLOG_TIMER[15:0] is a non-zero 16-bit field: 0 stops the counter and anything above
        # 0xFFFF silently truncates into a much shorter window.
        def errors_for(value):
            board_cfg = {
                "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
                "asic": [
                    {
                        "name": "asic_main",
                        "platform": "a3197",
                        "uart_bus": "uart0",
                        "chip_count": 1,
                        "spdlog_window_lsb": value,
                    }
                ],
            }
            return pipeline.validate_board_config(board_cfg)

        for bad in (0, -1, 0x10000, True, "23", 23.5):
            self.assertTrue(
                any("spdlog_window_lsb must be an integer in 1..65535" in err
                    for err in errors_for(bad)),
                msg=f"{bad!r} should be rejected: {errors_for(bad)}",
            )

        for good in (1, 11, 23, 46, 3000, 0xFFFF):
            self.assertFalse(
                any("spdlog_window_lsb" in err for err in errors_for(good)),
                msg=f"{good!r} should be accepted: {errors_for(good)}",
            )

    def test_generate_nvs_defaults_uses_default_mining_mode_preset(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "asic": [
                {
                    "platform": "demoasic",
                    "name": "asic0",
                    "uart_bus": "uart0",
                    "chip_count": 1,
                    "default_frequency": 999,
                    "default_voltage": 999,
                }
            ],
            "mining_modes": {
                "default_mode": "quiet",
                "presets": [
                    {"id": "turbo", "frequency_mhz": 500, "voltage_mv": 340},
                    {"id": "quiet", "frequency_mhz": 400, "voltage_mv": 320},
                ],
            },
        }

        nvs_defaults = pipeline.generate_nvs_defaults_csv(board_cfg)
        self.assertIn("asic_frequency,data,u32,400", nvs_defaults)
        self.assertIn("asic_voltage,data,u32,320", nvs_defaults)
        self.assertIn("mining_mode,data,string,quiet", nvs_defaults)

    def test_generate_nvs_defaults_includes_bitcube_display_preferences(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "physical_ui": {
                "platform": "bitcube_320_ui",
                "theme_default": "light",
                "clock_style_default": "analog",
            },
        }

        nvs_defaults = pipeline.generate_nvs_defaults_csv(board_cfg)
        self.assertIn("lcd_theme,data,string,light", nvs_defaults)
        self.assertIn("lcd_clock_style,data,string,analog", nvs_defaults)
        # Idle dim is off unless the board yaml turns it on.
        self.assertIn("lcd_idle_dim,data,string,off", nvs_defaults)
        board_cfg["physical_ui"]["idle_dim_default"] = True
        self.assertIn("lcd_idle_dim,data,string,on", pipeline.generate_nvs_defaults_csv(board_cfg))

    def test_generate_nvs_defaults_includes_rgb565_display_gamma(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "display": [
                {
                    "platform": "st7789",
                    "name": "main_display",
                    "interface": "spi",
                    "spi_host": "SPI2_HOST",
                    "mosi_pin": "GPIO11",
                    "sclk_pin": "GPIO12",
                    "dc_pin": "GPIO14",
                    "cs_pin": "GPIO10",
                    "width": 170,
                    "height": 320,
                }
            ],
            "physical_ui": {
                "platform": "color_gateway_ui",
                "gamma_default": 2.4,
            },
        }

        nvs_defaults = pipeline.generate_nvs_defaults_csv(board_cfg)
        self.assertIn("lcd_gamma,data,u32,24", nvs_defaults)

    def test_generate_nvs_defaults_includes_rgb565_display_color_temperature(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "display": [
                {
                    "platform": "st7789",
                    "name": "main_display",
                    "interface": "spi",
                    "spi_host": "SPI2_HOST",
                    "mosi_pin": "GPIO11",
                    "sclk_pin": "GPIO12",
                    "dc_pin": "GPIO14",
                    "cs_pin": "GPIO10",
                    "width": 170,
                    "height": 320,
                }
            ],
            "physical_ui": {
                "platform": "color_gateway_ui",
                "color_temperature_default": 7200,
            },
        }

        nvs_defaults = pipeline.generate_nvs_defaults_csv(board_cfg)
        self.assertIn("lcd_color_temp,data,u32,7200", nvs_defaults)

    def test_generate_nvs_defaults_includes_pixel_led_user_defaults(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "pixel_led": [
                {
                    "platform": "ws2812b",
                    "name": "status_strip",
                    "data_pin": "GPIO5",
                    "led_count": 4,
                    "layout": "corners_4",
                    "defaults": {
                        "color_rgb": [0, 128, 255],
                        "brightness": 40,
                        "enabled": False,
                    },
                    "mapping": [
                        {
                            "leds": "all",
                            "source": "mining_running",
                            "type": "fixed",
                            "color": [0, 0, 0],
                        }
                    ],
                }
            ],
        }

        nvs_defaults = pipeline.generate_nvs_defaults_csv(board_cfg)
        self.assertIn("led_color_r,data,u32,0", nvs_defaults)
        self.assertIn("led_color_g,data,u32,128", nvs_defaults)
        self.assertIn("led_color_b,data,u32,255", nvs_defaults)
        self.assertIn("led_bright,data,u32,40", nvs_defaults)
        # led_enabled is a bool at runtime (getBool/setBool -> u8), so it must ship as u8.
        self.assertIn("led_enabled,data,u8,0", nvs_defaults)
        self.assertNotIn("led_enabled,data,u32", nvs_defaults)

        apply_cpp = pipeline.generate_nvs_defaults_apply_cpp(board_cfg)
        self.assertIn('cfg_mgr.setUint8("led_enabled", 0U);', apply_cpp)

        source = pipeline.generate_board_source(board_cfg)
        self.assertIn("static const PixelLedUserDefaults pixel_led_user_defaults", source)
        self.assertIn("getPixelLedUserDefaults()", source)

    def test_validate_board_config_requires_display_fields(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "display": [{"platform": "ssd1306", "name": "disp0", "i2c_bus": "i2c0"}],
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("display[0]: missing required field 'i2c_address'" in err for err in errors),
            msg=f"expected display field error, got: {errors}",
        )

    def test_validate_board_config_requires_spi_fields_for_st7789(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "display": [{"platform": "st7789", "name": "disp0"}],
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("display[0]: missing required field 'spi_host'" in err for err in errors),
            msg=f"expected spi_host validation error, got: {errors}",
        )
        self.assertTrue(
            any("display[0]: missing required field 'mosi_pin'" in err for err in errors),
            msg=f"expected mosi_pin validation error, got: {errors}",
        )
        self.assertTrue(
            any("display[0]: missing required field 'sclk_pin'" in err for err in errors),
            msg=f"expected sclk_pin validation error, got: {errors}",
        )
        self.assertTrue(
            any("display[0]: missing required field 'dc_pin'" in err for err in errors),
            msg=f"expected dc_pin validation error, got: {errors}",
        )
        self.assertTrue(
            any("display[0]: missing required field 'cs_pin'" in err for err in errors),
            msg=f"expected cs_pin validation error, got: {errors}",
        )

    def test_validate_board_config_accepts_st7789_without_i2c_fields(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "display": [
                {
                    "platform": "st7789",
                    "name": "disp0",
                    "spi_host": "SPI2_HOST",
                    "mosi_pin": 11,
                    "sclk_pin": 12,
                    "dc_pin": 13,
                    "cs_pin": 14,
                    "reset_pin": 15,
                    "backlight_pin": 16,
                    "spi_clock_hz": 40000000,
                    "rotation": 270,
                    "invert_color": True,
                }
            ],
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertFalse(
            any("display[0]: missing required field 'i2c_bus'" in err for err in errors),
            msg=f"st7789 should not require i2c_bus: {errors}",
        )
        self.assertFalse(
            any("display[0]: missing required field 'i2c_address'" in err for err in errors),
            msg=f"st7789 should not require i2c_address: {errors}",
        )

    def test_validate_board_config_accepts_a_rotation_mode_of_the_display(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "display": [
                {
                    "platform": "st7365p",
                    "name": "disp0",
                    "spi_host": "SPI2_HOST",
                    "mosi_pin": 11,
                    "sclk_pin": 12,
                    "dc_pin": 13,
                    "cs_pin": 14,
                    "rotation_180_mode": "base_madctl_reversed_rows",
                }
            ],
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertFalse(
            any("rotation_180_mode" in err for err in errors),
            msg=f"unexpected rotation_180_mode validation error: {errors}",
        )

    def test_display_default_resolution_comes_from_the_driver_manifest(self):
        # The generator hard-coded 240x240 for st7789 and 320x480 for st7365p; each display manifest
        # now declares it.
        self.assertEqual(pipeline.display_default_resolution("st7789"), (240, 240))
        self.assertEqual(pipeline.display_default_resolution("ssd1306"), (128, 64))
        self.assertEqual(pipeline.display_default_resolution("unknown_display"), (128, 64))
        source = pipeline.generate_board_source({
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "display": [{"platform": "st7789", "name": "tft", "mosi_pin": 11, "sclk_pin": 12,
                         "dc_pin": 13, "cs_pin": 14}],
        })
        self.assertIn(".width = 240", source)
        self.assertIn(".height = 240", source)

    def test_validate_manifest_rejects_a_malformed_default_resolution(self):
        manifest = {
            "component": {"name": "disp", "namespace": "PMDisplay"},
            "drivers": {"d": {"sources": ["d.cpp"], "init_phase": "display",
                              "config_struct": "DisplayConfig",
                              "default_resolution": [320]}},
        }
        errors = pipeline.validate_manifest(manifest, "m.yaml")
        self.assertIn("m.yaml: drivers.d.default_resolution must be [width, height] in positive "
                      "pixels", errors)

    def test_display_source_generation_names_no_display_chip(self):
        # i80 data pins and pixel clock follow the i80_capable trait, not st7789.
        pipeline_text = (ROOT_DIR / "tools" / "build_pipeline.py").read_text(encoding="utf-8")
        body = pipeline_text[pipeline_text.index("    # Display configurations\n"):
                             pipeline_text.index("    # Pixel LED")]
        for chip in ("'st7789'", "'st7365p'", "is_st7789", "is_st7365p", "chip_variant"):
            self.assertNotIn(chip, body)
        self.assertNotIn("_chip_variant(", pipeline_text)

    def test_validate_board_config_requires_i80_fields_for_st7789_i80(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "display": [
                {
                    "platform": "st7789",
                    "name": "disp0",
                    "interface": "i80",
                }
            ],
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("display[0]: missing required field 'wr_pin'" in err for err in errors),
            msg=f"expected wr_pin validation error, got: {errors}",
        )
        self.assertTrue(
            any("display[0]: missing required field 'data_pins'" in err for err in errors),
            msg=f"expected data_pins validation error, got: {errors}",
        )
        self.assertFalse(
            any("display[0]: missing required field 'spi_host'" in err for err in errors),
            msg=f"i80 mode should not require spi_host: {errors}",
        )

    def test_validate_board_config_rejects_invalid_st7789_i80_data_pins(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "display": [
                {
                    "platform": "st7789",
                    "name": "disp0",
                    "interface": "i80",
                    "dc_pin": 7,
                    "cs_pin": 6,
                    "wr_pin": 8,
                    "data_pins": [39, 40, 41, 42, 45, 46, 47],
                }
            ],
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("data_pins must be a list of exactly 8 GPIO values" in err for err in errors),
            msg=f"expected data_pins length validation error, got: {errors}",
        )

    def test_validate_board_config_rejects_invalid_st7789_interface(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "display": [
                {
                    "platform": "st7789",
                    "name": "disp0",
                    "interface": "parallel",
                    "spi_host": "SPI2_HOST",
                    "mosi_pin": 11,
                    "sclk_pin": 12,
                    "dc_pin": 13,
                    "cs_pin": 14,
                }
            ],
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("interface must be 'spi' or 'i80'" in err for err in errors),
            msg=f"expected interface validation error, got: {errors}",
        )

    def test_validate_board_config_rejects_invalid_st7789_i80_pclk(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "display": [
                {
                    "platform": "st7789",
                    "name": "disp0",
                    "interface": "i80",
                    "dc_pin": 7,
                    "cs_pin": 6,
                    "wr_pin": 8,
                    "data_pins": [39, 40, 41, 42, 45, 46, 47, 48],
                    "i80_pclk_hz": 0,
                }
            ],
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("i80_pclk_hz must be a positive integer" in err for err in errors),
            msg=f"expected i80_pclk_hz validation error, got: {errors}",
        )

    def test_validate_board_config_rejects_invalid_st7789_rotation(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "display": [
                {
                    "platform": "st7789",
                    "name": "disp0",
                    "spi_host": "SPI2_HOST",
                    "mosi_pin": 11,
                    "sclk_pin": 12,
                    "dc_pin": 13,
                    "cs_pin": 14,
                    "rotation": 45,
                }
            ],
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("rotation 45 must be one of 0, 90, 180, 270" in err for err in errors),
            msg=f"expected invalid rotation error, got: {errors}",
        )

    def test_validate_board_config_accepts_st7789_rotation_deg_alias(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "display": [
                {
                    "platform": "st7789",
                    "name": "disp0",
                    "spi_host": "SPI2_HOST",
                    "mosi_pin": 11,
                    "sclk_pin": 12,
                    "dc_pin": 13,
                    "cs_pin": 14,
                    "rotation_deg": 90,
                }
            ],
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertFalse(
            any("rotation" in err for err in errors),
            msg=f"unexpected rotation validation error: {errors}",
        )

    def test_validate_board_config_rejects_boolean_st7789_rotation(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "display": [
                {
                    "platform": "st7789",
                    "name": "disp0",
                    "spi_host": "SPI2_HOST",
                    "mosi_pin": 11,
                    "sclk_pin": 12,
                    "dc_pin": 13,
                    "cs_pin": 14,
                    "rotation": True,
                }
            ],
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("rotation must be one of 0, 90, 180, 270" in err for err in errors),
            msg=f"expected boolean-rotation validation error, got: {errors}",
        )

    def test_validate_board_config_requires_i2c_addresses_for_all_i2c_chips(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "voltage_regulator": grouped_vrs(hash_engine=[
                {
                    "platform": "tps546d24a",
                    "name": "vr0",
                    "i2c_bus": "i2c0",
                    "voltage_range": [800, 1400],
                    "current_limit": 20000,
                }
            ]),
            "thermal": {
                "sensors": [
                    {
                        "platform": "emc2101",
                        "name": "temp0",
                        "zone": "asic",
                        "i2c_bus": "i2c0",
                    }
                ],
                "fans": [
                    {
                        "platform": "emc2101",
                        "name": "fan0",
                        "i2c_bus": "i2c0",
                    }
                ],
            },
            "display": [{"platform": "ssd1306", "name": "disp0", "i2c_bus": "i2c0"}],
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("voltage_regulator.hash_engine[0]: missing required field 'i2c_address'" in err for err in errors),
            msg=f"expected VR i2c_address validation error, got: {errors}",
        )
        self.assertTrue(
            any("thermal.sensors[0]: missing required field 'i2c_address'" in err for err in errors),
            msg=f"expected thermal sensor i2c_address validation error, got: {errors}",
        )
        self.assertTrue(
            any("thermal.fans[0]: missing required field 'i2c_address'" in err for err in errors),
            msg=f"expected thermal fan i2c_address validation error, got: {errors}",
        )
        self.assertTrue(
            any("display[0]: missing required field 'i2c_address'" in err for err in errors),
            msg=f"expected display i2c_address validation error, got: {errors}",
        )

    def test_validate_board_config_rejects_out_of_range_i2c_addresses(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "voltage_regulator": grouped_vrs(hash_engine=[
                {
                    "platform": "tps546d24a",
                    "name": "vr0",
                    "i2c_bus": "i2c0",
                    "i2c_address": 0x02,
                    "voltage_range": [800, 1400],
                    "current_limit": 20000,
                }
            ]),
            "thermal": {
                "sensors": [
                    {
                        "platform": "emc2101",
                        "name": "temp0",
                        "zone": "asic",
                        "i2c_bus": "i2c0",
                        "i2c_address": 0x78,
                    }
                ],
                "fans": [
                    {
                        "platform": "emc2101",
                        "name": "fan0",
                        "i2c_bus": "i2c0",
                        "i2c_address": 0x00,
                    }
                ],
            },
            "display": [
                {
                    "platform": "ssd1306",
                    "name": "disp0",
                    "i2c_bus": "i2c0",
                    "i2c_address": 0x7F,
                }
            ],
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("voltage_regulator.hash_engine[0].i2c_address" in err for err in errors),
            msg=f"expected VR i2c_address range error, got: {errors}",
        )
        self.assertTrue(
            any("thermal.sensors[0].i2c_address" in err for err in errors),
            msg=f"expected thermal sensor i2c_address range error, got: {errors}",
        )
        self.assertTrue(
            any("thermal.fans[0].i2c_address" in err for err in errors),
            msg=f"expected thermal fan i2c_address range error, got: {errors}",
        )
        self.assertTrue(
            any("display[0].i2c_address" in err for err in errors),
            msg=f"expected display i2c_address range error, got: {errors}",
        )

    def test_validate_board_config_allows_ds4412_without_board_i2c_address(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "asic": [
                {
                    "platform": "bm1370",
                    "name": "asic0",
                    "uart_bus": "uart1",
                    "reset_pin": 5,
                    "chip_count": 1,
                    "default_frequency": 500,
                    "default_voltage": 1000,
                }
            ],
            "voltage_regulator": grouped_vrs(hash_engine=[
                {
                    "platform": "ds4412",
                    "name": "vr0",
                    "i2c_bus": "i2c0",
                    "voltage_range": [800, 1200],
                    "current_limit": 0,
                    "fs0_resistor_ohms": 4700,
                    "fs1_resistor_ohms": 4700,
                    "output": "out0",
                    "feedback_upper_resistor_ohms": 1000,
                }
            ]),
        }
        manifests = {
            "ds4412": {
                "drivers": {
                    "ds4412": {
                        "config_struct": "VRConfig",
                        "init_phase": "vr",
                        "limits_source": "board",
                        "fixed_i2c_address": 0x48,
                        "board_fields": [
                            "fs0_resistor_ohms",
                            "fs1_resistor_ohms",
                            "output",
                            "feedback_upper_resistor_ohms",
                        ],
                    }
                }
            }
        }
        errors = pipeline.validate_board_config(board_cfg, manifests)
        self.assertFalse(
            any("missing required field 'i2c_address'" in err for err in errors),
            msg=f"unexpected fixed-address validation error: {errors}",
        )

    def test_validate_board_config_rejects_ds4412_board_i2c_address_override(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "voltage_regulator": grouped_vrs(hash_engine=[
                {
                    "platform": "ds4412",
                    "name": "vr0",
                    "i2c_bus": "i2c0",
                    "i2c_address": 0x49,
                    "voltage_range": [800, 1200],
                    "current_limit": 0,
                    "fs0_resistor_ohms": 4700,
                    "fs1_resistor_ohms": 4700,
                    "output": "out0",
                    "feedback_upper_resistor_ohms": 1000,
                }
            ]),
        }
        manifests = {
            "ds4412": {
                "drivers": {
                    "ds4412": {
                        "config_struct": "VRConfig",
                        "init_phase": "vr",
                        "limits_source": "board",
                        "fixed_i2c_address": 0x48,
                        "board_fields": [
                            "fs0_resistor_ohms",
                            "fs1_resistor_ohms",
                            "output",
                            "feedback_upper_resistor_ohms",
                        ],
                    }
                }
            }
        }
        errors = pipeline.validate_board_config(board_cfg, manifests)
        self.assertTrue(any("i2c_address is fixed by manifest" in err for err in errors))

    def test_validate_board_config_allows_ds4412_unused_channel_open(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "voltage_regulator": grouped_vrs(hash_engine=[
                {
                    "platform": "ds4412",
                    "name": "vr0",
                    "i2c_bus": "i2c0",
                    "voltage_range": [900, 1100],
                    "current_limit": 0,
                    "fs0_resistor_ohms": 7500,
                    "fs1_resistor_ohms": 0,
                    "output": "out0",
                    "feedback_upper_resistor_ohms": 649,
                }
            ]),
            "thermal": {
                "thresholds": [
                    {
                        "zone": "voltage_regulator",
                        "warning_temp": 70,
                        "critical_temp": 80,
                        "shutdown_temp": 90,
                    }
                ]
            },
        }
        manifests = {
            "ds4412": {
                "drivers": {
                    "ds4412": {
                        "config_struct": "VRConfig",
                        "init_phase": "vr",
                        "limits_source": "board",
                        "fixed_i2c_address": 0x48,
                        "board_fields": [
                            "fs0_resistor_ohms",
                            "fs1_resistor_ohms",
                            "output",
                            "feedback_upper_resistor_ohms",
                        ],
                    }
                }
            }
        }
        errors = pipeline.validate_board_config(board_cfg, manifests)
        self.assertFalse(any("fs1_resistor_ohms" in err for err in errors), msg=str(errors))

    def test_validate_board_config_rejects_ds4412_open_selected_channel(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "voltage_regulator": grouped_vrs(hash_engine=[
                {
                    "platform": "ds4412",
                    "name": "vr0",
                    "i2c_bus": "i2c0",
                    "voltage_range": [900, 1100],
                    "current_limit": 0,
                    "fs0_resistor_ohms": 0,
                    "fs1_resistor_ohms": 7500,
                    "output": "out0",
                    "feedback_upper_resistor_ohms": 649,
                }
            ]),
            "thermal": {
                "thresholds": [
                    {
                        "zone": "voltage_regulator",
                        "warning_temp": 70,
                        "critical_temp": 80,
                        "shutdown_temp": 90,
                    }
                ]
            },
        }
        manifests = {
            "ds4412": {
                "drivers": {
                    "ds4412": {
                        "config_struct": "VRConfig",
                        "init_phase": "vr",
                        "limits_source": "board",
                        "fixed_i2c_address": 0x48,
                        "board_fields": [
                            "fs0_resistor_ohms",
                            "fs1_resistor_ohms",
                            "output",
                            "feedback_upper_resistor_ohms",
                        ],
                    }
                }
            }
        }
        # The open-selected-channel cross-field rule belongs to the driver
        # (DS4412Driver::validateHardwareConfig, covered by test_ds4412_driver
        # initialize_rejects_open_selected_channel_resistor); the generator does not reject it.
        errors = pipeline.validate_board_config(board_cfg, manifests)
        self.assertFalse(any("selected output" in err for err in errors), msg=str(errors))

    def test_validate_board_config_accepts_gpio_pgood_driver_fields(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "voltage_regulator": grouped_vrs(auxiliary=[
                {
                    "platform": "gpio_pgood",
                    "name": "vr0",
                    "enable_pin": 10,
                    "power_good_pin": 11,
                    "i2c_bus": "unused",
                    "voltage_range": [0, 0],
                    "current_limit": 0,
                }
            ]),
            "thermal": {
                "thresholds": [
                    {
                        "zone": "voltage_regulator",
                        "warning_temp": 70,
                        "critical_temp": 80,
                        "shutdown_temp": 90,
                    }
                ]
            },
        }
        manifests = {
            "gpio_pgood_vr": {
                "drivers": {
                    "gpio_pgood": {
                        "config_struct": "VRConfig",
                        "init_phase": "vr",
                        "limits_source": "board",
                        "board_fields": ["enable_pin", "power_good_pin"],
                    }
                }
            }
        }
        errors = pipeline.validate_board_config(board_cfg, manifests)
        self.assertEqual(errors, [], msg=str(errors))

    def test_validate_board_config_rejects_invalid_power_good_pin(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "voltage_regulator": grouped_vrs(auxiliary=[
                {
                    "platform": "gpio_pgood",
                    "name": "vr0",
                    "enable_pin": 10,
                    "power_good_pin": "GPIO_NUM_NC",
                    "i2c_bus": "unused",
                    "voltage_range": [0, 0],
                    "current_limit": 0,
                }
            ]),
        }
        manifests = {
            "gpio_pgood_vr": {
                "drivers": {
                    "gpio_pgood": {
                        "config_struct": "VRConfig",
                        "init_phase": "vr",
                        "limits_source": "board",
                        "board_fields": ["enable_pin", "power_good_pin"],
                    }
                }
            }
        }
        errors = pipeline.validate_board_config(board_cfg, manifests)
        self.assertTrue(any("power_good_pin cannot be GPIO_NUM_NC" in err for err in errors))

    def test_validate_board_config_requires_thermal_sensor_zone(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "thermal": {
                "sensors": [
                    {
                        "platform": "emc2101",
                        "name": "temp0",
                        "i2c_bus": "i2c0",
                        "i2c_address": 0x4C,
                    }
                ]
            },
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("thermal.sensors[0]: missing required field 'zone'" in err for err in errors),
            msg=f"expected missing-zone validation error, got: {errors}",
        )

    def test_validate_board_config_requires_thresholds_for_auto_zones(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "asic": [
                {
                    "platform": "bm1370",
                    "name": "asic0",
                    "uart_bus": "uart1",
                    "reset_pin": 5,
                    "chip_count": 1,
                    "default_frequency": 500,
                    "default_voltage": 1200,
                }
            ],
            "voltage_regulator": grouped_vrs(hash_engine=[
                {
                    "platform": "tps546d24a",
                    "name": "vr0",
                    "i2c_bus": "i2c0",
                    "i2c_address": 0x24,
                    "voltage_range": [800, 1400],
                    "current_limit": 20000,
                }
            ]),
            "thermal": {
                "thresholds": [
                    {
                        "zone": "asic",
                        "warning_temp": 75,
                        "critical_temp": 85,
                        "shutdown_temp": 95,
                    }
                ]
            },
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("missing thresholds for required zone 'voltage_regulator'" in err for err in errors),
            msg=f"expected missing voltage_regulator threshold error, got: {errors}",
        )

    def test_validate_board_config_rejects_invalid_thermal_pid_settings(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "thermal": {
                "pid": {
                    "target_temp": "high",
                    "kp": True,
                    "output_min": 15,
                    "output_max": 100,
                }
            },
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("thermal.pid.target_temp must be numeric" in err for err in errors),
            msg=f"expected target_temp numeric validation error, got: {errors}",
        )
        self.assertTrue(
            any("thermal.pid.kp must be numeric" in err for err in errors),
            msg=f"expected kp numeric validation error, got: {errors}",
        )
        self.assertTrue(
            any("thermal.pid.output_min is not supported" in err for err in errors),
            msg=f"expected output_min deprecation error, got: {errors}",
        )
        self.assertTrue(
            any("thermal.pid.output_max is not supported" in err for err in errors),
            msg=f"expected output_max deprecation error, got: {errors}",
        )

    def test_validate_board_config_rejects_non_mapping_thermal_pid(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "thermal": {
                "pid": ["invalid"],
            },
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("thermal.pid must be a mapping" in err for err in errors),
            msg=f"expected thermal.pid mapping validation error, got: {errors}",
        )

    def test_validate_driver_availability_reports_missing_display_platform(self):
        board_cfg = {
            "asic": [],
            "voltage_regulator": grouped_vrs(),
            "thermal": {"sensors": [], "fans": []},
            "display": [{"platform": "ssd1306"}],
        }
        manifests = {
            "display": {
                "component": {"name": "display", "namespace": "PMDisplay"},
                "drivers": {"other_display": {"sources": ["x.cpp"], "init_phase": "display"}},
            }
        }
        errors = pipeline.validate_driver_availability(board_cfg, manifests)
        self.assertEqual(len(errors), 1)
        self.assertIn("Board references platform 'ssd1306' but no manifest declares this driver", errors[0])

    def test_topological_sort_orders_phases(self):
        manifests = {
            "a": {
                "component": {"name": "a", "namespace": "A"},
                "drivers": {"drv_a": {"sources": ["a.cpp"], "init_phase": "alpha"}},
            },
            "b": {
                "component": {"name": "b", "namespace": "B"},
                "drivers": {
                    "drv_b": {
                        "sources": ["b.cpp"],
                        "init_phase": "beta",
                        "init_after": ["alpha"],
                    }
                },
            },
            "c": {
                "component": {"name": "c", "namespace": "C"},
                "provides": [{"type": "gamma", "init_after": ["beta"]}],
            },
        }
        order, err = pipeline.topological_sort(manifests)
        self.assertIsNone(err)
        self.assertEqual(order, ["alpha", "beta", "gamma"])

    def test_topological_sort_reports_unknown_phase_dependency(self):
        manifests = {
            "a": {
                "component": {"name": "a", "namespace": "A"},
                "drivers": {
                    "drv_a": {"sources": ["a.cpp"], "init_phase": "alpha", "init_after": ["ghost"]}
                },
            }
        }
        order, err = pipeline.topological_sort(manifests)
        self.assertIsNone(order)
        self.assertIn("depends on 'ghost'", err)

    def test_topological_sort_reports_cycle(self):
        manifests = {
            "a": {
                "component": {"name": "a", "namespace": "A"},
                "drivers": {
                    "drv_a": {"sources": ["a.cpp"], "init_phase": "alpha", "init_after": ["beta"]}
                },
            },
            "b": {
                "component": {"name": "b", "namespace": "B"},
                "drivers": {
                    "drv_b": {"sources": ["b.cpp"], "init_phase": "beta", "init_after": ["alpha"]}
                },
            },
        }
        order, err = pipeline.topological_sort(manifests)
        self.assertIsNone(order)
        self.assertIn("Dependency cycle detected", err)

    def test_generate_component_manifest_emits_task_and_constants(self):
        manifests = {
            "mining": {
                "component": {"name": "mining", "namespace": "PMMining"},
                "resources": {
                    "tasks": [{"name": "mine_results", "priority": 15, "stack_size": 4096}],
                    "constants": {
                        "prefill_count": 3,
                        "target_temp": 72.5,
                        "mode_name": 'auto "safe"',
                    },
                },
            }
        }
        header = pipeline.generate_component_manifest(manifests)
        self.assertIn('namespace Mining {', header)
        self.assertIn('kMineResultsName = "mine_results"', header)
        self.assertIn('kMineResultsPriority = 15', header)
        self.assertIn('kMineResultsStackSize = 4096', header)
        self.assertIn('kPrefillCount = 3', header)
        self.assertIn('kTargetTemp = 72.5f', header)
        self.assertIn('kModeName = "auto \\"safe\\""', header)

    def test_active_driver_sources_come_from_the_active_drivers_manifests(self):
        # The generator lists the active drivers' manifest sources, relative to the component; the
        # ASIC and VR CMakeLists read that list.
        manifests = pipeline.load_manifests(str(ROOT_DIR / "components"))
        board_cfg = {
            "asic": [{"platform": "bm1373"}],
            "voltage_regulator": grouped_vrs(
                hash_engine=[{"platform": "sic450"}], auxiliary=[{"platform": "tps53647"}]),
        }
        sources = pipeline.collect_active_driver_sources(board_cfg, manifests)
        # BM1373 reuses the BM1370 register math and the BM13xx base; each is listed once.
        self.assertEqual(sources["asic"],
                         ["bm1370/bm1370_algorithms.cpp", "bm1373/bm1373_driver.cpp",
                          "bm13xx/bm13xx_driver_base.cpp"])
        # Every PMBus regulator brings the shared base once; the TPS53647 also brings the TPS536
        # base it shares with the TPS53679.
        self.assertEqual(sources["voltage_regulator"],
                         ["pmbus/pmbus_vr_driver.cpp", "sic450/sic450_driver.cpp",
                          "tps536/tps53647_driver.cpp", "tps536/tps536_driver_base.cpp"])

        rendered = pipeline.generate_active_drivers_cmake(board_cfg, manifests)
        self.assertIn('set(PM_ASIC_DRIVER_SRCS\n    "bm1370/bm1370_algorithms.cpp"\n'
                      '    "bm1373/bm1373_driver.cpp"\n    "bm13xx/bm13xx_driver_base.cpp"\n)',
                      rendered)
        self.assertIn('    "tps536/tps53647_driver.cpp"\n    "tps536/tps536_driver_base.cpp"\n)',
                      rendered)
        self.assertNotIn("tps53679", rendered)

    def test_active_driver_sources_list_is_empty_without_an_active_driver(self):
        manifests = pipeline.load_manifests(str(ROOT_DIR / "components"))
        rendered = pipeline.generate_active_drivers_cmake({"asic": [{"platform": "a3197"}]}, manifests)
        self.assertIn('set(PM_ASIC_DRIVER_SRCS\n    "a3197/a3197_driver.cpp"\n)', rendered)
        self.assertIn('set(PM_VR_DRIVER_SRCS "")', rendered)

    def test_driver_components_take_their_sources_from_active_drivers_cmake(self):
        for component, variable in (("asic", "PM_ASIC_DRIVER_SRCS"),
                                    ("voltage_regulator", "PM_VR_DRIVER_SRCS")):
            with self.subTest(component=component):
                cmake = (ROOT_DIR / "components" / component / "CMakeLists.txt").read_text(
                    encoding="utf-8")
                self.assertIn("generated/active_drivers.cmake\" OPTIONAL)", cmake)
                self.assertIn("${" + variable + "}", cmake)
                self.assertNotIn("PM_DRIVER_", cmake)
                self.assertNotIn("active_drivers.h", cmake)

    def test_generate_nvs_defaults_csv_contains_pool_wifi_and_mining_defaults(self):
        board_cfg = {
            "pool": {
                "primary": {
                    "url": "stratum+tcp://pool.example.com:3333",
                    "username": "worker",
                    "password": "secret",
                    "suggest_difficulty": 2048,
                },
                "fallback": {
                    "url": "stratum+tcp://backup.example.com:3333",
                    "username": "worker2",
                    "password": "secret2",
                    "suggest_difficulty": 1024,
                },
            },
            "wifi": {"hostname": "pm-miner", "ssid": "ssid", "password": "pw"},
            "power_domain": [{
                "platform": "husb238a",
                "name": "usb_pd",
                "i2c_bus": "i2c0",
                "i2c_address": 0x42,
                "requested_voltage_mv": 12000,
                "requested_current_ma": 3000,
            }],
            "asic": [{"default_frequency": 1600, "default_voltage": 315}],
            "voltage_regulator": grouped_vrs(hash_engine=[{
                "platform": "tps53679",
                "voltage_range": [250, 350],
                "default_slew_rate_mv_per_us": 10.0,
            }]),
        }
        csv_text = pipeline.generate_nvs_defaults_csv(board_cfg)
        self.assertIn("pm_miner,namespace", csv_text)
        self.assertIn("pool_url,data,string,stratum+tcp://pool.example.com:3333", csv_text)
        self.assertIn("pool_fb_url,data,string,stratum+tcp://backup.example.com:3333", csv_text)
        self.assertIn("pool_sdiff,data,u32,2048", csv_text)
        self.assertIn("pool_fb_sdf,data,u32,1024", csv_text)
        self.assertIn("wifi_host,data,string,pm-miner", csv_text)
        self.assertIn("wifi_ssid,data,string,ssid", csv_text)
        self.assertIn("pd_req_mv,data,u32,12000", csv_text)
        self.assertIn("pd_req_ma,data,u32,3000", csv_text)
        self.assertIn("asic_frequency,data,u32,1600", csv_text)
        self.assertIn("asic_voltage,data,u32,315", csv_text)
        # A board that does not ask for a trim gets none: a seeded value would become a real rail
        # offset.
        self.assertIn("asic_trim_steps,data,i32,0", csv_text)
        self.assertIn("vr_slew_uvus,data,u32,10000", csv_text)
        self.assertIn("fan_min_spd,data,u8,20", csv_text)
        self.assertIn("fan_max_spd,data,u8,100", csv_text)

    def test_generate_nvs_defaults_apply_matches_csv(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "pool": {
                "primary": {
                    "url": "stratum+tcp://pool.example.com:3333",
                    "username": "user",
                    "password": "pass",
                    "suggest_difficulty": 2048,
                },
                "fallback": {
                    "url": "stratum+tcp://backup.example.com:3333",
                    "username": "fb_user",
                    "password": "fb_pass",
                    "suggest_difficulty": 1024,
                },
            },
            "wifi": {"hostname": "pm-miner", "ssid": "ssid", "password": "secret"},
            "power_domain": [{"requested_voltage_mv": 12000, "requested_current_ma": 3000}],
            "asic": [{"platform": "bm1370", "default_frequency_mhz": 1600, "default_voltage_mv": 315}],
            "voltage_regulator": grouped_vrs(hash_engine=[{
                "platform": "tps53679",
                "voltage_range": [250, 350],
                "default_slew_rate_mv_per_us": 10.0,
            }]),
        }
        csv_text = pipeline.generate_nvs_defaults_csv(board_cfg)
        apply_cpp = pipeline.generate_nvs_defaults_apply_cpp(board_cfg)
        apply_h = pipeline.generate_nvs_defaults_apply_h()

        self.assertIn("applyShippedNvsDefaults", apply_h)
        self.assertIn('setString("pool_url", "stratum+tcp://pool.example.com:3333")', apply_cpp)
        self.assertIn('setString("wifi_host", "pm-miner")', apply_cpp)
        self.assertIn('setString("wifi_ssid", "ssid")', apply_cpp)
        self.assertIn('setUint8("fan_min_spd", 20U)', apply_cpp)
        self.assertIn('setUint8("fan_max_spd", 100U)', apply_cpp)
        self.assertIn("return cfg_mgr.commit();", apply_cpp)

        for line in csv_text.splitlines()[2:]:
            key, _entry_type, encoding, value = line.split(",", 3)
            if encoding == "string":
                self.assertIn(f'setString("{key}", "{value}")', apply_cpp)
            elif encoding == "u32":
                self.assertIn(f'setUint32("{key}", {value}U)', apply_cpp)
            elif encoding == "u8":
                self.assertIn(f'setUint8("{key}", {value}U)', apply_cpp)
            elif encoding == "i32":
                self.assertIn(f'setInt32("{key}", {value})', apply_cpp)

    def test_validate_board_config_rejects_trim_steps_out_of_range(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "voltage_regulator": grouped_vrs(hash_engine=[
                {
                    "platform": "tps53679",
                    "name": "main_vr",
                    "i2c_bus": "i2c0",
                    "i2c_address": 0x69,
                    "enable_pin": 10,
                    "voltage_range": [250, 350],
                    "current_limit": 100000,
                    "trim_steps": 99,
                }
            ]),
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("trim_steps 99 outside allowed range [-63, 63]" in err for err in errors),
            msg=f"expected trim range error, got: {errors}",
        )

    def test_validate_board_config_rejects_invalid_phase_count(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "voltage_regulator": grouped_vrs(hash_engine=[
                {
                    "platform": "tps53679",
                    "name": "main_vr",
                    "i2c_bus": "i2c0",
                    "i2c_address": 0x69,
                    "enable_pin": 10,
                    "voltage_range": [250, 350],
                    "current_limit": 100000,
                    "phases": 9,
                }
            ]),
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("phases must be an integer in range [1, 8]" in err for err in errors),
            msg=f"expected phases range error, got: {errors}",
        )

    def test_validate_board_config_requires_tps536_input_voltage_range_from_board(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "voltage_regulator": grouped_vrs(hash_engine=[
                {
                    "platform": "tps53679",
                    "name": "main_vr",
                    "i2c_bus": "i2c0",
                    "i2c_address": 0x69,
                    "enable_pin": 10,
                    "voltage_range": [250, 350],
                    "current_limit": 100000,
                }
            ]),
        }
        manifests = {
            "tps536": {
                "drivers": {
                    "tps53679": {
                        "config_struct": "VRConfig",
                        "init_phase": "vr",
                        "limits_source": "board",
                        "board_fields": ["input_voltage_range"],
                    }
                }
            }
        }
        errors = pipeline.validate_board_config(board_cfg, manifests)
        self.assertTrue(
            any("missing required field 'input_voltage_range'" in err for err in errors),
            msg=f"expected missing input_voltage_range validation error, got: {errors}",
        )

    def test_validate_board_config_rejects_invalid_input_voltage_range(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "voltage_regulator": grouped_vrs(hash_engine=[
                {
                    "platform": "tps53679",
                    "name": "main_vr",
                    "i2c_bus": "i2c0",
                    "i2c_address": 0x69,
                    "enable_pin": 10,
                    "voltage_range": [250, 350],
                    "input_voltage_range": [0, 14400],
                    "current_limit": 100000,
                }
            ]),
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("input_voltage_range values must be greater than zero" in err for err in errors),
            msg=f"expected input voltage range validation error, got: {errors}",
        )

    def test_validate_board_config_rejects_invalid_tps536_vin_override_fields(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "voltage_regulator": grouped_vrs(hash_engine=[
                {
                    "platform": "tps53679",
                    "name": "main_vr",
                    "i2c_bus": "i2c0",
                    "i2c_address": 0x69,
                    "enable_pin": 10,
                    "voltage_range": [250, 350],
                    "input_voltage_range": [4500, 7000],
                    "vin_on_voltage": 0,
                    "vin_uv_fault_limit_voltage": -1,
                    "vin_ov_fault_limit_voltage": True,
                    "current_limit": 100000,
                }
            ]),
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("vin_on_voltage must be a positive integer" in err for err in errors),
            msg=f"expected vin_on_voltage validation error, got: {errors}",
        )
        self.assertTrue(
            any("vin_uv_fault_limit_voltage must be a positive integer" in err for err in errors),
            msg=f"expected vin_uv_fault_limit_voltage validation error, got: {errors}",
        )
        self.assertTrue(
            any("vin_ov_fault_limit_voltage must be a positive integer" in err for err in errors),
            msg=f"expected vin_ov_fault_limit_voltage validation error, got: {errors}",
        )

    def test_validate_board_config_rejects_invalid_default_switching_frequency(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "voltage_regulator": grouped_vrs(hash_engine=[
                {
                    "platform": "tps53679",
                    "name": "main_vr",
                    "i2c_bus": "i2c0",
                    "i2c_address": 0x69,
                    "voltage_range": [250, 350],
                    "current_limit": 100000,
                    "default_switching_frequency_khz": -1,
                }
            ]),
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("default_switching_frequency_khz must be a non-negative integer" in err
                for err in errors),
            msg=f"expected default_switching_frequency_khz validation error, got: {errors}",
        )

    def test_validate_board_config_allows_vr_without_enable_pin(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "voltage_regulator": grouped_vrs(hash_engine=[
                {
                    "platform": "tps546d24a",
                    "name": "main_vr",
                    "i2c_bus": "i2c0",
                    "i2c_address": 0x24,
                    "voltage_range": [800, 1400],
                    "current_limit": 20000,
                }
            ]),
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertFalse(
            any("enable_pin" in err for err in errors),
            msg=f"unexpected enable_pin validation error: {errors}",
        )

    def test_validate_board_config_rejects_power_good_pin_on_dumb_vr(self):
        # The real dumb manifest declares power_good: unsupported.
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "voltage_regulator": grouped_vrs(auxiliary=[
                {
                    "platform": "dumb",
                    "name": "aux_vr",
                    "enable_pin": 10,
                    "power_good_pin": 11,
                }
            ]),
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertIn(
            "voltage_regulator.auxiliary[0]: power_good_pin is not supported for dumb VR", errors
        )

    def test_validate_board_config_takes_gpio_pgood_required_fields_from_manifest(self):
        # gpio_pgood's board_fields (enable_pin, power_good_pin) are the rule; the generator does
        # not name the platform, and enable_pin is reported once.
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "voltage_regulator": grouped_vrs(auxiliary=[
                {
                    "platform": "gpio_pgood",
                    "name": "aux_vr",
                }
            ]),
        }
        errors = pipeline.validate_board_config(board_cfg)
        for field in ("enable_pin", "power_good_pin"):
            expected = f"voltage_regulator.auxiliary[0]: missing required field '{field}'"
            self.assertEqual(errors.count(expected), 1, msg=str(errors))

    def test_validate_board_config_requires_enable_pin_for_dumb_vr(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "voltage_regulator": grouped_vrs(auxiliary=[
                {
                    "platform": "dumb",
                    "name": "aux_vr",
                }
            ]),
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("voltage_regulator.auxiliary[0]: missing required field 'enable_pin'" in err for err in errors),
            msg=f"expected missing enable_pin validation error, got: {errors}",
        )

    def test_validate_board_config_rejects_invalid_dumb_vr_delay_and_nc_pin(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "voltage_regulator": grouped_vrs(auxiliary=[
                {
                    "platform": "dumb",
                    "name": "aux_vr",
                    "enable_pin": "GPIO_NUM_NC",
                    "stabilization_delay_ms": -5,
                }
            ]),
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("enable_pin cannot be GPIO_NUM_NC for dumb VR" in err for err in errors),
            msg=f"expected GPIO_NUM_NC validation error, got: {errors}",
        )
        self.assertTrue(
            any("stabilization_delay_ms must be a non-negative integer" in err for err in errors),
            msg=f"expected stabilization_delay_ms validation error, got: {errors}",
        )

    def test_validate_board_config_rejects_negative_dumb_vr_enable_pin(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "voltage_regulator": grouped_vrs(auxiliary=[
                {
                    "platform": "dumb",
                    "name": "aux_vr",
                    "enable_pin": -2,
                }
            ]),
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("enable_pin must be a valid non-negative GPIO" in err for err in errors),
            msg=f"expected non-negative GPIO validation error, got: {errors}",
        )

    def test_generate_board_source_defaults_vr_enable_pin_to_nc(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "voltage_regulator": grouped_vrs(hash_engine=[
                {
                    "platform": "tps546d24a",
                    "name": "main_vr",
                    "i2c_bus": "i2c0",
                    "i2c_address": 0x24,
                    "voltage_range": [800, 1400],
                    "current_limit": 20000,
                }
            ]),
        }
        source = pipeline.generate_board_source(board_cfg)
        self.assertIn(".enable_pin = GPIO_NUM_NC", source)

    def test_generate_board_source_defaults_asic_mode_pin_to_nc(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "asic": [
                {
                    "platform": "bm1370",
                    "name": "asic0",
                    "uart_bus": "uart1",
                    "reset_pin": 5,
                    "chip_count": 1,
                    "default_frequency": 500,
                    "default_voltage": 1100,
                }
            ],
        }
        source = pipeline.generate_board_source(board_cfg)
        self.assertIn(".mode_pin = GPIO_NUM_NC", source)

    def test_generate_board_source_emits_dumb_vr_without_i2c_fields(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "voltage_regulator": grouped_vrs(auxiliary=[
                {
                    "platform": "dumb",
                    "name": "aux_vr",
                    "enable_pin": 21,
                    "stabilization_delay_ms": 25,
                }
            ]),
        }
        source = pipeline.generate_board_source(board_cfg)
        self.assertIn('.platform = "dumb"', source)
        self.assertIn(".i2c_bus = nullptr", source)
        self.assertIn(".i2c_address = 0", source)
        self.assertIn(".stabilization_delay_ms = 25", source)
        self.assertIn(".default_switching_frequency_khz = 0", source)

    def test_generate_board_source_uses_fixed_ds4412_address_and_fields(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "asic": [
                {
                    "platform": "bm1370",
                    "name": "asic0",
                    "uart_bus": "uart1",
                    "reset_pin": 5,
                    "chip_count": 1,
                    "default_frequency": 500,
                    "default_voltage": 1000,
                }
            ],
            "voltage_regulator": grouped_vrs(hash_engine=[
                {
                    "platform": "ds4412",
                    "name": "trim_vr",
                    "i2c_bus": "i2c0",
                    "voltage_range": [800, 1200],
                    "current_limit": 0,
                    "fs0_resistor_ohms": 4700,
                    "fs1_resistor_ohms": 6800,
                    "output": "out1",
                    "feedback_upper_resistor_ohms": 1000,
                }
            ]),
        }
        manifests = {
            "ds4412": {
                "drivers": {
                    "ds4412": {
                        "config_struct": "VRConfig",
                        "init_phase": "vr",
                        "limits_source": "board",
                        "fixed_i2c_address": 0x48,
                    }
                }
            }
        }
        # The trim-network fields live in the driver-owned generated/driver_params.h table, not in
        # VRConfig.
        manifests["ds4412"]["drivers"]["ds4412"]["driver_params"] = [
            {"name": "fs0_resistor_ohms", "type": "u32", "default": 0},
            {"name": "fs1_resistor_ohms", "type": "u32", "default": 0},
            {"name": "feedback_upper_resistor_ohms", "type": "u32",
             "default": 0, "min": 1},
            {"name": "output", "field": "output_channel", "type": "enum",
             "default": "out0", "values": {"out0": 0, "out1": 1}},
        ]
        source = pipeline.generate_board_source(board_cfg, manifests)
        self.assertIn(".i2c_address = 0x48", source)
        self.assertNotIn("ds4412_fs0_resistor_ohms", source)
        header = pipeline.generate_driver_params_header(board_cfg, manifests)
        self.assertIn('.instance_name = "trim_vr"', header)
        self.assertIn(".fs0_resistor_ohms = 4700", header)
        self.assertIn(".fs1_resistor_ohms = 6800", header)
        self.assertIn(".feedback_upper_resistor_ohms = 1000", header)
        self.assertIn(".output_channel = 1", header)

    def test_generate_board_source_emits_power_good_pin_fields(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "voltage_regulator": grouped_vrs(auxiliary=[
                {
                    "platform": "gpio_pgood",
                    "name": "rail_vr",
                    "enable_pin": 10,
                    "power_good_pin": 11,
                    "power_good_active_high": False,
                    "i2c_bus": "unused",
                    "i2c_address": 0x20,
                    "voltage_range": [0, 0],
                    "current_limit": 0,
                }
            ]),
        }
        source = pipeline.generate_board_source(board_cfg)
        self.assertIn(".power_good_pin = 11", source)
        self.assertIn(".power_good_active_high = false", source)

    def test_validate_board_config_accepts_grouped_voltage_regulators(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "asic": [
                {
                    "platform": "bm1370",
                    "name": "asic0",
                    "uart_bus": "uart1",
                    "reset_pin": 5,
                    "chip_count": 1,
                    "default_frequency": 500,
                    "default_voltage": 1100,
                }
            ],
            "i2c": {"buses": [{"id": "i2c0", "sda": 1, "scl": 2, "frequency": 100000}]},
            "uart": {"buses": [{"id": "uart1", "tx": 3, "rx": 4, "baud_rate": 115200}]},
            "voltage_regulator": {
                "hash_engine": [
                    {
                        "platform": "tps546d24a",
                        "name": "core_vr",
                        "i2c_bus": "i2c0",
                        "i2c_address": 0x24,
                        "voltage_range": [800, 1400],
                        "current_limit": 20000,
                    }
                ],
                "auxiliary": [
                    {
                        "platform": "dumb",
                        "name": "aux_vr",
                        "enable_pin": 6,
                    }
                ],
            },
            "thermal": {
                "sensors": [],
                "fans": [],
                "thresholds": [
                    {
                        "zone": "asic",
                        "warning_temp": 70,
                        "critical_temp": 80,
                        "shutdown_temp": 90,
                    },
                    {
                        "zone": "voltage_regulator",
                        "warning_temp": 70,
                        "critical_temp": 80,
                        "shutdown_temp": 90,
                    },
                ],
            },
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertEqual(errors, [])

    def test_validate_board_config_rejects_legacy_voltage_regulator_list(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "voltage_regulator": [],
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("voltage_regulator must be a mapping" in err for err in errors),
            msg=f"expected legacy voltage_regulator list rejection, got: {errors}",
        )

    def test_generate_board_source_emits_vr_roles_for_grouped_voltage_regulators(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "voltage_regulator": {
                "hash_engine": [
                    {
                        "platform": "tps53679",
                        "name": "core_vr",
                        "i2c_bus": "i2c0",
                        "i2c_address": 0x69,
                        "voltage_range": [250, 350],
                        "current_limit": 120000,
                    }
                ],
                "auxiliary": [
                    {
                        "platform": "dumb",
                        "name": "aux_vr",
                        "enable_pin": 7,
                    }
                ],
            },
        }
        source = pipeline.generate_board_source(board_cfg)
        self.assertIn(".role = VRRole::HashEngine", source)
        self.assertIn(".role = VRRole::Auxiliary", source)

    def test_resolve_default_trim_steps_ignores_auxiliary_vrs(self):
        board_cfg = {
            "voltage_regulator": {
                "hash_engine": [
                    {"platform": "tps53679", "name": "core_vr", "trim_steps": -4},
                ],
                "auxiliary": [
                    {"platform": "tps53679", "name": "aux_adj", "trim_steps": 11},
                ],
            }
        }
        trim = pipeline.resolve_default_trim_steps(board_cfg, 3)
        self.assertEqual(trim, -4)

    def test_resolve_default_trim_steps_defaults_to_zero_when_unset(self):
        board_cfg = {
            "voltage_regulator": {
                "hash_engine": [
                    {"platform": "sic450", "name": "main_vr"},
                ],
            }
        }
        self.assertEqual(pipeline.resolve_default_trim_steps(board_cfg), 0)

    def test_resolve_default_trim_steps_skips_dumb_vr(self):
        board_cfg = {
            "voltage_regulator": grouped_vrs(
                hash_engine=[{"platform": "tps53679", "name": "core_vr", "trim_steps": -4}],
                auxiliary=[{"platform": "dumb", "name": "aux_vr", "enable_pin": 5}],
            )
        }
        trim = pipeline.resolve_default_trim_steps(board_cfg, 3)
        self.assertEqual(trim, -4)

    def test_resolve_default_vr_switching_frequency_skips_dumb_vr(self):
        board_cfg = {
            "voltage_regulator": grouped_vrs(
                hash_engine=[
                    {
                    "platform": "tps53679",
                    "name": "core_vr",
                    "default_switching_frequency_khz": 650,
                    },
                ],
                auxiliary=[{"platform": "dumb", "name": "aux_vr", "enable_pin": 5}],
            )
        }
        frequency_khz = pipeline.resolve_default_vr_switching_frequency_khz(board_cfg, 500)
        self.assertEqual(frequency_khz, 650)

    def test_generate_nvs_defaults_omits_trim_when_only_dumb_vr_present(self):
        board_cfg = {
            "pool": {},
            "wifi": {},
            "asic": [{"default_frequency": 500, "default_voltage": 900}],
            "voltage_regulator": grouped_vrs(auxiliary=[{"platform": "dumb", "name": "aux_vr", "enable_pin": 5}]),
        }
        csv_text = pipeline.generate_nvs_defaults_csv(board_cfg)
        self.assertNotIn("asic_trim_steps,data,i32", csv_text)
        self.assertNotIn("vr_freq_khz,data,u32", csv_text)

    def test_generate_nvs_defaults_includes_vr_frequency_when_configured(self):
        board_cfg = {
            "pool": {},
            "wifi": {},
            "asic": [{"default_frequency": 500, "default_voltage": 900}],
            "voltage_regulator": grouped_vrs(hash_engine=[
                {
                    "platform": "tps53679",
                    "name": "core_vr",
                    "i2c_bus": "i2c0",
                    "i2c_address": 0x69,
                    "voltage_range": [250, 350],
                    "current_limit": 100000,
                    "default_switching_frequency_khz": 700,
                }
            ]),
        }
        csv_text = pipeline.generate_nvs_defaults_csv(board_cfg)
        self.assertIn("vr_freq_khz,data,u32,700", csv_text)

    def test_validate_voltage_default_source_rejects_vr_default_voltage(self):
        board_cfg = {
            "asic": [{"default_voltage": 315}],
            "voltage_regulator": grouped_vrs(hash_engine=[{"default_voltage": 300}]),
        }
        errors = pipeline.validate_voltage_default_source(board_cfg)
        self.assertEqual(len(errors), 1)
        self.assertIn("voltage_regulator.hash_engine[0]: default_voltage is not supported", errors[0])

    def test_generate_board_source_emits_display_config_and_accessors(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "display": [
                {
                    "platform": "ssd1306",
                    "name": "disp0",
                    "i2c_bus": "i2c0",
                    "i2c_address": 0x3C,
                    "width": 128,
                    "height": 64,
                }
            ],
        }
        source = pipeline.generate_board_source(board_cfg)
        self.assertIn("static const DisplayConfig display_configs[]", source)
        self.assertIn('.platform = "ssd1306"', source)
        self.assertIn('.name = "disp0"', source)
        self.assertIn(".i2c_address = 0x3c", source)
        self.assertIn("size_t getDisplayCount()", source)
        self.assertIn("const DisplayConfig* getDisplayConfigs()", source)

    def test_generate_board_source_emits_pixel_led_config_and_accessors(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "pixel_led": [
                {
                    "platform": "ws2812b",
                    "name": "status_strip",
                    "data_pin": "GPIO38",
                    "led_count": 4,
                    "mapping": [
                        {
                            "leds": 0,
                            "source": "pool_connected",
                            "type": "bool",
                            "on": [0, 255, 0],
                            "off": [32, 0, 0],
                        },
                        {
                            "leds": [2, 3],
                            "source": "temperature",
                            "type": "threshold",
                            "thresholds": [
                                {"max": 70, "color": [0, 255, 0]},
                                {"max": 85, "color": [255, 128, 0]},
                            ],
                        },
                    ],
                }
            ],
        }
        source = pipeline.generate_board_source(board_cfg)
        self.assertIn("static const PixelLedStringConfig pixel_led_string_configs[]", source)
        self.assertIn('.platform = "ws2812b"', source)
        self.assertIn('.name = "status_strip"', source)
        self.assertIn(".data_pin = GPIO_NUM_38", source)
        self.assertIn("static const PixelLedMappingRuleConfig pixel_led_mapping_rules[]", source)
        self.assertIn("PixelLedMappingSource::PoolConnected", source)
        self.assertIn("PixelLedMappingType::Threshold", source)
        self.assertIn("size_t getPixelLedStringCount()", source)
        self.assertIn("const PixelLedStringConfig* getPixelLedStringConfigs()", source)
        self.assertIn("size_t getPixelLedMappingRuleCount()", source)

    def test_generate_board_source_emits_corners_4_layout(self):
        board_cfg = {
            "board": {"name": "bitcube", "mcu": "esp32s3", "variant": "n16r8"},
            "pixel_led": [
                {
                    "platform": "ws2812b",
                    "name": "status_strip",
                    "data_pin": "GPIO5",
                    "led_count": 4,
                    "layout": "corners_4",
                    "mapping": [
                        {
                            "leds": "all",
                            "source": "mining_running",
                            "type": "fixed",
                            "color": [0, 0, 0],
                        }
                    ],
                }
            ],
        }
        source = pipeline.generate_board_source(board_cfg)
        self.assertIn(".layout = PixelLedLayout::Corners4", source)

    def test_validate_board_config_rejects_corners_4_with_wrong_led_count(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "pixel_led": [
                {
                    "platform": "ws2812b",
                    "name": "status_strip",
                    "data_pin": "GPIO5",
                    "led_count": 8,
                    "layout": "corners_4",
                    "mapping": [
                        {
                            "leds": "all",
                            "source": "mining_running",
                            "type": "fixed",
                            "color": [0, 0, 0],
                        }
                    ],
                }
            ],
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("corners_4 requires led_count == 4" in err for err in errors),
            msg=str(errors),
        )

    def test_pixel_led_max_count_comes_from_the_driver_manifest(self):
        # ws2812b is not the first manifest, and its limit differs from the default
        # 64, so a lookup that stops at the first manifest would miss it.
        manifests = {
            "a3197": {"drivers": {"a3197": {}}},
            "ws2812b": {"drivers": {"ws2812b": {"max_led_count": 8}}},
        }
        self.assertEqual(pipeline.resolve_pixel_led_max_count(manifests, "ws2812b"), 8)
        self.assertEqual(
            pipeline.resolve_pixel_led_max_count(manifests, "unknown"),
            pipeline.DEFAULT_PIXEL_LED_MAX_COUNT,
        )

        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "pixel_led": [
                {
                    "platform": "ws2812b",
                    "name": "status_strip",
                    "data_pin": "GPIO5",
                    "led_count": 9,
                }
            ],
        }
        errors = pipeline.validate_board_config(board_cfg, manifests)
        self.assertTrue(
            any("led_count 9 outside allowed range 1..8" in err for err in errors),
            msg=str(errors),
        )

    def test_pixel_led_buffer_sizes_come_from_the_manifest_and_string_count(self):
        # The C++ string and LED limits are generated, not a second constant.
        manifests = {
            "a3197": {"drivers": {"a3197": {}}},
            "ws2812b": {"drivers": {"ws2812b": {"max_led_count": 12}}},
        }
        two_strings = {
            "pixel_led": [
                {"platform": "ws2812b", "name": "a", "data_pin": "GPIO5"},
                {"platform": "ws2812b", "name": "b", "data_pin": "GPIO6"},
            ],
        }
        pipeline.set_active_driver_specs(manifests)
        try:
            header = pipeline.generate_board_capacity_constants(two_strings)
            empty = pipeline.generate_board_capacity_constants({})
        finally:
            pipeline._ACTIVE_DRIVER_SPECS = None
        self.assertIn("kPixelLedStringConfigCount = 2U;", header)
        self.assertIn("kPixelLedStringCapacity = 2U;", header)
        self.assertIn("kPixelLedMaxLedsPerString = 12U;", header)
        self.assertIn("kPixelLedStringCapacity = 1U;", empty)
        self.assertIn(
            f"kPixelLedMaxLedsPerString = {pipeline.DEFAULT_PIXEL_LED_MAX_COUNT}U;", empty)

        interface = (ROOT_DIR / "components" / "ui_devices"
                     / "pixel_led" / "pixel_led_interface.h").read_text(encoding="utf-8")
        self.assertIn("kMaxPixelLedStrings = BoardConfig::kPixelLedStringCapacity;", interface)
        self.assertIn("kMaxLedsPerString = BoardConfig::kPixelLedMaxLedsPerString;", interface)

    def test_validate_board_config_rejects_invalid_pixel_led_mapping(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "pixel_led": [
                {
                    "platform": "ws2812b",
                    "name": "status_strip",
                    "data_pin": "GPIO38",
                    "led_count": 2,
                    "mapping": [
                        {
                            "leds": 5,
                            "source": "pool_connected",
                            "type": "bool",
                            "on": [0, 255, 0],
                            "off": [32, 0, 0],
                        }
                    ],
                }
            ],
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("pixel_led[0].mapping[0].leds" in err for err in errors),
            msg=str(errors),
        )

    def test_validate_board_config_rejects_unsorted_pixel_led_thresholds(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "pixel_led": [
                {
                    "platform": "ws2812b",
                    "name": "status_strip",
                    "data_pin": "GPIO38",
                    "led_count": 1,
                    "mapping": [
                        {
                            "leds": "all",
                            "source": "temperature",
                            "type": "threshold",
                            "thresholds": [
                                {"max": 85, "color": [255, 0, 0]},
                                {"max": 70, "color": [0, 255, 0]},
                            ],
                        }
                    ],
                }
            ],
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("must be greater than previous threshold" in err for err in errors),
            msg=str(errors),
        )

    def test_generate_board_header_uses_u16_display_dimensions(self):
        header = pipeline.generate_board_header({})
        self.assertIn("uint16_t width;", header)
        self.assertIn("uint16_t height;", header)
        self.assertIn("const char* interface;", header)
        self.assertIn("gpio_num_t miso_pin;", header)
        self.assertIn("gpio_num_t wr_pin;", header)
        self.assertIn("gpio_num_t data7_pin;", header)
        self.assertIn("struct WebUiConfig", header)
        self.assertIn("struct LayoutConfig", header)
        self.assertIn("enum class PhysicalUiSplashMode : uint8_t", header)
        self.assertIn("Static = 1", header)
        self.assertIn("Animation = 2", header)
        self.assertIn("struct PhysicalUiSplashConfig", header)
        self.assertIn("PhysicalUiSplashMode mode;", header)
        self.assertIn("const char* asset;", header)
        self.assertIn("uint32_t duration_ms;", header)
        self.assertIn("bool loop;", header)
        self.assertIn("PhysicalUiSplashConfig splash;", header)
        self.assertIn("enum class PhysicalUiInputAction : uint8_t", header)
        self.assertIn("NextScreen = 2", header)
        self.assertIn("PreviousScreen = 3", header)
        self.assertIn("WifiSetup = 4", header)
        self.assertIn("struct PhysicalUiInputConfig", header)
        self.assertIn("struct PixelLedStringConfig", header)
        self.assertIn("enum class PixelLedLayout", header)
        self.assertIn("Corners4 = 1", header)
        self.assertIn("struct PixelLedMappingRuleConfig", header)
        self.assertIn("enum class PixelLedMappingSource", header)
        self.assertIn("enum class PixelLedMappingType", header)
        self.assertIn("size_t getPixelLedStringCount()", header)
        self.assertIn("uint8_t i2c_address;", header)
        self.assertIn("gpio_num_t reset_pin;", header)
        self.assertIn("gpio_num_t interrupt_pin;", header)
        self.assertIn("bool reset_active_low;", header)
        self.assertIn("bool interrupt_active_low;", header)
        self.assertIn("bool swap_xy;", header)
        self.assertIn("bool mirror_x;", header)
        self.assertIn("bool mirror_y;", header)
        self.assertIn("bool gesture_mode;", header)
        self.assertIn("bool glove_mode;", header)
        self.assertIn("bool cover_mode;", header)
        self.assertIn("bool charger_mode;", header)
        self.assertIn("uint32_t long_press_ms;", header)
        self.assertIn("uint32_t extra_long_press_ms;", header)
        self.assertIn("uint16_t x_max;", header)
        self.assertIn("uint16_t y_max;", header)
        self.assertIn("PhysicalUiInputAction short_press_action;", header)
        self.assertIn("PhysicalUiInputAction long_press_action;", header)
        self.assertIn("PhysicalUiInputAction extra_long_press_action;", header)
        self.assertIn("const WebUiConfig* getWebUiConfig();", header)
        self.assertIn("const LayoutConfig* getLayoutConfig();", header)
        self.assertIn("size_t getPhysicalUiInputCount();", header)
        self.assertIn("const PhysicalUiInputConfig* getPhysicalUiInputConfigs();", header)
        self.assertIn("enum class VRRole : uint8_t", header)
        self.assertIn("uint32_t default_switching_frequency_khz;", header)
        self.assertIn("uint32_t default_slew_rate_uv_per_us;", header)
        self.assertIn("uint8_t phases;", header)
        self.assertNotIn("uint8_t width;", header)
        self.assertNotIn("uint8_t height;", header)

    def test_generate_board_capacity_counts_fan_tach_gpio(self):
        board_cfg = {
            "i2c": {"buses": [{"id": "i2c0"}]},
            "uart": {"buses": [{"id": "uart0"}]},
            "thermal": {
                "fans": [
                    {
                        "name": "fan0",
                        "platform": "pwm",
                        "pwm_pin": "GPIO38",
                        "tach_pin": "GPIO39",
                    }
                ]
            },
            "pixel_led": [{"name": "status", "platform": "ws2812b", "data_pin": "GPIO5"}],
        }

        header = pipeline.generate_board_capacity_constants(board_cfg)

        self.assertIn("static constexpr size_t kHalMaxGpioAllocations = 7U;", header)

    def test_validate_board_config_rejects_invalid_ui_selector_sections(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "web_ui": [],
            "physical_ui": {"platform": ""},
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(any("web_ui must be a mapping" in err for err in errors))
        self.assertTrue(any("physical_ui.platform must be a non-empty string" in err for err in errors))

    def test_validate_board_config_rejects_non_boolean_web_ui_embed_dashboard(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "web_ui": {"platform": "http_server", "embed_dashboard": "no"},
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(any("web_ui.embed_dashboard must be a boolean" in err for err in errors))

    def test_board_identity_carries_the_dashboard_choice(self):
        board = {"board": {"name": "b", "ota_id": "b", "mcu": "esp32", "variant": "wroom"}}
        rendered = pipeline.generate_board_identity_cmake(board)
        self.assertIn("set(PM_WEB_UI_EMBED ON)", rendered)
        self.assertIn('set(PM_WEB_UI_SOURCE "")', rendered)
        board["web_ui"] = {"platform": "http_server", "embed_dashboard": False, "logo": " other "}
        rendered = pipeline.generate_board_identity_cmake(board)
        self.assertIn("set(PM_WEB_UI_EMBED OFF)", rendered)
        self.assertIn('set(PM_WEB_UI_LOGO_ID "other")', rendered)

    def test_validate_board_config_rejects_non_mapping_bluetooth(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "bluetooth": True,
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(any("bluetooth must be a mapping" in err for err in errors))

    def test_validate_board_config_rejects_non_boolean_bluetooth_enabled(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "bluetooth": {"enabled": "yes"},
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(any("bluetooth.enabled must be a boolean" in err for err in errors))

    def test_validate_board_config_rejects_unknown_bluetooth_keys(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "bluetooth": {"enabled": True, "name_prefix": "X-"},
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(any("bluetooth has unknown keys: name_prefix" in err for err in errors))

    def test_is_bluetooth_enabled_defaults_to_disabled(self):
        self.assertFalse(pipeline.is_bluetooth_enabled({}))
        self.assertFalse(pipeline.is_bluetooth_enabled({"bluetooth": {}}))
        self.assertFalse(pipeline.is_bluetooth_enabled({"bluetooth": {"enabled": False}}))
        self.assertTrue(pipeline.is_bluetooth_enabled({"bluetooth": {"enabled": True}}))

    def test_generate_board_sdkconfig_defaults_emits_nimble_when_enabled(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "bluetooth": {"enabled": True},
        }
        sdkconfig_defaults = pipeline.generate_board_sdkconfig_defaults(board_cfg)
        self.assertIn("CONFIG_BT_ENABLED=y", sdkconfig_defaults)
        self.assertIn("CONFIG_BT_NIMBLE_ENABLED=y", sdkconfig_defaults)
        self.assertIn("# CONFIG_BT_BLUEDROID_ENABLED is not set", sdkconfig_defaults)
        self.assertIn("CONFIG_BT_NIMBLE_ROLE_PERIPHERAL=y", sdkconfig_defaults)
        self.assertIn("CONFIG_BT_NIMBLE_MAX_CONNECTIONS=1", sdkconfig_defaults)
        self.assertIn("CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU=256", sdkconfig_defaults)
        # Host allocations belong in PSRAM: internal DRAM during SoftAP
        # provisioning is the tightest budget in the product.
        self.assertIn("CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL=y", sdkconfig_defaults)
        # The 4096 default left 16 % free on the Bitcube; keep >= 20 % headroom.
        self.assertIn("CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE=5120", sdkconfig_defaults)

    def test_generate_board_sdkconfig_defaults_omits_nimble_when_disabled(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "bluetooth": {"enabled": False},
        }
        sdkconfig_defaults = pipeline.generate_board_sdkconfig_defaults(board_cfg)
        self.assertNotIn("CONFIG_BT_", sdkconfig_defaults)

    def test_generate_board_source_emits_bluetooth_config(self):
        enabled_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "bluetooth": {"enabled": True},
        }
        source = pipeline.generate_board_source(enabled_cfg)
        self.assertIn("static const BluetoothConfig bluetooth_config", source)
        self.assertIn("const BluetoothConfig* getBluetoothConfig()", source)

        disabled_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
        }
        disabled_source = pipeline.generate_board_source(disabled_cfg)
        self.assertIn("static const BluetoothConfig bluetooth_config", disabled_source)
        self.assertIn(".enabled = false", disabled_source)

    def test_validate_board_config_rejects_non_boolean_wifi_mdns(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "wifi": {"hostname": "b", "mdns": "yes"},
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(any("wifi.mdns must be a boolean" in err for err in errors))

    def test_is_mdns_enabled_defaults_to_enabled(self):
        self.assertTrue(pipeline.is_mdns_enabled({}))
        self.assertTrue(pipeline.is_mdns_enabled({"wifi": {}}))
        self.assertTrue(pipeline.is_mdns_enabled({"wifi": {"mdns": True}}))
        self.assertFalse(pipeline.is_mdns_enabled({"wifi": {"mdns": False}}))

    def test_generate_board_source_emits_wifi_mdns_flag(self):
        default_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "wifi": {"hostname": "demo"},
        }
        source = pipeline.generate_board_source(default_cfg)
        self.assertIn(".mdns = true", source)

        disabled_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "wifi": {"hostname": "demo", "mdns": False},
        }
        self.assertIn(".mdns = false", pipeline.generate_board_source(disabled_cfg))

    def test_generate_board_source_emits_ap_ssid_prefix(self):
        default_cfg = {"board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"}}
        self.assertIn('.ap_ssid_prefix = "PMMiner"', pipeline.generate_board_source(default_cfg))

        bitcube_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "wifi": {"hostname": "bitcube", "ap_ssid_prefix": "Bitcube"},
        }
        self.assertIn('.ap_ssid_prefix = "Bitcube"', pipeline.generate_board_source(bitcube_cfg))

    def test_validate_board_config_rejects_bad_ap_ssid_prefix(self):
        for prefix in ("", "Bit Cube", "Bitcube-", "ABCDEFGHIJKLM", 7):
            board_cfg = {
                "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
                "wifi": {"hostname": "b", "ap_ssid_prefix": prefix},
            }
            errors = pipeline.validate_board_config(board_cfg)
            self.assertTrue(any("wifi.ap_ssid_prefix" in err for err in errors), prefix)

        ok_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "wifi": {"hostname": "b", "ap_ssid_prefix": "ABCDEFGHIJKL"},
        }
        errors = pipeline.validate_board_config(ok_cfg)
        self.assertFalse(any("wifi.ap_ssid_prefix" in err for err in errors))

    def test_generate_board_source_emits_product_name(self):
        default_cfg = {"board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"}}
        self.assertIn('.product_name = ""', pipeline.generate_board_source(default_cfg))

        named_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8",
                      "product_name": "Bitcube"},
        }
        self.assertIn('.product_name = "Bitcube"', pipeline.generate_board_source(named_cfg))

    def test_generate_board_source_emits_public_name(self):
        default_cfg = {"board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"}}
        self.assertIn('.public_name = ""', pipeline.generate_board_source(default_cfg))

        named_cfg = {
            "board": {"name": "demo_x", "mcu": "esp32s3", "variant": "n16r8",
                      "public_name": "demo"},
        }
        self.assertIn('.public_name = "demo"', pipeline.generate_board_source(named_cfg))

    def test_validate_board_config_checks_public_name(self):
        for value in ("", "Demo Board", "demo-board", "a" * 32, 3):
            board_cfg = {
                "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8",
                          "public_name": value},
            }
            errors = pipeline.validate_board_config(board_cfg)
            self.assertTrue(any("board.public_name" in err for err in errors), value)
        ok_cfg = {"board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8", "public_name": "demo_board"}}
        self.assertFalse(any("board.public_name" in err for err in pipeline.validate_board_config(ok_cfg)))

    def test_validate_board_config_rejects_blank_product_name(self):
        for value in ("", "   ", 3):
            board_cfg = {
                "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8",
                          "product_name": value},
            }
            errors = pipeline.validate_board_config(board_cfg)
            self.assertTrue(any("board.product_name" in err for err in errors), value)

    def test_validate_board_config_accepts_only_a_boolean_release_flag(self):
        for value, ok in ((True, True), (False, True), ("yes", False), (1, False)):
            board_cfg = {"board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8", "release": value}}
            errors = pipeline.validate_board_config(board_cfg)
            self.assertEqual(not any("board.release" in err for err in errors), ok, value)

    def test_board_capacity_accounts_for_bluetooth_component(self):
        base_cfg = {"board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"}}
        bt_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "bluetooth": {"enabled": True},
        }
        base = pipeline.generate_board_capacity_constants(base_cfg)
        with_bt = pipeline.generate_board_capacity_constants(bt_cfg)
        self.assertNotEqual(base, with_bt)

    def test_generate_board_source_emits_ui_selector_configs(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "web_ui": {"platform": "http_server"},
            "physical_ui": {"platform": "gateway_display_ui"},
        }
        source = pipeline.generate_board_source(board_cfg)
        self.assertIn("static const WebUiConfig web_ui_config", source)
        self.assertIn('.platform = "http_server"', source)
        self.assertIn("static const LayoutConfig layout_config", source)
        self.assertIn('.platform = "gateway_display_ui"', source)
        self.assertIn(".enabled = false", source)
        self.assertIn(".mode = PhysicalUiSplashMode::None", source)
        self.assertIn('.asset = ""', source)
        self.assertIn(".duration_ms = 0", source)
        self.assertIn(".loop = false", source)
        self.assertIn("const WebUiConfig* getWebUiConfig()", source)
        self.assertIn("const LayoutConfig* getLayoutConfig()", source)
        self.assertIn("size_t getPhysicalUiInputCount()", source)
        self.assertIn("const PhysicalUiInputConfig* getPhysicalUiInputConfigs()", source)

    def test_generate_board_source_defaults_ui_selector_configs(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
        }
        source = pipeline.generate_board_source(board_cfg)
        self.assertIn('.platform = "http_server"', source)
        self.assertIn('.platform = "gateway_display_ui"', source)
        self.assertIn(".mode = PhysicalUiSplashMode::None", source)
        self.assertIn("size_t getPhysicalUiInputCount()", source)
        self.assertIn("return 0;", source)

    def test_generate_board_source_emits_physical_ui_splash_config(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "physical_ui": {
                "platform": "monochrome_gateway_ui",
                "splash": {
                    "enabled": True,
                    "mode": "animation",
                    "asset": "boot_logo",
                    "duration_ms": 5000,
                    "loop": True,
                },
            },
        }
        source = pipeline.generate_board_source(board_cfg)
        self.assertIn('.platform = "monochrome_gateway_ui"', source)
        self.assertIn(".enabled = true", source)
        self.assertIn(".mode = PhysicalUiSplashMode::Animation", source)
        self.assertIn('.asset = "boot_logo"', source)
        self.assertIn(".duration_ms = 5000", source)
        self.assertIn(".loop = true", source)

    def test_validate_board_config_rejects_invalid_bitcube_display_defaults(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "physical_ui": {
                "platform": "bitcube_320_ui",
                "theme_default": "blue",
                "clock_style_default": "flip",
            },
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(any("physical_ui.theme_default must be one of [dark, light]" in err for err in errors))
        self.assertTrue(
            any("physical_ui.clock_style_default must be one of [digital, analog]" in err for err in errors)
        )
        # A string is not a bool, even "on": YAML would only give a string if quoted.
        board_cfg["physical_ui"]["idle_dim_default"] = "on"
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(any("physical_ui.idle_dim_default must be true or false" in err for err in errors))

    def test_validate_board_config_rejects_invalid_display_gamma_default(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "physical_ui": {
                "platform": "color_gateway_ui",
                "gamma_default": 3.5,
            },
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("physical_ui.gamma_default must be a number in range" in err for err in errors)
        )

    def test_validate_board_config_rejects_invalid_display_color_temperature_default(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "physical_ui": {
                "platform": "color_gateway_ui",
                "color_temperature_default": 6550,
            },
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(
            any("physical_ui.color_temperature_default must be an integer Kelvin" in err for err in errors)
        )

    def test_validate_board_config_rejects_invalid_display_backlight_default(self):
        # 0 and 5 are below the 10 % floor: a dark screen looks like a dead device.
        for value in (101, 0, 5, 9):
            with self.subTest(backlight_default=value):
                board_cfg = {
                    "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
                    "display": [
                        {
                            "platform": "st7365p",
                            "name": "main_display",
                            "backlight_pin": "GPIO8",
                            "backlight_default": value,
                        }
                    ],
                }
                errors = pipeline.validate_board_config(board_cfg)
                self.assertTrue(
                    any("display[0].backlight_default must be an integer percent in range [10, 100]"
                        in err for err in errors)
                )

    def test_validate_board_config_accepts_display_backlight_default_at_floor(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "display": [
                {
                    "platform": "st7365p",
                    "name": "main_display",
                    "backlight_pin": "GPIO8",
                    "backlight_default": 10,
                }
            ],
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertFalse(any("backlight_default" in err for err in errors))

    def test_generate_board_source_emits_bitcube_display_defaults(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "physical_ui": {
                "platform": "bitcube_320_ui",
                "theme_default": "light",
                "clock_style_default": "analog",
            },
        }
        source = pipeline.generate_board_source(board_cfg)
        self.assertIn('.platform = "bitcube_320_ui"', source)
        self.assertIn('.theme_default = "light"', source)
        self.assertIn('.clock_style_default = "analog"', source)
        self.assertIn('.idle_dim_default = false', source)
        self.assertIn('.gamma_default_tenths = 22', source)
        board_cfg["physical_ui"]["idle_dim_default"] = True
        self.assertIn('.idle_dim_default = true', pipeline.generate_board_source(board_cfg))

    def test_generate_board_source_emits_physical_ui_gamma_default(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "physical_ui": {
                "platform": "color_gateway_ui",
                "gamma_default": 2.4,
            },
        }
        source = pipeline.generate_board_source(board_cfg)
        self.assertIn('.gamma_default_tenths = 24', source)

    def test_generate_board_source_emits_physical_ui_color_temperature_default(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "physical_ui": {
                "platform": "color_gateway_ui",
                "color_temperature_default": 7200,
            },
        }
        source = pipeline.generate_board_source(board_cfg)
        self.assertIn('.color_temperature_default_k = 7200', source)

    def test_generate_board_source_emits_physical_ui_gpio_button_inputs(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "physical_ui": {
                "platform": "gateway_display_ui",
                "inputs": [
                    {
                        "platform": "gpio_button",
                        "name": "btn_boot",
                        "pin": "GPIO0",
                        "active_low": True,
                        "pull_up": True,
                        "pull_down": False,
                        "debounce_ms": 30,
                        "poll_interval_ms": 20,
                        "long_press_ms": 3000,
                        "extra_long_press_ms": 10000,
                        "short_press_action": "NextScreen",
                        "long_press_action": "wifi_setup",
                        "extra_long_press_action": "FactoryReset",
                    }
                ],
            },
        }
        source = pipeline.generate_board_source(board_cfg)
        self.assertIn("static const PhysicalUiInputConfig physical_ui_input_configs[]", source)
        self.assertIn('.platform = "gpio_button"', source)
        self.assertIn('.name = "btn_boot"', source)
        self.assertIn(".pin = GPIO_NUM_0", source)
        self.assertIn(".active_low = true", source)
        self.assertIn(".pull_up = true", source)
        self.assertIn(".pull_down = false", source)
        self.assertIn(".debounce_ms = 30", source)
        self.assertIn(".poll_interval_ms = 20", source)
        self.assertIn(".long_press_ms = 3000", source)
        self.assertIn(".extra_long_press_ms = 10000", source)
        self.assertIn('.i2c_bus = ""', source)
        self.assertIn(".i2c_address = 0", source)
        self.assertIn(".reset_pin = GPIO_NUM_NC", source)
        self.assertIn(".interrupt_pin = GPIO_NUM_NC", source)
        self.assertIn(".x_max = 0", source)
        self.assertIn(".y_max = 0", source)
        self.assertIn(".short_press_action = PhysicalUiInputAction::NextScreen", source)
        self.assertIn(".long_press_action = PhysicalUiInputAction::WifiSetup", source)
        self.assertIn(".extra_long_press_action = PhysicalUiInputAction::FactoryReset", source)
        self.assertIn("return physical_ui_input_configs;", source)

    def test_generate_board_source_closes_the_uart_table_once(self):
        # A second UART bus must land inside the array, before "};", or board_config.cpp does not
        # compile.
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "uart": {
                "buses": [
                    {"id": "uart1", "tx": "GPIO17", "rx": "GPIO18", "baud_rate": 115200,
                     "port": 1},
                    {"id": "uart2", "tx": "GPIO15", "rx": "GPIO16", "baud_rate": 115200,
                     "port": 2},
                ],
            },
        }
        source = pipeline.generate_board_source(board_cfg)
        start = source.index("static const UartBusConfig uart_buses[] = {\n")
        table = source[start:source.index("};\n", start)]
        self.assertIn('.id = "uart1"', table)
        self.assertIn('.id = "uart2"', table)
        self.assertIn(".port = UART_NUM_2", table)
        self.assertEqual(source.count("static const UartBusConfig uart_buses[]"), 1)

    def test_physical_ui_input_rules_come_from_the_driver_manifest(self):
        # The generator named ft6336u_touch / gpio_button and the 0x38 address itself; a touch
        # driver's manifest now carries kind, address and required fields.
        manifests = {
            "fake_touch": {
                "component": {"name": "fake_touch", "namespace": "PMDisplayUI"},
                "drivers": {
                    "fake_touch": {
                        "sources": ["fake_touch.cpp"],
                        "config_struct": "PhysicalUiInputConfig",
                        "input_kind": "touch",
                        "fixed_i2c_address": 0x5D,
                        "board_fields": ["display_name", "i2c_bus", "x_max", "y_max"],
                    }
                },
            }
        }
        self.assertEqual(
            pipeline.validate_manifest(manifests["fake_touch"], "fake/manifest.yaml"), [])
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "display": [{"name": "main_display", "width": 320, "height": 320}],
            "physical_ui": {
                "platform": "gateway_display_ui",
                "inputs": [
                    {
                        "platform": "fake_touch",
                        "name": "touch0",
                        "display_name": "main_display",
                        "i2c_bus": "i2c0",
                        "x_max": 320,
                        "y_max": 320,
                    },
                    {"platform": "fake_touch", "name": "touch1", "i2c_address": 0x38},
                ],
            },
        }
        pipeline.set_active_driver_specs(manifests)
        try:
            errors = pipeline.validate_board_config(board_cfg)
            source = pipeline.generate_board_source(
                {key: value for key, value in board_cfg.items() if key != "display"})
        finally:
            pipeline._ACTIVE_DRIVER_SPECS = None
        self.assertFalse(any("inputs[0]" in err for err in errors), msg=str(errors))
        self.assertIn("physical_ui.inputs[1].i2c_address must be 0x5d for fake_touch", errors)
        self.assertIn("physical_ui.inputs[1]: missing required field 'i2c_bus'", errors)
        self.assertIn(".i2c_address = 93", source)

    def test_validate_manifest_requires_a_physical_ui_input_kind(self):
        manifest = {
            "component": {"name": "x", "namespace": "PMDisplayUI"},
            "drivers": {
                "x_touch": {
                    "sources": ["x.cpp"],
                    "config_struct": "PhysicalUiInputConfig",
                    "input_kind": "knob",
                    "fixed_i2c_address": 0x02,
                }
            },
        }
        errors = pipeline.validate_manifest(manifest, "x/manifest.yaml")
        self.assertTrue(any(".input_kind must be one of" in err for err in errors), msg=str(errors))
        self.assertTrue(any(".fixed_i2c_address must be" in err for err in errors), msg=str(errors))
        self.assertFalse(any(".init_phase is required" in err for err in errors), msg=str(errors))

    def test_generate_board_source_emits_touch_sensitivity_defaults(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "physical_ui": {
                "platform": "gateway_display_ui",
                "inputs": [
                    {
                        "platform": "ft6336u_touch",
                        "name": "touch0",
                        "display_name": "main_display",
                        "i2c_bus": "i2c0",
                        "charger_mode": True,
                        "x_max": 320,
                        "y_max": 320,
                    }
                ],
            },
        }
        source = pipeline.generate_board_source(board_cfg)
        self.assertIn(".charger_mode = true", source)
        self.assertIn(".glove_mode = false", source)
        self.assertIn(".cover_mode = false", source)

    def test_validate_board_config_rejects_invalid_physical_ui_inputs(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "physical_ui": {
                "platform": "gateway_display_ui",
                "inputs": [
                    {
                        "platform": "gpio_button",
                        "name": "",
                        "pin": None,
                        "short_press_action": "invalid_action",
                        "long_press_action": "None",
                        "extra_long_press_action": "FactoryReset",
                        "long_press_ms": 10000,
                        "extra_long_press_ms": 1000,
                    }
                ],
            },
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(any("physical_ui.inputs[0].name must be a non-empty string" in err for err in errors))
        self.assertTrue(any("physical_ui.inputs[0].pin must be a GPIO string or integer" in err for err in errors))
        self.assertTrue(
            any("physical_ui.inputs[0].short_press_action must be one of [None, FactoryReset, NextScreen, PreviousScreen, WifiSetup]" in err
                for err in errors)
        )
        self.assertTrue(
            any("physical_ui.inputs[0].extra_long_press_ms must be greater than long_press_ms" in err
                for err in errors)
        )

    def test_validate_board_config_rejects_invalid_physical_ui_splash(self):
        board_cfg = {
            "board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"},
            "physical_ui": {
                "platform": "gateway_display_ui",
                "splash": {
                    "enabled": "yes",
                    "mode": "fancy",
                    "asset": "",
                    "duration_ms": -1,
                    "loop": "no",
                },
            },
        }
        errors = pipeline.validate_board_config(board_cfg)
        self.assertTrue(any("physical_ui.splash.enabled must be a boolean" in err for err in errors))
        self.assertTrue(
            any("physical_ui.splash.mode must be one of [none, static, animation]" in err for err in errors)
        )
        self.assertTrue(any("physical_ui.splash.asset must be a non-empty string" in err for err in errors))
        self.assertTrue(any("physical_ui.splash.duration_ms must be non-negative" in err for err in errors))
        self.assertTrue(any("physical_ui.splash.loop must be a boolean" in err for err in errors))

    def test_generate_board_source_emits_st7789_spi_display_fields(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "display": [
                {
                    "platform": "st7789",
                    "name": "main_tft",
                    "spi_host": "SPI3_HOST",
                    "mosi_pin": "GPIO11",
                    "sclk_pin": "GPIO12",
                    "dc_pin": "GPIO13",
                    "cs_pin": "GPIO14",
                    "reset_pin": "GPIO15",
                    "backlight_pin": "GPIO16",
                    "spi_clock_hz": 26000000,
                    "x_offset": 0,
                    "y_offset": 80,
                    "rotation": 270,
                    "invert_color": True,
                    "width": 240,
                    "height": 240,
                }
            ],
        }
        source = pipeline.generate_board_source(board_cfg)
        self.assertIn('.platform = "st7789"', source)
        self.assertIn('.interface = "spi"', source)
        self.assertIn(".i2c_bus = nullptr", source)
        self.assertIn(".i2c_address = 0", source)
        self.assertIn(".spi_host = SPI3_HOST", source)
        self.assertIn(".mosi_pin = GPIO_NUM_11", source)
        self.assertIn(".miso_pin = GPIO_NUM_NC", source)
        self.assertIn(".sclk_pin = GPIO_NUM_12", source)
        self.assertIn(".dc_pin = GPIO_NUM_13", source)
        self.assertIn(".cs_pin = GPIO_NUM_14", source)
        self.assertIn(".reset_pin = GPIO_NUM_15", source)
        self.assertIn(".backlight_pin = GPIO_NUM_16", source)
        self.assertIn(".spi_clock_hz = 26000000", source)
        self.assertIn(".x_offset = 0", source)
        self.assertIn(".y_offset = 80", source)
        self.assertIn(".rotation_deg = 270", source)
        self.assertIn(".invert_color = true", source)

    def test_generate_board_source_emits_st7789_i80_display_fields(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "display": [
                {
                    "platform": "st7789",
                    "name": "main_tft_i80",
                    "interface": "i80",
                    "dc_pin": "GPIO7",
                    "cs_pin": "GPIO6",
                    "wr_pin": "GPIO8",
                    "rd_pin": "GPIO9",
                    "power_pin": "GPIO15",
                    "data_pins": ["GPIO39", "GPIO40", "GPIO41", "GPIO42", "GPIO45", "GPIO46", "GPIO47", "GPIO48"],
                    "i80_pclk_hz": 6528000,
                    "reset_pin": "GPIO5",
                    "backlight_pin": "GPIO38",
                    "width": 170,
                    "height": 320,
                }
            ],
        }
        source = pipeline.generate_board_source(board_cfg)
        self.assertIn('.platform = "st7789"', source)
        self.assertIn('.interface = "i80"', source)
        self.assertIn(".mosi_pin = GPIO_NUM_NC", source)
        self.assertIn(".miso_pin = GPIO_NUM_NC", source)
        self.assertIn(".sclk_pin = GPIO_NUM_NC", source)
        self.assertIn(".dc_pin = GPIO_NUM_7", source)
        self.assertIn(".cs_pin = GPIO_NUM_6", source)
        self.assertIn(".wr_pin = GPIO_NUM_8", source)
        self.assertIn(".rd_pin = GPIO_NUM_9", source)
        self.assertIn(".power_pin = GPIO_NUM_15", source)
        self.assertIn(".data0_pin = GPIO_NUM_39", source)
        self.assertIn(".data7_pin = GPIO_NUM_48", source)
        self.assertIn(".spi_clock_hz = 0", source)
        self.assertIn(".i80_pclk_hz = 6528000", source)

    def test_validate_manifest_checks_f32_driver_params(self):
        manifest = {
            "component": {"name": "x", "namespace": "PMAsic"},
            "drivers": {
                "x": {
                    "sources": ["x.cpp"],
                    "init_phase": "asic",
                    "driver_params": [
                        {"name": "gain", "type": "f32", "default": "big", "above": 0},
                        {"name": "lo", "type": "f32", "default": 0.1, "at_most": 3},
                    ],
                }
            },
        }
        errors = pipeline.validate_manifest(manifest, "x/manifest.yaml")
        self.assertTrue(any("driver_params[0].default must be a number" in e for e in errors),
                        msg=str(errors))
        self.assertTrue(any("driver_params[1].at_most must name another param" in e
                            for e in errors), msg=str(errors))
        self.assertFalse(any(".type must be" in e for e in errors), msg=str(errors))

    def test_generate_board_source_prefers_rotation_deg_over_rotation(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "display": [
                {
                    "platform": "st7789",
                    "name": "main_tft",
                    "spi_host": "SPI2_HOST",
                    "mosi_pin": "GPIO11",
                    "sclk_pin": "GPIO12",
                    "dc_pin": "GPIO13",
                    "cs_pin": "GPIO14",
                    "rotation": 90,
                    "rotation_deg": 180,
                }
            ],
        }
        source = pipeline.generate_board_source(board_cfg)
        self.assertIn(".rotation_deg = 180", source)
        self.assertNotIn(".rotation_deg = 90", source)

    def test_generate_board_source_defaults_st7789_geometry_when_omitted(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "display": [
                {
                    "platform": "st7789",
                    "name": "main_tft",
                    "spi_host": "SPI2_HOST",
                    "mosi_pin": "GPIO11",
                    "sclk_pin": "GPIO12",
                    "dc_pin": "GPIO13",
                    "cs_pin": "GPIO14",
                }
            ],
        }
        source = pipeline.generate_board_source(board_cfg)
        self.assertIn(".width = 240", source)
        self.assertIn(".height = 240", source)

    def test_generate_board_source_emits_thermal_sensor_zone(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "thermal": {
                "sensors": [
                    {
                        "platform": "emc2101",
                        "name": "temp0",
                        "zone": "asic",
                        "i2c_bus": "i2c0",
                        "i2c_address": 0x4C,
                    }
                ]
            },
        }
        source = pipeline.generate_board_source(board_cfg)
        self.assertIn('.zone = "asic"', source)

    def test_generate_board_source_emits_zone_threshold_array(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "thermal": {
                "thresholds": [
                    {
                        "zone": "asic",
                        "warning_temp": 75,
                        "critical_temp": 85,
                        "shutdown_temp": 95,
                    },
                    {
                        "zone": "voltage_regulator",
                        "warning_temp": 70,
                        "critical_temp": 80,
                        "shutdown_temp": 90,
                    },
                ]
            },
        }
        source = pipeline.generate_board_source(board_cfg)
        self.assertIn("static const ThermalZoneThresholdConfig thermal_zone_thresholds[]", source)
        self.assertIn('.zone = "asic"', source)
        self.assertIn('.zone = "voltage_regulator"', source)
        self.assertIn("size_t getThermalZoneThresholdCount()", source)
        self.assertIn("const ThermalZoneThresholdConfig* getThermalZoneThresholds()", source)

    def test_generate_board_source_emits_thermal_pid_config(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
            "thermal": {
                "pid": {
                    "target_temp": 60,
                    "kp": 6.0,
                    "ki": 0.1,
                    "kd": 10.0,
                }
            },
        }
        source = pipeline.generate_board_source(board_cfg)
        self.assertIn("static const ThermalPidConfig thermal_pid_config", source)
        self.assertIn(".target_temp_c = 60.000f", source)
        self.assertIn(".kp = 6.000000f", source)
        self.assertIn(".ki = 0.100000f", source)
        self.assertIn(".kd = 10.000000f", source)
        self.assertNotIn(".output_min", source)
        self.assertNotIn(".output_max", source)
        self.assertIn("const ThermalPidConfig* getThermalPidConfig()", source)

    def test_generate_board_source_emits_default_thermal_pid_config_when_omitted(self):
        board_cfg = {
            "board": {"name": "demo", "mcu": "esp32s3", "variant": "n16r8"},
        }
        source = pipeline.generate_board_source(board_cfg)
        self.assertIn("static const ThermalPidConfig thermal_pid_config", source)
        self.assertIn(".target_temp_c = 55.000f", source)
        self.assertIn(".kp = 6.000000f", source)
        self.assertIn(".ki = 0.100000f", source)
        self.assertIn(".kd = 10.000000f", source)
        self.assertNotIn(".output_min", source)
        self.assertNotIn(".output_max", source)

    def test_board_ota_id_defaults_to_board_name(self):
        cfg = {"board": {"name": "bitcube", "mcu": "esp32s3", "variant": "n16r8"}}
        self.assertEqual(pipeline.resolve_board_ota_id(cfg), "bitcube")
        self.assertEqual(pipeline.validate_board_ota_id(cfg), [])

    def test_board_ota_id_explicit_value_overrides_name(self):
        cfg = {
            "board": {
                "name": "bitcube_upsidedown",
                "ota_id": "bitcube_av_ud",
                "mcu": "esp32s3",
                "variant": "n16r8",
            }
        }
        self.assertEqual(pipeline.resolve_board_ota_id(cfg), "bitcube_av_ud")
        self.assertEqual(pipeline.validate_board_ota_id(cfg), [])

    def test_board_ota_id_rejects_illegal_and_overlong_values(self):
        base = {"board": {"name": "b", "mcu": "esp32s3", "variant": "n16r8"}}

        for bad in ("nerdqaxe++", "seventeen_chars_x", "Bitaxe", "has space", "a-b"):
            cfg = copy.deepcopy(base)
            cfg["board"]["ota_id"] = bad
            errors = pipeline.validate_board_ota_id(cfg)
            self.assertTrue(errors, msg=f"expected {bad!r} to be rejected")
            self.assertIn("board.ota_id", errors[0])

        cfg = copy.deepcopy(base)
        cfg["board"]["ota_id"] = 123
        self.assertEqual(pipeline.validate_board_ota_id(cfg), ["board.ota_id must be a string"])

    def test_board_name_unusable_as_ota_id_requires_explicit_field(self):
        cfg = {"board": {"name": "nerdqaxe++", "mcu": "esp32s3", "variant": "n16r8"}}
        errors = pipeline.validate_board_ota_id(cfg)
        self.assertTrue(errors)
        self.assertIn("add board.ota_id", errors[0])

    def test_board_identity_cmake_exposes_ota_id(self):
        cfg = {
            "board": {
                "name": "nerdqaxe++",
                "ota_id": "nerdqaxe_pp",
                "mcu": "esp32s3",
                "variant": "n16r8",
            }
        }
        rendered = pipeline.generate_board_identity_cmake(cfg)
        self.assertIn('set(PM_BOARD_NAME "nerdqaxe++")', rendered)
        self.assertIn('set(PM_BOARD_OTA_ID "nerdqaxe_pp")', rendered)
        self.assertIn(
            f"set(PM_BOARD_OTA_ID_MAX_LENGTH {pipeline.BOARD_OTA_ID_MAX_LENGTH})", rendered
        )
        # Empty is the dashboard component's own default.
        self.assertIn('set(PM_WEB_UI_SOURCE "")', rendered)
        self.assertIn('set(PM_WEB_UI_LOGO_ID "")', rendered)

    def test_board_identity_cmake_exposes_board_web_ui_selection(self):
        cfg = {
            "board": {"name": "demo_board", "ota_id": "demo"},
            "web_ui": {"dashboard_source": " other_dashboard ", "logo": "other"},
        }
        rendered = pipeline.generate_board_identity_cmake(cfg)
        self.assertIn('set(PM_WEB_UI_SOURCE "other_dashboard")', rendered)
        self.assertIn('set(PM_WEB_UI_LOGO_ID "other")', rendered)

    def test_generated_board_source_emits_ota_id(self):
        cfg = {
            "board": {
                "name": "bitcube",
                "mcu": "esp32s3",
                "variant": "n16r8",
                "description": "Bitcube",
            }
        }
        source = pipeline.generate_board_source(cfg)
        self.assertIn('.ota_id = "bitcube"', source)
        self.assertIn("const char* ota_id;", pipeline.generate_board_header(cfg))

    def test_repository_boards_have_unique_ota_ids_that_fit_the_version_field(self):
        """Every board must be distinguishable, and fit esp_app_desc_t.version."""
        board_files = sorted((ROOT_DIR / "boards").glob("*.yaml"))
        self.assertTrue(board_files, msg="expected board YAML files under boards/")

        seen = {}
        for board_file in board_files:
            cfg = yaml.safe_load(board_file.read_text(encoding="utf-8"))
            ota_id = pipeline.resolve_board_ota_id(cfg)

            self.assertEqual(
                pipeline.validate_board_ota_id(cfg),
                [],
                msg=f"{board_file.name}: invalid board ota_id {ota_id!r}",
            )
            self.assertNotIn(
                ota_id,
                seen,
                msg=f"{board_file.name}: ota_id {ota_id!r} collides with {seen.get(ota_id)}",
            )
            seen[ota_id] = board_file.name

            # esp_app_desc_t.version holds 31 usable characters and ESP-IDF
            # silently truncates a longer PROJECT_VER. Worst case for the current
            # scheme is "<ota_id>@<7-hex>-dirty".
            worst_case = len(ota_id) + 1 + len("1234567-dirty")
            self.assertLessEqual(
                worst_case,
                31,
                msg=(
                    f"{board_file.name}: '{ota_id}@<git>' can reach {worst_case} chars, "
                    "over the 31-character esp_app_desc_t.version budget"
                ),
            )

    def test_repository_boards_use_pid_target_within_safe_range(self):
        board_files = sorted((ROOT_DIR / "boards").glob("*.yaml"))
        self.assertTrue(board_files, msg="expected board YAML files under boards/")

        for board_file in board_files:
            board_cfg = yaml.safe_load(board_file.read_text(encoding="utf-8"))
            thermal_cfg = board_cfg.get("thermal", {})
            thresholds = thermal_cfg.get("thresholds", [])
            asic_threshold = next(
                (
                    entry
                    for entry in thresholds
                    if isinstance(entry, dict) and entry.get("zone") == "asic"
                ),
                None,
            )
            self.assertIsNotNone(
                asic_threshold,
                msg=f"{board_file.name}: missing thermal.thresholds entry for zone 'asic'",
            )
            min_target = 25.0
            max_target = float(asic_threshold["warning_temp"])

            pid_cfg = thermal_cfg.get("pid")
            self.assertIsInstance(
                pid_cfg,
                dict,
                msg=f"{board_file.name}: missing thermal.pid mapping",
            )
            self.assertIn(
                "target_temp",
                pid_cfg,
                msg=f"{board_file.name}: missing thermal.pid.target_temp",
            )
            pid_target = float(pid_cfg["target_temp"])
            self.assertGreaterEqual(
                pid_target,
                min_target,
                msg=(
                    f"{board_file.name}: thermal.pid.target_temp must be >= {min_target:.3f}"
                ),
            )
            self.assertLessEqual(
                pid_target,
                max_target,
                msg=(
                    f"{board_file.name}: thermal.pid.target_temp must be <= "
                    f"asic warning ({max_target:.3f})"
                ),
            )

    def test_parse_gpio_pin_handles_gpio_num_forms(self):
        self.assertEqual(pipeline.parse_gpio_pin("GPIO47"), "GPIO_NUM_47")
        self.assertEqual(pipeline.parse_gpio_pin("GPIO_NUM_10"), "GPIO_NUM_10")
        self.assertEqual(pipeline.parse_gpio_pin("GPIO_NUM_NC"), "GPIO_NUM_NC")
        self.assertEqual(pipeline.parse_gpio_pin(17), "17")

    def test_resolve_partition_offsets_reads_no_ota_factory_offset(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            temp_path = pathlib.Path(temp_dir)
            partition_csv = temp_path / "partitions.csv"
            partition_csv.write_text(
                "nvs,data,nvs,0x9000,0x6000,\n"
                "phy_init,data,phy,0xF000,0x1000,\n"
                "factory,app,factory,0x10000,0x3F0000,\n",
                encoding="utf-8",
            )

            offsets = pipeline.resolve_partition_offsets(str(partition_csv))
            self.assertEqual(offsets["nvs_offset"], 0x9000)
            self.assertEqual(offsets["app_offset"], 0x10000)

    def test_resolve_app_partition_offsets_reads_dual_ota_slots(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            temp_path = pathlib.Path(temp_dir)
            partition_csv = temp_path / "partitions.csv"
            partition_csv.write_text(
                "nvs,data,nvs,0x9000,0xC000,\n"
                "otadata,data,ota,0x15000,0x2000,\n"
                "ota_0,app,ota_0,0x20000,0x7F0000,\n"
                "ota_1,app,ota_1,0x810000,0x7F0000,\n",
                encoding="utf-8",
            )

            offsets = pipeline.resolve_app_partition_offsets(str(partition_csv))
            self.assertEqual(offsets, [0x20000, 0x810000])

    def test_debug_fault_injection_is_forced_on_every_build(self):
        key = "CONFIG_PM_DEBUG_FAULT_INJECTION"
        with tempfile.TemporaryDirectory() as temp_dir:
            sdkconfig = pathlib.Path(temp_dir) / "sdkconfig"
            # A fresh release build dir stays untouched (Kconfig default n applies).
            pipeline.sync_debug_fault_injection_sdkconfig(sdkconfig, False)
            self.assertFalse(sdkconfig.exists())
            # A fresh test-image build dir is seeded with the symbol on.
            pipeline.sync_debug_fault_injection_sdkconfig(sdkconfig, True)
            self.assertEqual(sdkconfig.read_text(encoding="utf-8"), f"{key}=y\n")
            # A build dir that once made a test image is forced back off.
            sdkconfig.write_text(f"CONFIG_A=y\n{key}=y\nCONFIG_B=y\n", encoding="utf-8")
            pipeline.sync_debug_fault_injection_sdkconfig(sdkconfig, False)
            lines = sdkconfig.read_text(encoding="utf-8").splitlines()
            self.assertNotIn(f"{key}=y", lines)
            self.assertIn(f"# {key} is not set", lines)
            self.assertIn("CONFIG_A=y", lines)
            self.assertIn("CONFIG_B=y", lines)

    def test_cmd_build_debug_inject_uses_its_own_build_dir(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            boards_dir = pathlib.Path(temp_dir) / "boards"
            boards_dir.mkdir(parents=True, exist_ok=True)
            (boards_dir / "bitaxe_gamma.yaml").write_text(
                "board:\n  name: bitaxe_gamma\n", encoding="utf-8")
            args = type("Args", (), {"board": "bitaxe_gamma", "build_dir": None, "debug_inject": True})()
            with mock.patch.object(pipeline, "cmd_generate"), \
                    mock.patch.object(pipeline, "remove_stale_picolibc_build_dir_if_needed"), \
                    mock.patch.object(pipeline, "board_files", _boards_in(boards_dir)), \
                    mock.patch.object(pipeline, "run_idf_build") as run_idf_build_mock, \
                    mock.patch.object(pipeline, "check_ext_ram_bss"), \
                    mock.patch.object(pipeline, "merge_bin"):
                pipeline.cmd_build(args)
            run_idf_build_mock.assert_called_once_with(
                "bitaxe_gamma",
                pipeline.PROJECT_ROOT / "build_bitaxe_gamma_inject",
                {"board": {"name": "bitaxe_gamma"}},
                debug_inject=True,
                production_test=False,
                burn_in=False,
                mark_dirty=False,
            )

    def test_production_test_is_forced_on_every_build(self):
        key = "CONFIG_PM_PRODUCTION_TEST"
        with tempfile.TemporaryDirectory() as temp_dir:
            sdkconfig = pathlib.Path(temp_dir) / "sdkconfig"
            # A fresh release build dir stays untouched (Kconfig default n applies).
            pipeline.sync_production_test_sdkconfig(sdkconfig, False)
            self.assertFalse(sdkconfig.exists())
            # A fresh QC build dir is seeded with the symbol on.
            pipeline.sync_production_test_sdkconfig(sdkconfig, True)
            self.assertEqual(sdkconfig.read_text(encoding="utf-8"), f"{key}=y\n")
            # A build dir that once made a QC image is forced back off.
            sdkconfig.write_text(f"CONFIG_A=y\n{key}=y\nCONFIG_B=y\n", encoding="utf-8")
            pipeline.sync_production_test_sdkconfig(sdkconfig, False)
            lines = sdkconfig.read_text(encoding="utf-8").splitlines()
            self.assertNotIn(f"{key}=y", lines)
            self.assertIn(f"# {key} is not set", lines)
            self.assertIn("CONFIG_A=y", lines)
            self.assertIn("CONFIG_B=y", lines)
            # With the board known, on also forces the QC console and no log colours,
            # replacing whatever the build dir held for those symbols.
            board = {"board": {"name": "x", "mcu": "esp32s3"}}
            sdkconfig.write_text("CONFIG_ESP_CONSOLE_UART_DEFAULT=y\nCONFIG_LOG_COLORS=y\n"
                                 "CONFIG_A=y\n", encoding="utf-8")
            pipeline.sync_production_test_sdkconfig(sdkconfig, True, board)
            lines = sdkconfig.read_text(encoding="utf-8").splitlines()
            self.assertNotIn("CONFIG_ESP_CONSOLE_UART_DEFAULT=y", lines)
            self.assertNotIn("CONFIG_LOG_COLORS=y", lines)
            self.assertIn("# CONFIG_ESP_CONSOLE_UART_DEFAULT is not set", lines)
            self.assertIn("CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y", lines)
            self.assertIn("# CONFIG_LOG_COLORS is not set", lines)
            self.assertIn(f"{key}=y", lines)
            self.assertIn("CONFIG_A=y", lines)

    def test_cmd_build_production_test_uses_its_own_build_dir(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            boards_dir = pathlib.Path(temp_dir) / "boards"
            boards_dir.mkdir(parents=True, exist_ok=True)
            (boards_dir / "bitaxe_gamma.yaml").write_text(
                "board:\n  name: bitaxe_gamma\n", encoding="utf-8")
            args = type("Args", (), {"board": "bitaxe_gamma", "build_dir": None, "production_test": True})()
            with mock.patch.object(pipeline, "cmd_generate") as cmd_generate_mock, \
                    mock.patch.object(pipeline, "provided_types", return_value={"production_test"}), \
                    mock.patch.object(pipeline, "remove_stale_picolibc_build_dir_if_needed"), \
                    mock.patch.object(pipeline, "board_files", _boards_in(boards_dir)), \
                    mock.patch.object(pipeline, "run_idf_build") as run_idf_build_mock, \
                    mock.patch.object(pipeline, "check_ext_ram_bss"), \
                    mock.patch.object(pipeline, "merge_bin"):
                pipeline.cmd_build(args)
            run_idf_build_mock.assert_called_once_with(
                "bitaxe_gamma",
                pipeline.PROJECT_ROOT / "build_bitaxe_gamma_qc",
                {"board": {"name": "bitaxe_gamma"}},
                debug_inject=False,
                production_test=True,
                burn_in=False,
                mark_dirty=False,
            )
            # The generate step knows the kind too: the console override lives in the
            # generated sdkconfig defaults.
            self.assertTrue(cmd_generate_mock.call_args.args[0].production_test)

    def test_burn_in_block_applies_to_the_burn_in_image_only(self):
        # pm_bitcube's burn-in image mines at core mask 2, a stress screen; every other image stays at 64.
        board = yaml.safe_load((pipeline.PROJECT_ROOT / "boards" / "pm_bitcube.yaml").read_text(encoding="utf-8"))
        manifests = pipeline.load_manifests(str(pipeline.PROJECT_ROOT / "components"))
        pipeline.set_active_driver_specs(manifests)
        board, _ = pipeline.drop_unprovided_parts(board, manifests)
        self.assertEqual(pipeline.validate_board_config(board, manifests), [])
        shipping = pipeline.generate_driver_params_header(board, manifests)
        self.assertIn(".core_mask_difficulty = 64,", shipping)
        burn_in = pipeline.generate_driver_params_header(pipeline.apply_burn_in_params(board), manifests)
        self.assertIn(".core_mask_difficulty = 2,", burn_in)
        self.assertNotIn(".core_mask_difficulty = 64,", burn_in)
        self.assertEqual(board["asic"][0]["burn_in"], {"core_mask_difficulty": 2})  # input untouched

    def test_burn_in_block_holds_only_valid_driver_params(self):
        manifests = pipeline.load_manifests(str(pipeline.PROJECT_ROOT / "components"))
        specs = pipeline.build_driver_spec_lookup(manifests)
        check = lambda block: pipeline.validate_burn_in_params(
            {"platform": "a3197", "burn_in": block}, "asic[0]", specs)
        self.assertEqual(check({"core_mask_difficulty": 2}), [])
        self.assertTrue(any("core_mask_dificulty is not a driver param of a3197" in e
                            for e in check({"core_mask_dificulty": 2})))
        self.assertTrue(any("core_mask_difficulty" in e for e in check({"core_mask_difficulty": 512})))
        self.assertTrue(any("must be a mapping" in e for e in check(2)))

    def test_cmd_build_burn_in_generates_for_the_burn_in_image(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            boards_dir = pathlib.Path(temp_dir) / "boards"
            boards_dir.mkdir(parents=True, exist_ok=True)
            (boards_dir / "bitaxe_gamma.yaml").write_text(
                "board:\n  name: bitaxe_gamma\n", encoding="utf-8")
            args = type("Args", (), {"board": "bitaxe_gamma", "build_dir": None, "burn_in": True})()
            with mock.patch.object(pipeline, "cmd_generate") as cmd_generate_mock, \
                    mock.patch.object(pipeline, "burn_in_cert", return_value="station.pem"), \
                    mock.patch.object(pipeline, "remove_stale_picolibc_build_dir_if_needed"), \
                    mock.patch.object(pipeline, "board_files", _boards_in(boards_dir)), \
                    mock.patch.object(pipeline, "run_idf_build"), \
                    mock.patch.object(pipeline, "check_ext_ram_bss"), \
                    mock.patch.object(pipeline, "merge_bin"):
                pipeline.cmd_build(args)
            self.assertTrue(cmd_generate_mock.call_args.args[0].burn_in)
            self.assertFalse(cmd_generate_mock.call_args.args[0].production_test)

    def test_debug_inject_and_production_test_are_exclusive(self):
        with mock.patch.object(sys, "argv", ["build_pipeline.py", "build", "bitaxe_gamma",
                                          "--debug-inject", "--production-test"]), \
                mock.patch.object(pipeline, "cmd_build"), \
                contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit):
                pipeline.main()

    @mock.patch.object(pipeline, "burn_in_cert", lambda: "/station.pem")
    def test_burn_in_certificate_is_forced_on_every_build(self):
        key = "CONFIG_MBEDTLS_CUSTOM_CERTIFICATE_BUNDLE"
        path_line = f'{key}_PATH="/station.pem"'
        with tempfile.TemporaryDirectory() as temp_dir:
            sdkconfig = pathlib.Path(temp_dir) / "sdkconfig"
            # A fresh release build dir stays untouched (Kconfig default n applies).
            pipeline.sync_burn_in_sdkconfig(sdkconfig, False)
            self.assertFalse(sdkconfig.exists())
            # A fresh burn-in build dir is seeded with the station certificate.
            pipeline.sync_burn_in_sdkconfig(sdkconfig, True)
            self.assertEqual(sdkconfig.read_text(encoding="utf-8").splitlines(), [f"{key}=y", path_line])
            # A build dir that once made a burn-in image is forced back off, path and all.
            sdkconfig.write_text(f"CONFIG_A=y\n{key}=y\n{path_line}\nCONFIG_B=y\n", encoding="utf-8")
            pipeline.sync_burn_in_sdkconfig(sdkconfig, False)
            lines = sdkconfig.read_text(encoding="utf-8").splitlines()
            self.assertEqual(lines, ["CONFIG_A=y", "CONFIG_B=y", f"# {key} is not set"])

    def test_cmd_build_burn_in_uses_its_own_build_dir(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            boards_dir = pathlib.Path(temp_dir) / "boards"
            boards_dir.mkdir(parents=True, exist_ok=True)
            (boards_dir / "bitaxe_gamma.yaml").write_text(
                "board:\n  name: bitaxe_gamma\n", encoding="utf-8")
            args = type("Args", (), {"board": "bitaxe_gamma", "build_dir": None, "burn_in": True})()
            with mock.patch.object(pipeline, "cmd_generate") as cmd_generate_mock, \
                    mock.patch.object(pipeline, "burn_in_cert", return_value="station.pem"), \
                    mock.patch.object(pipeline, "remove_stale_picolibc_build_dir_if_needed"), \
                    mock.patch.object(pipeline, "board_files", _boards_in(boards_dir)), \
                    mock.patch.object(pipeline, "run_idf_build") as run_idf_build_mock, \
                    mock.patch.object(pipeline, "check_ext_ram_bss"), \
                    mock.patch.object(pipeline, "merge_bin"):
                pipeline.cmd_build(args)
            run_idf_build_mock.assert_called_once_with(
                "bitaxe_gamma",
                pipeline.PROJECT_ROOT / "build_bitaxe_gamma_burnin",
                {"board": {"name": "bitaxe_gamma"}},
                debug_inject=False,
                production_test=False,
                burn_in=True,
                mark_dirty=False,
            )
            # The generated defaults are the release ones: only the certificate differs.
            self.assertFalse(cmd_generate_mock.call_args.args[0].production_test)

    def test_burn_in_is_exclusive_with_the_other_test_images(self):
        for other in ("--debug-inject", "--production-test"):
            with self.subTest(other), \
                    mock.patch.object(sys, "argv", ["build_pipeline.py", "build", "bitaxe_gamma", "--burn-in", other]), \
                    mock.patch.object(pipeline, "cmd_build"), \
                    contextlib.redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit):
                    pipeline.main()

    def test_burn_in_image_kind(self):
        body = (pipeline.SCRIPT_DIR / "build_pipeline.py").read_text(encoding="utf-8")
        body = body[body.index("def run_idf_build("):]
        body = body[: body.index("\ndef ")]
        self.assertIn("sync_burn_in_sdkconfig(sdkconfig_path, burn_in)", body)
        self.assertIn('"burnin" if burn_in', body)
        cmake = (pipeline.PROJECT_ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn('set(PM_IMAGE_TAG "burnin-")', cmake)

    def test_production_test_sdkconfig_defaults_force_usb_console_on_esp32s3(self):
        board = {"board": {"name": "x", "mcu": "esp32s3"},
                 "build": {"console": "uart_default"}}
        release = pipeline.generate_board_sdkconfig_defaults(board).splitlines()
        self.assertNotIn("CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y", release)
        self.assertNotIn("CONFIG_PM_PRODUCTION_TEST=y", release)
        self.assertNotIn("# CONFIG_LOG_COLORS is not set", release)
        qc = pipeline.generate_board_sdkconfig_defaults(board, production_test=True).splitlines()
        self.assertIn("CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y", qc)
        self.assertIn("CONFIG_ESP_CONSOLE_SECONDARY_NONE=y", qc)
        self.assertIn("# CONFIG_ESP_CONSOLE_UART_DEFAULT is not set", qc)
        self.assertIn("# CONFIG_LOG_COLORS is not set", qc)
        self.assertIn("CONFIG_PM_PRODUCTION_TEST=y", qc)
        # The release lines are a prefix of the QC lines: nothing else changes.
        self.assertEqual(qc[:len(release)], release)
        # A board already on USB-Serial-JTAG gets the same console twice over, harmlessly.
        usb_board = {"board": {"name": "x", "mcu": "esp32s3"},
                     "build": {"console": "usb_serial_jtag"}}
        usb_qc = pipeline.generate_board_sdkconfig_defaults(usb_board, production_test=True)
        self.assertIn("CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y", usb_qc.splitlines())

    def test_production_test_sdkconfig_defaults_keep_the_console_on_other_targets(self):
        board = {"board": {"name": "x", "mcu": "esp32"}}
        qc = pipeline.generate_board_sdkconfig_defaults(board, production_test=True).splitlines()
        self.assertNotIn("CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y", qc)
        self.assertIn("CONFIG_PM_PRODUCTION_TEST=y", qc)
        self.assertIn("# CONFIG_LOG_COLORS is not set", qc)

    def test_cmd_build_uses_board_name_for_default_paths(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            temp_path = pathlib.Path(temp_dir)
            boards_dir = temp_path / "boards"
            boards_dir.mkdir(parents=True, exist_ok=True)
            (boards_dir / "bitaxe_gamma.yaml").write_text(
                "board:\n  name: bitaxe_gamma\n",
                encoding="utf-8",
            )

            args = type(
                "Args",
                (),
                {
                    "board": "bitaxe_gamma",
                    "build_dir": None,
                },
            )()

            with mock.patch.object(pipeline, "cmd_generate") as cmd_generate_mock, \
                    mock.patch.object(
                        pipeline, "remove_stale_picolibc_build_dir_if_needed"
                    ) as cleanup_mock, \
                    mock.patch.object(pipeline, "board_files", _boards_in(boards_dir)), \
                    mock.patch.object(pipeline, "run_idf_build") as run_idf_build_mock, \
                    mock.patch.object(pipeline, "check_ext_ram_bss"), \
                    mock.patch.object(pipeline, "merge_bin") as merge_bin_mock, \
                    contextlib.redirect_stdout(io.StringIO()) as output:
                pipeline.cmd_build(args)

            # Every build tells the builder about Espressif's binary libraries.
            for words in ("Wi-Fi, PHY, coexistence and Bluetooth controller", "Apache License 2.0",
                          "without\nsource code", "not part of this project or its GPL-3.0 licence"):
                self.assertIn(words, output.getvalue())
            expected_build_path = pipeline.PROJECT_ROOT / "build_bitaxe_gamma"
            expected_output_with_nvs = expected_build_path / "bitaxe_gamma.bin"
            expected_output_without_nvs = expected_build_path / "bitaxe_gamma_no_nvs.hex"
            cmd_generate_mock.assert_called_once()
            cleanup_mock.assert_called_once_with(expected_build_path, project_root=pipeline.PROJECT_ROOT)
            run_idf_build_mock.assert_called_once_with(
                "bitaxe_gamma",
                expected_build_path,
                {"board": {"name": "bitaxe_gamma"}},
                debug_inject=False,
                production_test=False,
                burn_in=False,
                mark_dirty=False,
            )
            self.assertEqual(merge_bin_mock.call_count, 2)
            merge_bin_mock.assert_has_calls(
                [
                    mock.call(
                        build_dir=str(expected_build_path),
                        output_file=str(expected_output_with_nvs),
                        board_name="bitaxe_gamma",
                        chip="esp32",
                        flash_mode="dio",
                        flash_size="4MB",
                        flash_freq="40m",
                        include_nvs=True,
                        output_format="raw",
                        partition_table_csv="partitions_4mb_ota.csv",
                    ),
                    mock.call(
                        build_dir=str(expected_build_path),
                        output_file=str(expected_output_without_nvs),
                        board_name="bitaxe_gamma",
                        chip="esp32",
                        flash_mode="dio",
                        flash_size="4MB",
                        flash_freq="40m",
                        include_nvs=False,
                        output_format="hex",
                        partition_table_csv="partitions_4mb_ota.csv",
                    ),
                ]
            )

    def test_cmd_merge_defaults_to_with_nvs_output(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            temp_path = pathlib.Path(temp_dir)
            board_path = temp_path / "bitaxe_gamma.yaml"
            board_path.write_text("board:\n  name: bitaxe_gamma\n", encoding="utf-8")

            args = type(
                "Args",
                (),
                {
                    "board": str(board_path),
                    "build_dir": "build_bitaxe_gamma",
                    "output_file": None,
                    "without_nvs": False,
                },
            )()

            with mock.patch.object(pipeline, "merge_bin") as merge_bin_mock:
                pipeline.cmd_merge(args)

            merge_bin_mock.assert_called_once_with(
                build_dir="build_bitaxe_gamma",
                output_file=os.path.join("build_bitaxe_gamma", "bitaxe_gamma.bin"),
                board_name="bitaxe_gamma",
                chip="esp32",
                flash_mode="dio",
                flash_size="4MB",
                flash_freq="40m",
                include_nvs=True,
                output_format="raw",
                partition_table_csv="partitions_4mb_ota.csv",
            )

    def test_cmd_merge_without_nvs_uses_preserve_settings_output(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            temp_path = pathlib.Path(temp_dir)
            board_path = temp_path / "bitaxe_gamma.yaml"
            board_path.write_text("board:\n  name: bitaxe_gamma\n", encoding="utf-8")

            args = type(
                "Args",
                (),
                {
                    "board": str(board_path),
                    "build_dir": "build_bitaxe_gamma",
                    "output_file": None,
                    "without_nvs": True,
                },
            )()

            with mock.patch.object(pipeline, "merge_bin") as merge_bin_mock:
                pipeline.cmd_merge(args)

            merge_bin_mock.assert_called_once_with(
                build_dir="build_bitaxe_gamma",
                output_file=os.path.join("build_bitaxe_gamma", "bitaxe_gamma_no_nvs.hex"),
                board_name="bitaxe_gamma",
                chip="esp32",
                flash_mode="dio",
                flash_size="4MB",
                flash_freq="40m",
                include_nvs=False,
                output_format="hex",
                partition_table_csv="partitions_4mb_ota.csv",
            )

    def test_duplicate_picolibc_specs_detection_scans_toolchain_flags(self):
        with tempfile.TemporaryDirectory() as tmp_dir:
            build_path = pathlib.Path(tmp_dir) / "build_board"
            toolchain_dir = build_path / "toolchain"
            toolchain_dir.mkdir(parents=True)
            (toolchain_dir / "cflags").write_text(
                "-specs=picolibc.specs\n"
                '"-specs=C:/repo/build_board/specs/picolibc.specs"\n',
                encoding="utf-8",
            )

            self.assertTrue(pipeline.toolchain_flags_have_duplicate_picolibc_specs(build_path))

    def test_stale_duplicate_picolibc_build_dir_cleanup_stays_inside_project(self):
        with tempfile.TemporaryDirectory() as tmp_dir:
            project_root = pathlib.Path(tmp_dir)
            build_path = project_root / "build_board"
            toolchain_dir = build_path / "toolchain"
            toolchain_dir.mkdir(parents=True)
            (toolchain_dir / "cflags").write_text(
                "-specs=picolibc.specs\n"
                '"-specs=C:/repo/build_board/specs/picolibc.specs"\n',
                encoding="utf-8",
            )

            removed = pipeline.remove_stale_picolibc_build_dir_if_needed(
                build_path, project_root=project_root
            )

            self.assertTrue(removed)
            self.assertFalse(build_path.exists())

    def test_cmd_build_removes_a_stale_build_dir_before_building(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            project_root = pathlib.Path(temp_dir)
            boards_dir = project_root / "boards"
            boards_dir.mkdir(parents=True, exist_ok=True)
            (boards_dir / "bitaxe_gamma.yaml").write_text(
                "board:\n  name: bitaxe_gamma\n",
                encoding="utf-8",
            )

            build_path = project_root / "build_bitaxe_gamma"
            stale_output = build_path / "stale_output"
            stale_output.mkdir(parents=True, exist_ok=True)
            (stale_output / "index.html").write_text("stale", encoding="utf-8")
            toolchain_dir = build_path / "toolchain"
            toolchain_dir.mkdir(parents=True, exist_ok=True)
            (toolchain_dir / "cflags").write_text(
                "-specs=picolibc.specs\n"
                '"-specs=C:/repo/build_bitaxe_gamma/specs/picolibc.specs"\n',
                encoding="utf-8",
            )

            args = type(
                "Args",
                (),
                {
                    "board": "bitaxe_gamma",
                    "build_dir": None,
                },
            )()
            builds = []

            def run_idf(_board_name, build_dir, _board_config, **_kind):
                self.assertFalse(stale_output.exists())
                builds.append(pathlib.Path(build_dir))

            with mock.patch.object(pipeline, "PROJECT_ROOT", project_root), \
                    mock.patch.object(pipeline, "cmd_generate"), \
                    mock.patch.object(pipeline, "run_idf_build", side_effect=run_idf), \
                    mock.patch.object(pipeline, "check_ext_ram_bss"), \
                    mock.patch.object(pipeline, "merge_bin"):
                pipeline.cmd_build(args)

            self.assertEqual(builds, [build_path])

    def test_main_shorthand_board_name_routes_to_build_command(self):
        with mock.patch.object(pipeline, "cmd_build") as cmd_build_mock, \
                mock.patch.object(pipeline, "cmd_generate") as cmd_generate_mock, \
                mock.patch.object(pipeline, "cmd_merge") as cmd_merge_mock, \
                mock.patch.object(sys, "argv", ["build_pipeline.py", "bitaxe_gamma"]):
            pipeline.main()

        cmd_build_mock.assert_called_once()
        cmd_generate_mock.assert_not_called()
        cmd_merge_mock.assert_not_called()
        args = cmd_build_mock.call_args.args[0]
        self.assertEqual(args.board, "bitaxe_gamma")
        self.assertIsNone(args.build_dir)

    def test_main_generates_files_and_is_idempotent(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            temp_path = pathlib.Path(temp_dir)
            board_path = temp_path / "board.yaml"
            components_dir = temp_path / "components"
            manifest_dir = components_dir / "asic"
            output_dir = temp_path / "generated"
            manifest_dir.mkdir(parents=True, exist_ok=True)

            board_path.write_text(
                textwrap.dedent(
                    """
                    board:
                      name: test_board
                      mcu: esp32s3
                      variant: n16r8
                    uart:
                      buses:
                        - id: uart1
                          tx: 17
                          rx: 18
                          baud_rate: 115200
                    asic:
                      - platform: demoasic
                        name: demo0
                        uart_bus: uart1
                        reset_pin: 5
                        chip_count: 1
                        default_frequency: 485
                        default_voltage: 1200
                    thermal:
                      thresholds:
                        - zone: asic
                          warning_temp: 75
                          critical_temp: 85
                          shutdown_temp: 95
                    """
                ).strip()
                + "\n",
                encoding="utf-8",
            )

            (manifest_dir / "manifest.yaml").write_text(
                textwrap.dedent(
                    """
                    component:
                      name: asic
                      namespace: PMAsic
                    drivers:
                      demoasic:
                        sources:
                          - demoasic_driver.cpp
                        init_phase: asic
                    generators:
                      - script: ../../make_table.py
                        output: table_generated.h
                    resources:
                      tasks: []
                    """
                ).strip()
                + "\n",
                encoding="utf-8",
            )
            (temp_path / "make_table.py").write_text(
                "import pathlib, sys\npathlib.Path(sys.argv[2]).write_text('table')\n", encoding="utf-8")

            _generate(temp_path, board_path, output_dir)

            for filename in (
                "board_config.h",
                "board_config.cpp",
                "component_manifest.h",
                "init_order.h",
                "active_drivers.cmake",
                "nvs_defaults.csv",
                "nvs_defaults_apply.h",
                "nvs_defaults_apply.cpp",
                "table_generated.h",
            ):
                self.assertTrue((output_dir / filename).exists(), msg=f"missing {filename}")

            active_drivers = (output_dir / "active_drivers.cmake").read_text(encoding="utf-8")
            self.assertIn('set(PM_ASIC_DRIVER_SRCS\n    "demoasic_driver.cpp"\n)', active_drivers)
            self.assertFalse((output_dir / "active_drivers.h").exists())
            nvs_defaults = (output_dir / "nvs_defaults.csv").read_text(encoding="utf-8")
            self.assertIn("pm_miner,namespace", nvs_defaults)
            self.assertIn("asic_frequency,data,u32,485", nvs_defaults)

            self.assertIn("All files up to date", _generate(temp_path, board_path, output_dir))


class BoardConfigGenerationTests(unittest.TestCase):
    """Board source/header generation cases folded in from test_generate_board_config.py."""

    def test_validate_board_config_requires_board_section(self):
        errors = pipeline.validate_board_config({})
        self.assertTrue(
            any("Missing required top-level section 'board'" in err for err in errors),
            msg=f"expected missing-board error, got: {errors}",
        )

    def test_generate_board_source_escapes_cpp_string_literals(self):
        config = {
            "board": {
                "name": "bitaxe_test",
                "mcu": "esp32s3",
                "variant": "n16r8",
                "description": "desc with \"quote\" and backslash \\ and line\nbreak\tend",
            }
        }

        source = pipeline.generate_board_source(config)
        self.assertIn(
            '.description = "desc with \\"quote\\" and backslash \\\\ and line\\nbreak\\tend"',
            source,
        )

    def test_generate_board_source_sets_tls_from_pool_scheme(self):
        config = {
            "board": {
                "name": "bitaxe_test",
                "mcu": "esp32s3",
                "variant": "n16r8",
            },
            "pool": {
                "primary": {
                    "url": "stratum+tls://pool.example.com:3334",
                    "username": "u",
                    "password": "p",
                    "suggest_difficulty": 4096,
                },
                "fallback": {
                    "url": "stratum+tcp://backup.example.com:3333",
                    "username": "u2",
                    "password": "p2",
                    "suggest_difficulty": 1024,
                },
            },
        }

        source = pipeline.generate_board_source(config)
        self.assertIn('.url = "stratum+tls://pool.example.com:3334"', source)
        self.assertIn('.url = "stratum+tcp://backup.example.com:3333"', source)
        self.assertIn(".suggest_difficulty = 4096", source)
        self.assertIn(".suggest_difficulty = 1024", source)
        self.assertIn(".use_tls = true", source)
        self.assertIn(".use_tls = false", source)

    def test_generate_board_source_emits_mining_mode_presets(self):
        config = {
            "board": {
                "name": "bitaxe_test",
                "mcu": "esp32s3",
                "variant": "n16r8",
            },
            "mining_modes": {
                "default_mode": "quiet",
                "presets": [
                    {"id": "quiet", "frequency_mhz": 300, "voltage_mv": 310},
                    {"id": "turbo", "frequency_mhz": 500, "voltage_mv": 340},
                ],
            },
        }

        source = pipeline.generate_board_source(config)
        self.assertIn("static const MiningModeConfig mining_mode_configs[]", source)
        self.assertIn('.id = "quiet"', source)
        self.assertIn(".frequency_mhz = 300", source)
        self.assertIn(".voltage_mv = 310", source)
        self.assertIn('static const char *default_mining_mode_id = "quiet";', source)
        self.assertIn("size_t getMiningModeCount()", source)
        self.assertIn("const MiningModeConfig* getMiningModeConfigs()", source)
        self.assertIn("const char* getDefaultMiningModeId()", source)

    def test_generate_board_header_has_mining_modes_and_no_display_chip_variant(self):
        header = pipeline.generate_board_header(
            {
                "board": {
                    "name": "bitaxe_test",
                    "mcu": "esp32s3",
                    "variant": "n16r8",
                }
            }
        )

        # chip_variant belongs to the st7365p driver_params.
        self.assertNotIn("chip_variant", header)
        self.assertIn("struct MiningModeConfig", header)
        self.assertIn("size_t getMiningModeCount();", header)
        self.assertIn("const MiningModeConfig* getMiningModeConfigs();", header)
        self.assertIn("const char* getDefaultMiningModeId();", header)
        for field in ("voltage_dvm_channel", "voltage_gain", "voltage_offset",
                      "voltage_min_valid", "voltage_max_valid"):
            self.assertNotIn(field, header)

    def test_main_generates_escaped_board_source_file(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            temp_path = pathlib.Path(temp_dir)
            board_path = temp_path / "board.yaml"
            output_dir = temp_path / "generated"
            components_dir = temp_path / "components"
            components_dir.mkdir(parents=True, exist_ok=True)

            board_path.write_text(
                textwrap.dedent(
                    """
                    board:
                      name: bitaxe_escape
                      mcu: esp32s3
                      variant: n16r8
                      description: "desc with \\"quote\\" and backslash \\\\ test"
                    """
                ).strip()
                + "\n",
                encoding="utf-8",
            )

            _generate(temp_path, board_path, output_dir)

            generated_cpp = (output_dir / "board_config.cpp").read_text(encoding="utf-8")
            self.assertIn(
                '.description = "desc with \\"quote\\" and backslash \\\\ test"',
                generated_cpp,
            )
            self.assertNotIn('.description = "desc with "quote"', generated_cpp)


def _boards_in(boards_dir):
    """A board_files() that knows the boards of one directory."""
    return lambda: {path.stem: path for path in sorted(boards_dir.glob("*.yaml"))}


def _generate(project_root, board_path, output_dir, *extra_roots):
    """Run `generate` with project_root as this repo; returns what it printed."""
    argv = ["build_pipeline.py", "generate", "--board", str(board_path), "--output", str(output_dir)]
    for table in ROOT_DIR.glob("partitions*.csv"):
        shutil.copy(table, project_root)
    for root in extra_roots:
        argv += ["--extra-root", str(root)]
    out = io.StringIO()
    try:
        with mock.patch.object(pipeline, "PROJECT_ROOT", pathlib.Path(project_root)), \
                mock.patch.object(sys, "argv", argv), contextlib.redirect_stdout(out):
            pipeline.main()
    finally:
        pipeline.set_extra_roots([])  # also forgets the drivers of this run
    return out.getvalue()


class SourceRootTests(unittest.TestCase):
    """--extra-root: boards and components of a second directory laid over this repo."""

    BOARD = textwrap.dedent("""\
        board: {name: NAME, ota_id: NAME, mcu: esp32s3, variant: n16r8, release: true}
        uart: {buses: [{id: uart1, tx: 17, rx: 18, baud_rate: 115200}]}
        asic:
          - {platform: ASIC, name: chain0, uart_bus: uart1, reset_pin: 5, chip_count: 1,
             default_frequency: 485, default_voltage: 1200}
        thermal: {thresholds: [{zone: asic, warning_temp: 75, critical_temp: 85, shutdown_temp: 95}]}
        """)
    # What a product's root may leave out: the user interface.
    UI = textwrap.dedent("""\
        display:
          - {platform: panel, name: disp0, spi_host: SPI2_HOST, mosi_pin: 11, sclk_pin: 12,
             dc_pin: 13, cs_pin: 14, width: 320, height: 320}
        physical_ui: {platform: fancy_ui, inputs: [{platform: touch, name: touch0}]}
        web_ui: {platform: http_server}
        """)

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.core = pathlib.Path(temp.name) / "core"
        self.product = pathlib.Path(temp.name) / "product"
        self.output = pathlib.Path(temp.name) / "generated"
        self.manifest(self.core, "asic", "asic", "drivers: {openchip: {sources: [openchip.cpp], init_phase: asic}}")
        self.board(self.core, "open_board", "openchip", self.UI)
        self.product.mkdir()
        self.addCleanup(pipeline.set_extra_roots, [])
        patcher = mock.patch.object(pipeline, "PROJECT_ROOT", self.core)
        patcher.start()
        self.addCleanup(patcher.stop)

    def manifest(self, root, directory, name, body=""):
        path = root / "components" / directory / "manifest.yaml"
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(f"component: {{name: {name}, namespace: PM}}\n{body}\n", encoding="utf-8")

    def board(self, root, name, asic, more=""):
        path = root / "boards" / f"{name}.yaml"
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(self.BOARD.replace("NAME", name).replace("ASIC", asic) + more, encoding="utf-8")

    def product_drivers(self):
        """The product root's own chip, screen, touch panel, on-device UI and dashboard."""
        self.manifest(self.product, "asic/closedchip", "closedchip",
                      "drivers: {closedchip: {sources: [closedchip.cpp], init_phase: asic}}")
        self.manifest(self.product, "physical_ui", "physical_ui",
                      "provides: [{type: physical_ui}]\n"
                      "drivers:\n"
                      "  panel: {sources: [panel.cpp], init_phase: display}\n"
                      "  touch: {sources: [touch.cpp], config_struct: PhysicalUiInputConfig, input_kind: button}")
        self.manifest(self.product, "web_ui", "web_ui", "dashboards: [dash]")

    def listing(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            pipeline.cmd_list(None)
        return {line.split()[0]: line.split(None, 2)[1:] for line in out.getvalue().splitlines()}

    def test_ui_parts_no_root_provides_are_left_out_and_named(self):
        printed = _generate(self.core, "open_board", self.output)
        self.assertIn("Left out, no source root provides it: display panel, input touch, "
                      "on-device UI fancy_ui, web dashboard", printed)
        self.assertNotIn('"panel"', (self.output / "board_config.cpp").read_text(encoding="utf-8"))
        self.assertEqual(self.listing(), {"open_board": ["core", "builds without: display panel, input touch, "
                                                         "on-device UI fancy_ui, web dashboard"]})

    def test_a_board_needs_its_mining_drivers(self):
        self.board(self.core, "open_board", "closedchip")
        with contextlib.redirect_stderr(io.StringIO()) as err, self.assertRaises(SystemExit):
            _generate(self.core, "open_board", self.output)
        self.assertIn("Board references platform 'closedchip' but no manifest declares this driver", err.getvalue())
        self.assertEqual(self.listing()["open_board"], ["core", "cannot be built, no driver for: closedchip"])

    def test_another_root_adds_its_boards_and_drivers(self):
        self.product_drivers()
        self.board(self.product, "closed_board", "closedchip")
        printed = _generate(self.core, "closed_board", self.output, self.product)
        self.assertNotIn("Left out, no source root provides it: display", printed)
        # The driver's source, seen from this repo's components/asic/.
        self.assertIn('set(PM_ASIC_DRIVER_SRCS\n    "../../../product/components/asic/closedchip/closedchip.cpp"\n)',
                      (self.output / "active_drivers.cmake").read_text(encoding="utf-8"))
        pipeline.set_extra_roots([self.product])
        self.assertEqual(self.listing(), {"closed_board": ["product", "builds"], "open_board": ["core", "builds"]})
        self.assertEqual(pipeline.resolve_build_dir("build_x"), self.product.resolve() / "build_x")

    def test_a_name_in_two_roots_is_an_error(self):
        self.board(self.product, "open_board", "openchip")
        pipeline.set_extra_roots([self.product])
        with self.assertRaisesRegex(SystemExit, "board 'open_board' is in two source roots"):
            pipeline.board_files()
        self.manifest(self.product, "other", "asic")
        with self.assertRaisesRegex(SystemExit, "component 'asic' is declared twice"):
            pipeline.load_manifests(*pipeline.component_dirs())
        self.manifest(self.product, "other", "other", "drivers: {openchip: {sources: [x.cpp], init_phase: asic}}")
        with self.assertRaisesRegex(SystemExit, "driver 'openchip' is declared twice"):
            pipeline.load_manifests(*pipeline.component_dirs())
        with self.assertRaisesRegex(SystemExit, "is not a directory"):
            pipeline.set_extra_roots([self.product / "missing"])

    def test_only_a_build_with_a_firmware_url_pulls_updates(self):
        # An image without the product's root must never update itself to the product's firmware.
        released = {"board": {"release": True}}
        self.assertEqual(pipeline.resolve_update_manifest_url(released), "")
        (self.product / "product.yaml").write_text("firmware_url: https://example.invalid\n", encoding="utf-8")
        pipeline.set_extra_roots([self.product])
        self.assertEqual(pipeline.resolve_update_manifest_url(released), "https://example.invalid/manifest.json")

    def test_test_images_need_the_root_that_supplies_them(self):
        for kind, message in (("production_test", "needs a source root with a production_test component"),
                              ("burn_in", "needs a source root with tools/burn_in/qc_station_cert.pem")):
            args = argparse.Namespace(board="open_board", build_dir=None, **{kind: True})
            with self.subTest(kind), mock.patch.object(pipeline, "run_idf_build") as build, \
                    self.assertRaisesRegex(SystemExit, message):
                pipeline.cmd_build(args)
            build.assert_not_called()

    def test_the_dirty_mark_survives_the_version_cut(self):
        # esp_app_desc_t.version holds 31 characters. A cut "-dirt" would pass a release
        # check that refuses images ending in "-dirty".
        cmake = (ROOT_DIR / "CMakeLists.txt").read_text(encoding="utf-8")
        start = cmake.index("execute_process(\n    COMMAND git describe")
        script = self.product / "version.cmake"
        script.write_text(cmake[start:cmake.index('message(STATUS "Firmware version')]
                          + 'file(WRITE "${OUT}" "${PROJECT_VER}")\n', encoding="utf-8")
        checkout = self.product / "checkout"
        checkout.mkdir()

        def git(*command):
            subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid", *command],
                           cwd=checkout, check=True, capture_output=True)

        def version(ota_id, mark="OFF"):
            out = self.product / "version.txt"
            subprocess.run(["cmake", f"-DOUT={out}", f"-DPM_VERSION_ROOT={checkout}", f"-DPM_BOARD_OTA_ID={ota_id}",
                            f"-DPM_BOARD_OTA_ID_LENGTH={len(ota_id)}", "-DPM_IMAGE_TAG=qc-", f"-DPM_MARK_DIRTY={mark}",
                            "-P", str(script)], check=True, capture_output=True)
            return out.read_text(encoding="utf-8")

        git("init", "-q")
        (checkout / "file").write_text("a", encoding="utf-8")
        git("add", "file")
        git("commit", "-qm", "one")
        git("tag", "v1.2.3")
        self.assertEqual(version("cube"), "cube@qc-v1.2.3")
        self.assertEqual(version("cube", "ON"), "cube@qc-v1.2.3-dirty")
        git("commit", "-qm", "two", "--allow-empty")
        (checkout / "file").write_text("b", encoding="utf-8")
        for mark in ("OFF", "ON"):
            cut = version("board_name_x", mark)
            self.assertEqual(len(cut), 31)
            self.assertRegex(cut, r"^board_name_x@qc-v1\.2\.3-1-\w*-dirty$")

    def test_every_build_names_its_roots_and_dirty_mark(self):
        # Both are CMake cache values: one left out would keep the last build's.
        def command(**kind):
            with mock.patch.object(pipeline, "find_idf_cmd", return_value=["idf.py"]), \
                    mock.patch.object(pipeline.subprocess, "run") as run, \
                    contextlib.redirect_stdout(io.StringIO()):
                run.return_value.returncode = 0
                pipeline.run_idf_build("open_board", "build_x", {"board": {"mcu": "esp32s3"}}, **kind)
            return run.call_args.args[0]

        self.assertIn("-DPM_EXTRA_ROOTS=", command())
        self.assertIn("-DPM_MARK_DIRTY=OFF", command())
        pipeline.set_extra_roots([self.product])
        self.assertIn(f"-DPM_EXTRA_ROOTS={self.product.resolve().as_posix()}", command())
        self.assertIn("-DPM_MARK_DIRTY=ON", command(mark_dirty=True))

    def test_the_paths_of_extra_roots_are_shortened_in_the_image(self):
        cmake = (ROOT_DIR / "CMakeLists.txt").read_text(encoding="utf-8")
        # The trailing slash keeps "/x/pm" from matching "/x/pm-other". ESP-IDF takes the property
        # between its include and project().
        option = 'idf_build_set_property(COMPILE_OPTIONS "-fmacro-prefix-map=${root}/=./" APPEND)'
        self.assertLess(cmake.index("/tools/cmake/project.cmake)"), cmake.index(option))
        self.assertLess(cmake.index(option), cmake.index("\nproject(pm-miner)"))


def _load_tool(relative_path):
    path = pathlib.Path(__file__).resolve().parents[1] / relative_path
    spec = importlib.util.spec_from_file_location(path.stem, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class FanCapConfigTests(unittest.TestCase):
    """Per-mode fan-speed caps."""

    REPO = pathlib.Path(__file__).resolve().parents[1]

    def board(self, name="pm_bitcube"):
        return yaml.safe_load((self.REPO / "boards" / f"{name}.yaml").read_text(encoding="utf-8"))

    def errors(self, config):
        return pipeline._validate_mining_modes(config)

    def test_bitcube_caps_quiet_at_2100_and_turbo_at_3300_rpm_holding_90_c(self):
        presets = {p["id"]: p for p in self.board()["mining_modes"]["presets"]}
        self.assertEqual((presets["quiet"]["max_fan_rpm"], presets["turbo"]["max_fan_rpm"]),
                         (2100, 3300))
        self.assertEqual({p["fan_target_c"] for p in presets.values()}, {90})
        source = pipeline._emit_mining_mode_tables(self.board(), {})
        self.assertIn(".max_fan_rpm = 2100,", source)
        self.assertIn(".fan_target_c = 90", source)
        self.assertIn(".fan_full_rpm = 4500", source)

    def test_smartspeed_stays_on_under_the_fan_tune(self):
        manifest = yaml.safe_load((self.REPO / "components/asic/a3197/manifest.yaml")
                                  .read_text(encoding="utf-8"))
        defaults = {p["name"]: p["default"] for p in manifest["drivers"]["a3197"]["driver_params"]}
        self.assertEqual(defaults["ss_ctrl"], 0x00001C2A)
        self.assertLessEqual(defaults["core_mask_difficulty"], 64)  # SmartSpeed needs a low one
        self.assertGreater(defaults["core_mask_difficulty"], 0)
        self.assertGreater(defaults["clock_tune_step_mhz"], 0)
        asic = self.board()["asic"][0]
        self.assertFalse({"ss_ctrl", "core_mask_difficulty", "clock_tune_step_mhz"} & set(asic))

    def test_bad_caps_are_refused(self):
        config = self.board()
        self.assertEqual(self.errors(config), [])
        quiet = config["mining_modes"]["presets"][0]
        del quiet["fan_target_c"]
        self.assertTrue(any("set together" in e for e in self.errors(config)))
        quiet["fan_target_c"] = 95  # the warning itself: the cap would never hold
        self.assertTrue(any("below" in e for e in self.errors(config)))
        quiet["fan_target_c"] = 85
        quiet["max_fan_rpm"] = "fast"
        self.assertTrue(any("max_fan_rpm must be a positive integer" in e
                            for e in self.errors(config)))
        quiet["max_fan_rpm"] = 2100
        config["thermal"]["fans"] = []
        self.assertTrue(any("needs a fan" in e for e in self.errors(config)))


class VoltageAutotuneConfigTests(unittest.TestCase):
    """Voltage autotune: the ASIC manifest's family block, the board override and the ceiling."""

    REPO = pathlib.Path(__file__).resolve().parents[1]

    def board(self, name):
        return yaml.safe_load((self.REPO / "boards" / f"{name}.yaml").read_text(encoding="utf-8"))

    def resolve(self, config):
        settings, errors = pipeline.resolve_voltage_autotune(config)
        self.assertEqual(errors, [])
        return settings

    def test_board_overrides_and_switch_off(self):
        config = self.board("pm_bitcube")
        config["voltage_autotune"] = {"max_voltage_mv": 350, "judge_s": 60}
        settings = self.resolve(config)
        self.assertEqual((settings["max_voltage_mv"], settings["judge_s"]), (350, 60))
        config["voltage_autotune"] = {"enabled": False}
        self.assertIsNone(self.resolve(config))

    def test_bad_overrides_fail_validation(self):
        cases = {
            "below a preset": ({"max_voltage_mv": 330}, "below the highest preset"),
            "above the regulator": ({"max_voltage_mv": 450}, "above the hash regulator"),
            "quality": ({"min_quality": 1.5}, "min_quality"),
            "unknown key": ({"step_mv": 2}, "unknown keys: step_mv"),
        }
        for label, (override, message) in cases.items():
            with self.subTest(case=label):
                config = self.board("pm_bitcube")
                config["voltage_autotune"] = override
                errors = pipeline.validate_board_config(config)
                self.assertTrue(any(message in err for err in errors), msg=errors)


def _load_run_tests():
    path = ROOT_DIR / "tools" / "run_tests.py"
    spec = importlib.util.spec_from_file_location("run_tests", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class RunTestsToolTests(unittest.TestCase):
    def test_strict_fails_a_skipped_tier(self):
        run_tests = _load_run_tests()

        def skipped(args):
            result = run_tests.Result("host")
            result.skip("no compiler")
            return result

        for argv, expected in ((["--tier", "host"], 0), (["--tier", "host", "--strict"], 1)):
            with mock.patch.dict(run_tests.TIERS, {"host": skipped}), \
                    mock.patch.object(sys, "argv", ["run_tests.py", *argv]), \
                    contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(run_tests.main(), expected, msg=str(argv))


if __name__ == "__main__":
    unittest.main(verbosity=2)
