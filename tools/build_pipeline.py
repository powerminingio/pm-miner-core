#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""
PM-Miner Build Pipeline

Reads component manifests and board YAML to generate:
  - board_config.h / board_config.cpp  (hardware configuration)
  - component_manifest.h               (task params, constants)
  - init_order.h                       (topological init sequence)
  - active_drivers.cmake               (sources of the board's active ASIC/VR drivers)
  - nvs_defaults.csv                   (build-time NVS seed values)

Usage:
  build_pipeline.py build bitaxe_gamma
  build_pipeline.py bitaxe_gamma
  build_pipeline.py generate --board boards/bitaxe_gamma.yaml --output components/core/generated
  build_pipeline.py list [--extra-root ../product]
  build_pipeline.py merge_bin --board boards/bitaxe_gamma.yaml [--build-dir build]
  build_pipeline.py merge_bin --board boards/bitaxe_gamma.yaml --without-nvs
  build_pipeline.py merge_bin --board boards/bitaxe_gamma.yaml [--build-dir build] [--output-file build/board.bin]
"""

import argparse
import csv
import glob
import io
import math
import os
import re
import subprocess
import sys
from pathlib import Path

import yaml


SCRIPT_DIR = Path(__file__).resolve().parent
PROJECT_ROOT = SCRIPT_DIR.parent
BOARD_CONFIG_HEADER_TEMPLATE = SCRIPT_DIR / 'templates' / 'board_config.h.in'


# =============================================================================
# Source Roots
# =============================================================================

# Directories laid over this repo with --extra-root. Each may hold boards/, components/
# and product.yaml. Build directories and the firmware version belong to the last root.
_EXTRA_ROOTS = []


def set_extra_roots(roots):
    """Set the run's extra source roots (paths, in order)."""
    global _ACTIVE_DRIVER_SPECS
    paths = [Path(root).resolve() for root in roots]
    for path in paths:
        if not path.is_dir():
            raise SystemExit(f"ERROR: --extra-root {path} is not a directory")
    _EXTRA_ROOTS[:] = paths
    _ACTIVE_DRIVER_SPECS = None


def source_roots():
    """Every source root, this repo first."""
    return [PROJECT_ROOT, *_EXTRA_ROOTS]


def component_dirs():
    """The components/ directory of every source root."""
    return [str(root / 'components') for root in source_roots()]


def board_files():
    """{board name: YAML path} over the source roots. A name in two roots is an error."""
    boards = {}
    for root in source_roots():
        for path in sorted((root / 'boards').glob('*.yaml')):
            if path.stem in boards:
                raise SystemExit(f"ERROR: board '{path.stem}' is in two source roots: "
                                 f"{boards[path.stem]} and {path}")
            boards[path.stem] = path
    return boards


def product_setting(key):
    """A product.yaml value, from the last source root that sets it; '' when none does."""
    value = ''
    for root in source_roots():
        path = root / 'product.yaml'
        if path.exists():
            value = (yaml.safe_load(path.read_text(encoding='utf-8')) or {}).get(key, value)
    return value


# =============================================================================
# Manifest Loading
# =============================================================================

def load_manifests(*components_dirs):
    """Parse every manifest.yaml under the given components/ directories.

    A component or driver name declared in two of them is an error: one would silently
    replace the other.
    """
    manifests = {}
    driver_origins = {}
    for components_dir in components_dirs:
        for name, data in _load_manifest_dir(components_dir).items():
            if name in manifests:
                raise SystemExit(f"ERROR: component '{name}' is declared twice: "
                                 f"{manifests[name]['_path']} and {data['_path']}")
            for driver in data.get('drivers') or {}:
                if driver in driver_origins:
                    raise SystemExit(f"ERROR: driver '{driver}' is declared twice: "
                                     f"{driver_origins[driver]} and {data['_path']}")
                driver_origins[driver] = data['_path']
            manifests[name] = data
    return manifests


def _load_manifest_dir(components_dir):
    """The manifests under one components/ directory, by component name."""
    manifests = {}
    pattern = os.path.join(components_dir, '**/manifest.yaml')
    for path in sorted(glob.glob(pattern, recursive=True)):
        with open(path, 'r') as f:
            data = yaml.safe_load(f)
        if not isinstance(data, dict):
            print(f"WARNING: Skipping malformed manifest (not a dict): {path}",
                  file=sys.stderr)
            continue
        comp = data.get('component')
        if not isinstance(comp, dict) or 'name' not in comp:
            print(f"WARNING: Skipping manifest without component.name: {path}",
                  file=sys.stderr)
            continue
        name = comp['name']
        data['_path'] = path
        data['_components_dir'] = str(components_dir)
        manifests[name] = data
    return manifests


def build_driver_spec_lookup(manifests):
    """Flatten driver manifests into platform -> spec mapping."""
    driver_specs = {}
    if not manifests:
        return driver_specs

    for manifest in manifests.values():
        for driver_name, driver_spec in manifest.get('drivers', {}).items():
            driver_specs[driver_name] = driver_spec

    return driver_specs


def manifest_values(manifests, key):
    """The entries of a top-level manifest list (dashboards, generators, ...) over all manifests."""
    return [entry for manifest in (manifests or {}).values() for entry in manifest.get(key) or []]


def provided_types(manifests):
    """The component types the manifests provide."""
    return {entry.get('type') for entry in manifest_values(manifests, 'provides')}


# Driver specs consulted by the platform predicates below. cmd_generate seeds this with the run's
# loaded manifests; anything that calls a predicate before then (unit tests, helper imports) gets
# the repo manifests lazily. No platform name is hardcoded here.
_ACTIVE_DRIVER_SPECS = None


def set_active_driver_specs(manifests):
    """Make the given manifests the source for the platform predicates."""
    global _ACTIVE_DRIVER_SPECS
    _ACTIVE_DRIVER_SPECS = build_driver_spec_lookup(manifests)


def get_active_driver_specs():
    """Return the active driver specs, loading the repo manifests if unseeded."""
    global _ACTIVE_DRIVER_SPECS
    if _ACTIVE_DRIVER_SPECS is None:
        _ACTIVE_DRIVER_SPECS = build_driver_spec_lookup(load_manifests(*component_dirs()))
    return _ACTIVE_DRIVER_SPECS


def driver_trait(platform, key, default=None):
    """Return a declarative capability key from a driver's manifest spec."""
    if not isinstance(platform, str):
        return default
    spec = get_active_driver_specs().get(platform)
    if not isinstance(spec, dict):
        return default
    return spec.get(key, default)


# ---- driver_params: board-yaml fields owned by exactly one driver (S10b) ----
# Manifest schema (drivers.<name>.driver_params, a list):
#   - name:    board yaml key
#     field:   generated struct member (defaults to name)
#     type:    u32 | f32 | enum
#     default: int (u32), number (f32) or token (enum), used when the key is absent
#     min/max: optional inclusive bounds (u32, f32), checked only when the key is present
#     above:   f32 only: optional exclusive lower bound (e.g. 0 for "greater than zero")
#     at_most: f32 only: name of another f32 param of the same driver this one may not exceed
#     values:  token -> int map for enum; alias tokens map to the same int,
#              and a bare int is accepted when it is one of the mapped values
#     storage: C type of the struct member (default uint32_t / float / uint8_t for enum)
# The values land in generated/driver_params.h, keyed by instance name; only
# the owning driver's factory reads its block.

def driver_params_schema(spec):
    """Return the driver_params list from a driver spec (empty when absent)."""
    params = spec.get('driver_params') if isinstance(spec, dict) else None
    return params if isinstance(params, list) else []


def parse_driver_param_value(param, raw):
    """Parse one board-yaml value against its schema entry; None when invalid."""
    ptype = param.get('type')
    if ptype == 'u32':
        if raw is None:
            # An absent key takes the default verbatim; min/max only judge
            # values a board actually wrote.
            return param.get('default', 0)
        if isinstance(raw, bool) or not isinstance(raw, int) or raw < 0:
            return None
        if 'min' in param and raw < param['min']:
            return None
        if 'max' in param and raw > param['max']:
            return None
        return raw
    if ptype == 'f32':
        if raw is None:
            return float(param.get('default', 0.0))
        if isinstance(raw, bool) or not isinstance(raw, (int, float)):
            return None
        value = float(raw)
        if not math.isfinite(value):
            return None
        if 'min' in param and value < param['min']:
            return None
        if 'max' in param and value > param['max']:
            return None
        if 'above' in param and value <= param['above']:
            return None
        return value
    if ptype == 'enum':
        values = param.get('values', {})
        if raw is None:
            raw = param.get('default')
        if isinstance(raw, int) and not isinstance(raw, bool):
            return raw if raw in values.values() else None
        if isinstance(raw, str):
            return values.get(raw.strip().lower())
        return None
    return None


def driver_param_expectation(param):
    """The 'must be ...' clause for a validation error on this entry."""
    if param.get('type') == 'u32':
        if 'min' in param and 'max' in param:
            return f"must be an integer in {param['min']}..{param['max']}"
        if param.get('min', 0) >= 1:
            return "must be a positive integer"
        return "must be a non-negative integer"
    if param.get('type') == 'f32':
        clauses = []
        if 'above' in param:
            clauses.append(f"greater than {param['above']}")
        if 'min' in param:
            clauses.append(f"at least {param['min']}")
        if 'max' in param:
            clauses.append(f"at most {param['max']}")
        return "must be a finite number" + (" " + " and ".join(clauses) if clauses else "")
    tokens = sorted(str(t) for t in param.get('values', {}))
    return "must be one of " + ", ".join(tokens)


def validate_driver_params(entry, context, specs=None):
    """Validate the fields a platform's driver_params schema declares."""
    errors = []
    if specs is None:
        specs = get_active_driver_specs()
    spec = specs.get(entry.get('platform'), {})
    schema = driver_params_schema(spec)
    for param in schema:
        key = param.get('name')
        if not isinstance(key, str) or key not in entry:
            continue
        if parse_driver_param_value(param, entry.get(key)) is None:
            errors.append(f"{context}: {key} {driver_param_expectation(param)}")
    # Cross-field rule: an f32 param may name another it must not exceed. Absent
    # keys take their defaults, so a board can only break it by writing one.
    by_name = {param.get('name'): param for param in schema}
    for param in schema:
        limit_name = param.get('at_most')
        limit = by_name.get(limit_name)
        if limit is None:
            continue
        key = param.get('name')
        if key not in entry and limit_name not in entry:
            continue
        value = parse_driver_param_value(param, entry.get(key))
        limit_value = parse_driver_param_value(limit, entry.get(limit_name))
        if value is not None and limit_value is not None and value > limit_value:
            errors.append(f"{context}: {key} must be <= {limit_name}")
    return errors


def validate_burn_in_params(entry, context, specs=None):
    """An entry's burn_in block: driver params the burn-in image uses instead of the entry's own."""
    if 'burn_in' not in entry:
        return []
    block = entry.get('burn_in')
    if not isinstance(block, dict) or not block:
        return [f"{context}: burn_in must be a mapping of driver params"]
    if specs is None:
        specs = get_active_driver_specs()
    platform = entry.get('platform')
    names = {param.get('name') for param in driver_params_schema(specs.get(platform, {}))}
    errors = [f"{context}.burn_in: {key} is not a driver param of {platform}"
              for key in block if key not in names]
    return errors + validate_driver_params(dict(block, platform=platform), f"{context}.burn_in", specs)


def apply_burn_in_params(config):
    """The board as its burn-in image is built: each ASIC entry's burn_in block over its params."""
    asics = []
    for asic in config.get('asic', []) or []:
        entry = {key: value for key, value in asic.items() if key != 'burn_in'}
        entry.update(asic.get('burn_in') or {})
        asics.append(entry)
    return dict(config, asic=asics) if 'asic' in config else config


def validate_manifest(data, path):
    """Validate a single manifest against the expected schema."""
    errors = []
    comp = data.get('component')
    if not comp:
        errors.append(f"{path}: missing 'component' section")
        return errors
    if 'name' not in comp:
        errors.append(f"{path}: component.name is required")
    if 'namespace' not in comp:
        errors.append(f"{path}: component.namespace is required")

    for driver_name, driver in data.get('drivers', {}).items():
        if 'sources' not in driver:
            errors.append(f"{path}: drivers.{driver_name}.sources is required")
        # Physical-UI inputs are created by the boot or its product module, outside the
        # component init loop, so they take no part in the init order.
        if 'init_phase' not in driver and driver.get('config_struct') != 'PhysicalUiInputConfig':
            errors.append(f"{path}: drivers.{driver_name}.init_phase is required")

        if driver.get('config_struct') == 'PhysicalUiInputConfig':
            if driver.get('input_kind') not in PHYSICAL_UI_INPUT_KINDS:
                errors.append(
                    f"{path}: drivers.{driver_name}.input_kind must be one of "
                    f"{list(PHYSICAL_UI_INPUT_KINDS)}"
                )
            if 'fixed_i2c_address' in driver:
                fixed_i2c_address = driver.get('fixed_i2c_address')
                if (
                    isinstance(fixed_i2c_address, bool)
                    or not isinstance(fixed_i2c_address, int)
                    or fixed_i2c_address < 0x08
                    or fixed_i2c_address > 0x77
                ):
                    errors.append(
                        f"{path}: drivers.{driver_name}.fixed_i2c_address must be "
                        "a 7-bit I2C address in range [0x08, 0x77]"
                    )
            board_fields = driver.get('board_fields', [])
            if not isinstance(board_fields, list) or not all(
                isinstance(field, str) and field.strip() != '' for field in board_fields
            ):
                errors.append(
                    f"{path}: drivers.{driver_name}.board_fields must be "
                    "a list of non-empty strings"
                )

        if 'driver_params' in driver:
            params = driver.get('driver_params')
            if not isinstance(params, list):
                errors.append(
                    f"{path}: drivers.{driver_name}.driver_params must be a list"
                )
                params = []
            for pi, param in enumerate(params):
                p_ctx = f"{path}: drivers.{driver_name}.driver_params[{pi}]"
                if not isinstance(param, dict):
                    errors.append(f"{p_ctx} must be a mapping")
                    continue
                if not isinstance(param.get('name'), str) or param['name'].strip() == '':
                    errors.append(f"{p_ctx}.name must be a non-empty string")
                ptype = param.get('type')
                if ptype not in ('u32', 'f32', 'enum'):
                    errors.append(f"{p_ctx}.type must be 'u32', 'f32' or 'enum'")
                if ptype == 'f32':
                    for number_key in ('default', 'min', 'max', 'above'):
                        if number_key in param and (
                                isinstance(param[number_key], bool)
                                or not isinstance(param[number_key], (int, float))):
                            errors.append(f"{p_ctx}.{number_key} must be a number")
                    if 'at_most' in param and not isinstance(param['at_most'], str):
                        errors.append(f"{p_ctx}.at_most must name another param")
                if ptype == 'enum':
                    values = param.get('values')
                    if (not isinstance(values, dict) or not values or
                            not all(isinstance(k, str) and isinstance(v, int)
                                    and not isinstance(v, bool)
                                    for k, v in values.items())):
                        errors.append(f"{p_ctx}.values must map tokens to integers")
                    elif (param.get('default') is not None
                          and param.get('default') not in values):
                        errors.append(f"{p_ctx}.default must be one of its values")
                for bound in ('min', 'max'):
                    if ptype != 'f32' and bound in param and (
                            isinstance(param[bound], bool) or not isinstance(param[bound], int)):
                        errors.append(f"{p_ctx}.{bound} must be an integer")

        # ASIC drivers must declare voltage/frequency ranges
        if driver.get('config_struct') == 'AsicConfig':
            for range_field in ('frequency_range', 'voltage_range'):
                if range_field not in driver:
                    errors.append(f"{path}: drivers.{driver_name}.{range_field} is required")
                elif not isinstance(driver[range_field], list) or len(driver[range_field]) != 2:
                    errors.append(
                        f"{path}: drivers.{driver_name}.{range_field} must have exactly 2 values"
                    )
            for baud_field in ('startup_baud', 'work_baud'):
                if baud_field not in driver:
                    errors.append(f"{path}: drivers.{driver_name}.{baud_field} is required")
            if (
                'periodic_reset_required' in driver
                and not isinstance(driver['periodic_reset_required'], bool)
            ):
                errors.append(
                    f"{path}: drivers.{driver_name}.periodic_reset_required must be a boolean"
                )
            if (
                'no_work_hash_gate' in driver
                and not isinstance(driver['no_work_hash_gate'], bool)
            ):
                errors.append(
                    f"{path}: drivers.{driver_name}.no_work_hash_gate must be a boolean"
                )
            if 'periodic_reset_interval_ms' in driver:
                interval = driver['periodic_reset_interval_ms']
                if isinstance(interval, bool) or not isinstance(interval, int) or interval < 0:
                    errors.append(
                        f"{path}: drivers.{driver_name}.periodic_reset_interval_ms "
                        f"must be a non-negative integer"
                    )
                elif driver.get('periodic_reset_required', False) and interval == 0:
                    errors.append(
                        f"{path}: drivers.{driver_name}.periodic_reset_interval_ms "
                        f"must be > 0 when periodic_reset_required is true"
                    )
            if 'work_rotation_interval_ms' in driver:
                rotation = driver['work_rotation_interval_ms']
                if isinstance(rotation, bool) or not isinstance(rotation, int) or rotation < 0:
                    errors.append(
                        f"{path}: drivers.{driver_name}.work_rotation_interval_ms "
                        f"must be a non-negative integer"
                    )

        # Display drivers declare their bus and framebuffer format so generic code never keys on
        # chip names.
        if driver.get('config_struct') == 'DisplayConfig':
            if 'bus' in driver and driver.get('bus') not in ('spi', 'i2c'):
                errors.append(
                    f"{path}: drivers.{driver_name}.bus must be 'spi' or 'i2c'"
                )
            if ('framebuffer_format' in driver
                    and driver.get('framebuffer_format') not in ('rgb565_be', 'mono')):
                errors.append(
                    f"{path}: drivers.{driver_name}.framebuffer_format "
                    f"must be 'rgb565_be' or 'mono'"
                )
            if 'i80_capable' in driver and not isinstance(driver['i80_capable'], bool):
                errors.append(
                    f"{path}: drivers.{driver_name}.i80_capable must be a boolean"
                )
            resolution = driver.get('default_resolution')
            if resolution is not None and not (
                    isinstance(resolution, list) and len(resolution) == 2
                    and all(isinstance(v, int) and not isinstance(v, bool) and v > 0
                            for v in resolution)):
                errors.append(
                    f"{path}: drivers.{driver_name}.default_resolution must be "
                    f"[width, height] in positive pixels"
                )

        # VR drivers can define either:
        # - `limits_source: driver` (default): manifest declares silicon limits
        # - `limits_source: board`: board YAML owns operating limits
        if driver.get('config_struct') == 'VRConfig':
            limits_source = driver.get('limits_source', 'driver')
            if limits_source not in ('driver', 'board'):
                errors.append(
                    f"{path}: drivers.{driver_name}.limits_source must be 'driver' or 'board'"
                )
            if driver.get('voltage_interface', 'programmable') not in ('programmable', 'none'):
                errors.append(
                    f"{path}: drivers.{driver_name}.voltage_interface "
                    f"must be 'programmable' or 'none'"
                )
            if driver.get('power_good', 'optional') not in ('optional', 'unsupported'):
                errors.append(
                    f"{path}: drivers.{driver_name}.power_good "
                    f"must be 'optional' or 'unsupported'"
                )
            if 'fixed_i2c_address' in driver:
                fixed_i2c_address = driver.get('fixed_i2c_address')
                if (
                    isinstance(fixed_i2c_address, bool)
                    or not isinstance(fixed_i2c_address, int)
                    or fixed_i2c_address < 0x08
                    or fixed_i2c_address > 0x77
                ):
                    errors.append(
                        f"{path}: drivers.{driver_name}.fixed_i2c_address must be "
                        "a 7-bit I2C address in range [0x08, 0x77]"
                    )
            if 'board_fields' in driver:
                board_fields = driver.get('board_fields')
                if not isinstance(board_fields, list) or not all(
                    isinstance(field, str) and field.strip() != '' for field in board_fields
                ):
                    errors.append(
                        f"{path}: drivers.{driver_name}.board_fields must be "
                        "a list of non-empty strings"
                    )
            if limits_source == 'driver':
                if 'voltage_ranges' not in driver:
                    errors.append(f"{path}: drivers.{driver_name}.voltage_ranges is required")
                elif not isinstance(driver['voltage_ranges'], list) or len(driver['voltage_ranges']) < 1:
                    errors.append(
                        f"{path}: drivers.{driver_name}.voltage_ranges must have at least one range"
                    )
                else:
                    for ridx, vr_range in enumerate(driver['voltage_ranges']):
                        if not isinstance(vr_range, list) or len(vr_range) != 2:
                            errors.append(
                                f"{path}: drivers.{driver_name}.voltage_ranges[{ridx}] "
                                f"must have exactly 2 values"
                            )
                if 'max_current' not in driver:
                    errors.append(f"{path}: drivers.{driver_name}.max_current is required")

    for idx, task in enumerate(data.get('resources', {}).get('tasks', [])):
        for field in ('name', 'priority', 'stack_size'):
            if field not in task:
                errors.append(f"{path}: resources.tasks[{idx}].{field} is required")

    return errors


# =============================================================================
# Board YAML Loading & Validation
# =============================================================================

REQUIRED_TOP_LEVEL = ['board']
REQUIRED_BOARD_FIELDS = ['name', 'mcu', 'variant']
# Short board identity token embedded in esp_app_desc_t.version as
# "<ota_id>@<git-describe>" so OTA images are board-locked.  esp_app_desc_t.version
# is char[32] (31 usable chars) and ESP-IDF *silently truncates* an over-long
# PROJECT_VER, so the token is length-capped here and the board part is placed
# first in PROJECT_VER (see CMakeLists.txt) — truncation can then only ever eat
# git characters, never the safety token.
BOARD_OTA_ID_MAX_LENGTH = 16
BOARD_OTA_ID_PATTERN = re.compile(r'^[a-z0-9_]{1,16}$')
# board.public_name: the identity people and LAN software see (API "board", mDNS TXT "board").
BOARD_PUBLIC_NAME_PATTERN = re.compile(r'^[a-z0-9_]{1,31}$')
# Provisioning SoftAP SSID / BLE setup name is "<prefix>-XXXXXX" (last 3 STA MAC bytes).
# 12 + '-' + 6 = 19 characters, the most the BLE setup name buffer (20 bytes) holds.
WIFI_AP_SSID_PREFIX_DEFAULT = 'PMMiner'
WIFI_AP_SSID_PREFIX_PATTERN = re.compile(r'^[A-Za-z0-9]{1,12}$')
REQUIRED_I2C_BUS_FIELDS = ['id', 'sda', 'scl', 'frequency']
REQUIRED_UART_BUS_FIELDS = ['id', 'tx', 'rx', 'baud_rate']
REQUIRED_POWER_DOMAIN_FIELDS = [
    'platform',
    'name',
    'i2c_bus',
    'i2c_address',
    'requested_voltage_mv',
    'requested_current_ma',
]
REQUIRED_ASIC_FIELDS = ['platform', 'name', 'uart_bus',
                         'chip_count', 'default_frequency',
                         'default_voltage']
VALID_ASIC_POWER_TOPOLOGIES = ('series', 'parallel')
REQUIRED_VR_FIELDS = ['platform', 'name']
REQUIRED_VR_ADJUSTABLE_FIELDS = ['i2c_bus', 'voltage_range', 'current_limit']
REQUIRED_VR_DUMB_FIELDS = ['enable_pin']
REQUIRED_TEMP_SENSOR_FIELDS = ['platform', 'name', 'zone', 'i2c_bus', 'i2c_address']
REQUIRED_ZONE_THRESHOLD_FIELDS = ['zone', 'warning_temp', 'critical_temp', 'shutdown_temp']
REQUIRED_FAN_FIELDS = ['platform', 'name']
REQUIRED_FAN_I2C_FIELDS = ['i2c_bus', 'i2c_address']
REQUIRED_FAN_PWM_FIELDS = ['pwm_pin']
THERMAL_PID_NUMERIC_FIELDS = ['target_temp', 'kp', 'ki', 'kd']
REQUIRED_POOL_FIELDS = ['url', 'username', 'password']
REQUIRED_WEB_UI_FIELDS = ['platform']
REQUIRED_PHYSICAL_UI_FIELDS = ['platform']
VR_ROLE_HASH_ENGINE = 'hash_engine'
VR_ROLE_AUXILIARY = 'auxiliary'
VALID_VR_ROLE_KEYS = (VR_ROLE_HASH_ENGINE, VR_ROLE_AUXILIARY)
# Physical-UI input drivers declare `input_kind` in their manifest; the
# platform's other required fields are its manifest `board_fields`.
PHYSICAL_UI_INPUT_KIND_BUTTON = 'button'
PHYSICAL_UI_INPUT_KIND_TOUCH = 'touch'
PHYSICAL_UI_INPUT_KINDS = (PHYSICAL_UI_INPUT_KIND_BUTTON, PHYSICAL_UI_INPUT_KIND_TOUCH)
REQUIRED_PHYSICAL_UI_INPUT_FIELDS = ['platform', 'name']
PHYSICAL_UI_INPUT_ACTION_NONE = 'None'
PHYSICAL_UI_INPUT_ACTION_FACTORY_RESET = 'FactoryReset'
PHYSICAL_UI_INPUT_ACTION_NEXT_SCREEN = 'NextScreen'
PHYSICAL_UI_INPUT_ACTION_PREVIOUS_SCREEN = 'PreviousScreen'
PHYSICAL_UI_INPUT_ACTION_WIFI_SETUP = 'WifiSetup'
PHYSICAL_UI_SPLASH_MODE_NONE = 'none'
PHYSICAL_UI_SPLASH_MODE_STATIC = 'static'
PHYSICAL_UI_SPLASH_MODE_ANIMATION = 'animation'
PHYSICAL_UI_THEME_DARK = 'dark'
PHYSICAL_UI_THEME_LIGHT = 'light'
PHYSICAL_UI_CLOCK_STYLE_DIGITAL = 'digital'
PHYSICAL_UI_CLOCK_STYLE_ANALOG = 'analog'
DISPLAY_GAMMA_MIN_TENTHS = 10
DISPLAY_GAMMA_MAX_TENTHS = 30
DISPLAY_GAMMA_DEFAULT_TENTHS = 22
DISPLAY_GAMMA_STEP_TENTHS = 1
DISPLAY_COLOR_TEMP_MIN_KELVIN = 3000
DISPLAY_COLOR_TEMP_MAX_KELVIN = 10000
DISPLAY_COLOR_TEMP_DEFAULT_KELVIN = 6500
DISPLAY_COLOR_TEMP_STEP_KELVIN = 100
# Matches PMGateway::kDisplayBacklightMinPercent: a fully dark screen looks dead.
DISPLAY_BACKLIGHT_MIN_PERCENT = 10
DISPLAY_BACKLIGHT_MAX_PERCENT = 100
DISPLAY_BACKLIGHT_DEFAULT_PERCENT = 100
REQUIRED_DISPLAY_FIELDS = ['platform', 'name']
REQUIRED_DISPLAY_I2C_FIELDS = ['i2c_bus', 'i2c_address']
REQUIRED_DISPLAY_ST7789_SPI_FIELDS = ['spi_host', 'mosi_pin', 'sclk_pin', 'dc_pin', 'cs_pin']
REQUIRED_DISPLAY_ST7789_I80_FIELDS = ['dc_pin', 'cs_pin', 'wr_pin', 'data_pins']
REQUIRED_PIXEL_LED_FIELDS = ['platform', 'name', 'data_pin', 'led_count', 'mapping']
REQUIRED_PIXEL_LED_MAPPING_FIELDS = ['leds', 'source', 'type']
PIXEL_LED_MAPPING_SOURCE_WIFI_CONNECTED = 'wifi_connected'
PIXEL_LED_MAPPING_SOURCE_POOL_CONNECTED = 'pool_connected'
PIXEL_LED_MAPPING_SOURCE_MINING_RUNNING = 'mining_running'
PIXEL_LED_MAPPING_SOURCE_PROVISIONING = 'provisioning'
PIXEL_LED_MAPPING_SOURCE_TEMPERATURE = 'temperature'
PIXEL_LED_MAPPING_SOURCE_AVG_TEMPERATURE = 'avg_temperature'
PIXEL_LED_MAPPING_SOURCE_FAN_SPEED = 'fan_speed'
PIXEL_LED_MAPPING_SOURCE_ALERT_ACTIVE = 'alert_active'
VALID_PIXEL_LED_MAPPING_SOURCES = (
    PIXEL_LED_MAPPING_SOURCE_WIFI_CONNECTED,
    PIXEL_LED_MAPPING_SOURCE_POOL_CONNECTED,
    PIXEL_LED_MAPPING_SOURCE_MINING_RUNNING,
    PIXEL_LED_MAPPING_SOURCE_PROVISIONING,
    PIXEL_LED_MAPPING_SOURCE_TEMPERATURE,
    PIXEL_LED_MAPPING_SOURCE_AVG_TEMPERATURE,
    PIXEL_LED_MAPPING_SOURCE_FAN_SPEED,
    PIXEL_LED_MAPPING_SOURCE_ALERT_ACTIVE,
)
PIXEL_LED_MAPPING_TYPE_BOOL = 'bool'
PIXEL_LED_MAPPING_TYPE_THRESHOLD = 'threshold'
PIXEL_LED_MAPPING_TYPE_FIXED = 'fixed'
VALID_PIXEL_LED_MAPPING_TYPES = (
    PIXEL_LED_MAPPING_TYPE_BOOL,
    PIXEL_LED_MAPPING_TYPE_THRESHOLD,
    PIXEL_LED_MAPPING_TYPE_FIXED,
)
DEFAULT_PIXEL_LED_MAX_COUNT = 64
PIXEL_LED_LAYOUT_LINEAR = 'linear'
PIXEL_LED_LAYOUT_CORNERS_4 = 'corners_4'
VALID_PIXEL_LED_LAYOUTS = (
    PIXEL_LED_LAYOUT_LINEAR,
    PIXEL_LED_LAYOUT_CORNERS_4,
)
I2C_ADDRESS_MIN = 0x08
I2C_ADDRESS_MAX = 0x77
TCP_PORT_MIN = 1
TCP_PORT_MAX = 65535


def validate_fields(obj, required, context):
    """Validate that all required fields are present."""
    errors = []
    for field in required:
        if field not in obj:
            errors.append(f"{context}: missing required field '{field}'")
    return errors


def validate_i2c_address(value, context):
    """Validate a 7-bit I2C address value."""
    errors = []
    if isinstance(value, bool) or not isinstance(value, int):
        errors.append(f"{context}: must be an integer in range 0x08..0x77")
        return errors

    if value < I2C_ADDRESS_MIN or value > I2C_ADDRESS_MAX:
        errors.append(
            f"{context}: {hex(value)} outside allowed 7-bit range 0x08..0x77"
        )

    return errors


def is_gpio_only_vr_platform(platform):
    """Return true if VR platform has no direct programmable voltage interface."""
    return driver_trait(platform, 'voltage_interface', 'programmable') == 'none'


def physical_ui_input_kind(platform):
    """Return the manifest input_kind ('button' / 'touch') of a physical-UI input platform."""
    return driver_trait(platform, 'input_kind')


def is_touch_input_platform(platform):
    """Return true if the physical-UI input platform is a touch controller."""
    return physical_ui_input_kind(platform) == PHYSICAL_UI_INPUT_KIND_TOUCH


def physical_ui_input_default_i2c_address(platform):
    """Return the manifest's fixed I2C address of an input platform, or 0 when it has none."""
    address = driver_trait(platform, 'fixed_i2c_address')
    if isinstance(address, bool) or not isinstance(address, int):
        return 0
    return address


def is_spi_display_platform(platform):
    """Return true if display platform is SPI-connected."""
    return driver_trait(platform, 'bus') == 'spi'


def is_i80_display_platform(platform):
    """Return true if display platform supports Intel 8080 i80 bus."""
    return driver_trait(platform, 'i80_capable', False) is True


def board_has_rgb565_display(board_config):
    """Return true if board configures an RGB565 color TFT display."""
    for display in board_config.get('display', []):
        platform = display.get('platform')
        if driver_trait(platform, 'framebuffer_format') == 'rgb565_be':
            return True
    return False


def resolve_display_backlight_default_percent(board_config):
    """Return first configured display backlight default, or None when unsupported."""
    for display in board_config.get('display', []):
        if not isinstance(display, dict):
            continue
        if display.get('backlight_pin', 'GPIO_NUM_NC') == 'GPIO_NUM_NC':
            continue
        default_percent = normalize_display_backlight_default_percent(
            display.get('backlight_default', DISPLAY_BACKLIGHT_DEFAULT_PERCENT)
        )
        if default_percent is not None:
            return default_percent
    return None


def parse_display_interface(value, default='spi'):
    """Normalize display interface value to 'spi' or 'i80'."""
    if isinstance(value, str):
        normalized = value.strip().lower()
        if normalized in ('spi', 'i80'):
            return normalized
    return default


def display_default_resolution(platform):
    """(width, height) a display platform's manifest declares, else 128 x 64."""
    resolution = driver_trait(platform, 'default_resolution')
    if (isinstance(resolution, list) and len(resolution) == 2
            and all(isinstance(v, int) and not isinstance(v, bool) and v > 0
                    for v in resolution)):
        return resolution[0], resolution[1]
    return 128, 64


def resolve_pixel_led_max_count(manifests, platform):
    """Resolve max LED count for a pixel LED platform from driver manifest."""
    if not isinstance(platform, str):
        return DEFAULT_PIXEL_LED_MAX_COUNT

    # Look the platform up across every manifest: stopping at the first one would
    # miss the driver's own max_led_count.
    driver_spec = build_driver_spec_lookup(manifests).get(platform)
    if not isinstance(driver_spec, dict):
        return DEFAULT_PIXEL_LED_MAX_COUNT
    return _pixel_led_max_count_or_default(
        driver_spec.get('max_led_count', DEFAULT_PIXEL_LED_MAX_COUNT))


def _pixel_led_max_count_or_default(max_count):
    """Return a manifest max_led_count, or the default when it is not a positive int."""
    if isinstance(max_count, bool) or not isinstance(max_count, int) or max_count <= 0:
        return DEFAULT_PIXEL_LED_MAX_COUNT
    return max_count


def resolve_pixel_led_string_capacity(config):
    """LEDs one string buffer holds: the largest max_led_count of the board's LED drivers.

    Read through driver_trait (the active manifests). A board without LED strings
    keeps the default, so the shared animation buffers stay a valid size.
    """
    capacity = 0
    for led in config.get('pixel_led', []):
        if isinstance(led, dict) and isinstance(led.get('platform'), str):
            capacity = max(capacity, _pixel_led_max_count_or_default(
                driver_trait(led['platform'], 'max_led_count', DEFAULT_PIXEL_LED_MAX_COUNT)))
    return capacity if capacity > 0 else DEFAULT_PIXEL_LED_MAX_COUNT


def validate_grb_color(value, context):
    """Validate a GRB color list with exactly three byte values."""
    errors = []
    if not isinstance(value, list) or len(value) != 3:
        errors.append(f"{context}: must be a list of exactly 3 integers in range 0..255")
        return errors

    for idx, channel in enumerate(value):
        if isinstance(channel, bool) or not isinstance(channel, int):
            errors.append(f"{context}[{idx}]: must be an integer in range 0..255")
            continue
        if channel < 0 or channel > 255:
            errors.append(f"{context}[{idx}]: value {channel} outside range 0..255")

    return errors


def validate_rgb_color(value, context):
    """Validate an RGB color list with exactly three byte values."""
    return validate_grb_color(value, context)


def resolve_pixel_led_user_defaults(board_config):
    """Resolve shipped pixel LED user defaults from the first pixel_led entry."""
    pixel_leds = board_config.get('pixel_led', [])
    if not isinstance(pixel_leds, list) or len(pixel_leds) == 0:
        return None

    defaults = pixel_leds[0].get('defaults', {})
    if not isinstance(defaults, dict):
        defaults = {}

    color_rgb = defaults.get('color_rgb', [255, 0, 0])
    if not isinstance(color_rgb, list) or len(color_rgb) != 3:
        color_rgb = [255, 0, 0]

    brightness = parse_u32(defaults.get('brightness', 100), 100)
    if brightness > 100:
        brightness = 100

    enabled = parse_bool(defaults.get('enabled', True), True)

    return {
        'color_rgb': [
            int(color_rgb[0]),
            int(color_rgb[1]),
            int(color_rgb[2]),
        ],
        'brightness': brightness,
        'enabled': enabled,
    }


def parse_pixel_led_led_range(value, led_count, context):
    """Parse pixel LED target selector into inclusive start/end indices."""
    errors = []
    if isinstance(value, str) and value.strip().lower() == 'all':
        if led_count <= 0:
            errors.append(f"{context}: cannot target all LEDs when led_count is invalid")
            return None, None, errors
        return 0, led_count - 1, errors

    if isinstance(value, int) and not isinstance(value, bool):
        if value < 0 or value >= led_count:
            errors.append(
                f"{context}: LED index {value} outside range 0..{led_count - 1}"
            )
            return None, None, errors
        return value, value, errors

    if isinstance(value, list) and len(value) == 2:
        start = value[0]
        end = value[1]
        if (
            isinstance(start, bool)
            or not isinstance(start, int)
            or isinstance(end, bool)
            or not isinstance(end, int)
        ):
            errors.append(f"{context}: LED range must contain two integer indices")
            return None, None, errors
        if start < 0 or end < 0 or start >= led_count or end >= led_count:
            errors.append(
                f"{context}: LED range [{start}, {end}] outside range 0..{led_count - 1}"
            )
            return None, None, errors
        if start > end:
            errors.append(f"{context}: LED range start {start} must be <= end {end}")
            return None, None, errors
        return start, end, errors

    errors.append(f"{context}: must be an integer index, inclusive range [start, end], or 'all'")
    return None, None, errors


def normalize_pixel_led_mapping_source(value):
    """Normalize pixel LED mapping source token."""
    if not isinstance(value, str):
        return None
    normalized = value.strip().lower()
    if normalized in VALID_PIXEL_LED_MAPPING_SOURCES:
        return normalized
    return None


def normalize_pixel_led_mapping_type(value):
    """Normalize pixel LED mapping type token."""
    if not isinstance(value, str):
        return None
    normalized = value.strip().lower()
    if normalized in VALID_PIXEL_LED_MAPPING_TYPES:
        return normalized
    return None


def normalize_pixel_led_layout(value):
    """Normalize pixel LED layout token."""
    if value is None:
        return PIXEL_LED_LAYOUT_LINEAR
    if not isinstance(value, str):
        return None
    normalized = value.strip().lower()
    if normalized in VALID_PIXEL_LED_LAYOUTS:
        return normalized
    return None


def parse_pixel_led_layout_cpp(value):
    """Convert pixel LED layout token to BoardConfig enum literal."""
    normalized = normalize_pixel_led_layout(value)
    if normalized == PIXEL_LED_LAYOUT_CORNERS_4:
        return 'PixelLedLayout::Corners4'
    return 'PixelLedLayout::Linear'


def parse_pixel_led_mapping_source_cpp(value):
    """Convert pixel LED mapping source token to BoardConfig enum literal."""
    normalized = normalize_pixel_led_mapping_source(value)
    if normalized == PIXEL_LED_MAPPING_SOURCE_WIFI_CONNECTED:
        return 'PixelLedMappingSource::WifiConnected'
    if normalized == PIXEL_LED_MAPPING_SOURCE_POOL_CONNECTED:
        return 'PixelLedMappingSource::PoolConnected'
    if normalized == PIXEL_LED_MAPPING_SOURCE_MINING_RUNNING:
        return 'PixelLedMappingSource::MiningRunning'
    if normalized == PIXEL_LED_MAPPING_SOURCE_PROVISIONING:
        return 'PixelLedMappingSource::Provisioning'
    if normalized == PIXEL_LED_MAPPING_SOURCE_TEMPERATURE:
        return 'PixelLedMappingSource::Temperature'
    if normalized == PIXEL_LED_MAPPING_SOURCE_AVG_TEMPERATURE:
        return 'PixelLedMappingSource::AvgTemperature'
    if normalized == PIXEL_LED_MAPPING_SOURCE_FAN_SPEED:
        return 'PixelLedMappingSource::FanSpeed'
    if normalized == PIXEL_LED_MAPPING_SOURCE_ALERT_ACTIVE:
        return 'PixelLedMappingSource::AlertActive'
    return 'PixelLedMappingSource::WifiConnected'


def parse_pixel_led_mapping_type_cpp(value):
    """Convert pixel LED mapping type token to BoardConfig enum literal."""
    normalized = normalize_pixel_led_mapping_type(value)
    if normalized == PIXEL_LED_MAPPING_TYPE_BOOL:
        return 'PixelLedMappingType::Bool'
    if normalized == PIXEL_LED_MAPPING_TYPE_THRESHOLD:
        return 'PixelLedMappingType::Threshold'
    if normalized == PIXEL_LED_MAPPING_TYPE_FIXED:
        return 'PixelLedMappingType::Fixed'
    return 'PixelLedMappingType::Bool'


def validate_spi_host(value, context):
    """Validate supported SPI host identifiers for display devices."""
    errors = []
    if isinstance(value, bool):
        errors.append(f"{context}: must be SPI2_HOST, SPI3_HOST, 2 or 3")
        return errors
    if isinstance(value, int):
        if value in (2, 3):
            return errors
        errors.append(f"{context}: integer value {value} is invalid (allowed: 2 or 3)")
        return errors
    if isinstance(value, str):
        host = value.strip().upper()
        if host in ('SPI2_HOST', 'SPI3_HOST', 'SPI2', 'SPI3', '2', '3'):
            return errors
        errors.append(
            f"{context}: string value '{value}' is invalid "
            "(allowed: SPI2_HOST, SPI3_HOST, SPI2, SPI3, 2, 3)"
        )
        return errors
    errors.append(f"{context}: must be SPI2_HOST, SPI3_HOST, 2 or 3")
    return errors


def parse_display_rotation(rotation_value, default=0):
    """Parse display rotation in degrees; allowed values: 0, 90, 180, 270."""
    try:
        parsed = int(rotation_value)
    except (TypeError, ValueError):
        parsed = int(default)

    if parsed in (0, 90, 180, 270):
        return parsed
    return int(default)


def normalize_physical_ui_input_action(value):
    """Normalize physical UI input action token to canonical enum label."""
    if not isinstance(value, str):
        return None
    token = value.strip().lower()
    if token in ('none', 'no_action', 'disabled', 'off'):
        return PHYSICAL_UI_INPUT_ACTION_NONE
    if token in ('factoryreset', 'factory_reset', 'factory-reset'):
        return PHYSICAL_UI_INPUT_ACTION_FACTORY_RESET
    if token in ('nextscreen', 'next_screen', 'next-screen', 'screennext', 'screen_next'):
        return PHYSICAL_UI_INPUT_ACTION_NEXT_SCREEN
    if token in ('previousscreen', 'previous_screen', 'previous-screen', 'screenprev', 'screen_prev'):
        return PHYSICAL_UI_INPUT_ACTION_PREVIOUS_SCREEN
    if token in ('wifisetup', 'wifi_setup', 'wifi-setup', 'setuphotspot', 'setup_hotspot'):
        return PHYSICAL_UI_INPUT_ACTION_WIFI_SETUP
    return None


def normalize_physical_ui_splash_mode(value):
    """Normalize physical UI splash mode token to canonical value."""
    if not isinstance(value, str):
        return None
    token = value.strip().lower()
    if token in ('none', 'off', 'disabled'):
        return PHYSICAL_UI_SPLASH_MODE_NONE
    if token in ('static', 'image', 'still'):
        return PHYSICAL_UI_SPLASH_MODE_STATIC
    if token in ('animation', 'animated', 'gif'):
        return PHYSICAL_UI_SPLASH_MODE_ANIMATION
    return None


def resolve_physical_ui_idle_dim_default(physical_ui):
    """Board default for the Bitcube idle dim setting; off unless the yaml says true."""
    if not isinstance(physical_ui, dict):
        return False
    value = physical_ui.get('idle_dim_default', False)
    return value if isinstance(value, bool) else False


def normalize_physical_ui_theme(value):
    """Normalize physical UI theme token to canonical value."""
    if not isinstance(value, str):
        return None
    token = value.strip().lower()
    if token in ('dark', 'night', 'black'):
        return PHYSICAL_UI_THEME_DARK
    if token in ('light', 'day', 'paper'):
        return PHYSICAL_UI_THEME_LIGHT
    return None


def normalize_physical_ui_clock_style(value):
    """Normalize physical UI clock-style token to canonical value."""
    if not isinstance(value, str):
        return None
    token = value.strip().lower()
    if token in ('digital', 'digits'):
        return PHYSICAL_UI_CLOCK_STYLE_DIGITAL
    if token in ('analog', 'analogue'):
        return PHYSICAL_UI_CLOCK_STYLE_ANALOG
    return None


def normalize_physical_ui_gamma_default_tenths(value):
    """Normalize physical UI gamma default to integer tenths in [1.0, 3.0]."""
    if isinstance(value, bool):
        return None

    parsed = None
    if isinstance(value, int):
        parsed = float(value)
    elif isinstance(value, float):
        parsed = value
    elif isinstance(value, str):
        token = value.strip()
        if token == '':
            return None
        try:
            parsed = float(token)
        except ValueError:
            return None
    else:
        return None

    tenths = int(round(parsed * 10.0))
    if tenths < DISPLAY_GAMMA_MIN_TENTHS or tenths > DISPLAY_GAMMA_MAX_TENTHS:
        return None
    if abs((parsed * 10.0) - float(tenths)) > 0.01:
        return None
    return tenths


def normalize_physical_ui_color_temperature_default_kelvin(value):
    """Normalize physical UI color temperature default to integer Kelvin in [3000, 10000]."""
    if isinstance(value, bool):
        return None

    parsed = None
    if isinstance(value, int):
        parsed = value
    elif isinstance(value, float):
        parsed = int(round(value))
    elif isinstance(value, str):
        token = value.strip()
        if token == '':
            return None
        try:
            parsed = int(round(float(token)))
        except ValueError:
            return None
    else:
        return None

    if parsed < DISPLAY_COLOR_TEMP_MIN_KELVIN or parsed > DISPLAY_COLOR_TEMP_MAX_KELVIN:
        return None
    if (parsed % DISPLAY_COLOR_TEMP_STEP_KELVIN) != 0:
        return None
    return parsed


def normalize_display_backlight_default_percent(value):
    """Normalize display backlight default to integer percent in [10, 100]."""
    if isinstance(value, bool):
        return None
    if isinstance(value, int):
        parsed = value
    elif isinstance(value, float):
        if not value.is_integer():
            return None
        parsed = int(value)
    elif isinstance(value, str):
        token = value.strip()
        if token == '':
            return None
        try:
            parsed = int(token)
        except ValueError:
            return None
    else:
        return None

    if parsed < DISPLAY_BACKLIGHT_MIN_PERCENT or parsed > DISPLAY_BACKLIGHT_MAX_PERCENT:
        return None
    return parsed


def parse_asic_power_topology_cpp(value):
    if isinstance(value, str):
        topology = value.strip().lower()
        if topology == 'series':
            return "AsicPowerTopology::Series"
        if topology == 'parallel':
            return "AsicPowerTopology::Parallel"
    return "AsicPowerTopology::Parallel"


def get_voltage_regulator_groups(board_config):
    """Read grouped voltage_regulator section."""
    vr_section = board_config.get('voltage_regulator', {})
    if isinstance(vr_section, dict):
        groups = {}
        for role in VALID_VR_ROLE_KEYS:
            role_vrs = vr_section.get(role, [])
            groups[role] = role_vrs if isinstance(role_vrs, list) else []
        return groups

    return {
        VR_ROLE_HASH_ENGINE: [],
        VR_ROLE_AUXILIARY: [],
    }


def get_all_voltage_regulators(board_config):
    """Return all board VR configs in declaration order."""
    groups = get_voltage_regulator_groups(board_config)
    return groups[VR_ROLE_HASH_ENGINE] + groups[VR_ROLE_AUXILIARY]


def get_hash_engine_voltage_regulators(board_config):
    """Return hash-engine rail VR configs only."""
    return get_voltage_regulator_groups(board_config)[VR_ROLE_HASH_ENGINE]


def iter_voltage_regulators(board_config):
    """Yield grouped VR entries as (role, role_index, flat_index, context, vr)."""
    flat_index = 0
    groups = get_voltage_regulator_groups(board_config)
    for role in VALID_VR_ROLE_KEYS:
        for role_index, vr in enumerate(groups[role]):
            yield (
                role,
                role_index,
                flat_index,
                f'voltage_regulator.{role}[{role_index}]',
                vr,
            )
            flat_index += 1


def get_mining_modes_section(board_config):
    """Return mining_modes mapping or empty mapping."""
    mining_modes = board_config.get('mining_modes', {})
    return mining_modes if isinstance(mining_modes, dict) else {}


def get_mining_mode_presets(board_config):
    """Return declared mining mode preset list."""
    presets = get_mining_modes_section(board_config).get('presets', [])
    return presets if isinstance(presets, list) else []


def normalize_mining_mode_id(value):
    """Normalize mining mode identifier."""
    if not isinstance(value, str):
        return None
    mode_id = value.strip().lower()
    if mode_id == '':
        return None
    return mode_id


def resolve_default_mining_mode_id(board_config):
    """Resolve default mining mode identifier from board config."""
    mining_modes = get_mining_modes_section(board_config)
    default_mode = normalize_mining_mode_id(mining_modes.get('default_mode'))
    if default_mode is not None:
        return default_mode

    for preset in get_mining_mode_presets(board_config):
        preset_id = normalize_mining_mode_id(preset.get('id'))
        if preset_id is not None:
            return preset_id

    return None


def find_mining_mode_preset(board_config, mode_id):
    """Find mining mode preset by normalized identifier."""
    target_id = normalize_mining_mode_id(mode_id)
    if target_id is None:
        return None

    for preset in get_mining_mode_presets(board_config):
        preset_id = normalize_mining_mode_id(preset.get('id'))
        if preset_id == target_id:
            return preset

    return None


def resolve_board_ota_id(config):
    """Return the short board identity token used to lock OTA images to a board.

    Defaults to ``board.name``; boards whose name is too long or contains
    characters that are illegal in the token (e.g. ``nerdqaxe++``) must declare
    an explicit ``board.ota_id``.
    """
    board = config.get('board', {}) if isinstance(config, dict) else {}
    if not isinstance(board, dict):
        return ''

    explicit = board.get('ota_id')
    if isinstance(explicit, str) and explicit.strip() != '':
        return explicit.strip()

    name = board.get('name')
    if isinstance(name, str):
        return name.strip()
    return ''


def validate_board_ota_id(config):
    """Validate the derived board OTA identity token."""
    board = config.get('board', {}) if isinstance(config, dict) else {}
    if not isinstance(board, dict):
        return []

    explicit = board.get('ota_id')
    if explicit is not None and not isinstance(explicit, str):
        return ["board.ota_id must be a string"]

    ota_id = resolve_board_ota_id(config)
    if ota_id == '':
        # Missing board.name is already reported by REQUIRED_BOARD_FIELDS.
        return []

    if BOARD_OTA_ID_PATTERN.match(ota_id):
        return []

    hint = (
        "board.ota_id"
        if isinstance(explicit, str) and explicit.strip() != ''
        else f"board.name '{ota_id}' is not usable as an OTA identity token; add board.ota_id"
    )
    return [
        f"{hint}: '{ota_id}' must match [a-z0-9_] and be at most "
        f"{BOARD_OTA_ID_MAX_LENGTH} characters "
        "(it is embedded in esp_app_desc_t.version to board-lock OTA images)"
    ]


def validate_board_product_name(config):
    """Validate the optional product name shown to users (web header)."""
    board = config.get('board', {}) if isinstance(config, dict) else {}
    if not isinstance(board, dict) or 'product_name' not in board:
        return []
    value = board.get('product_name')
    if not isinstance(value, str) or value.strip() == '':
        return ["board.product_name must be a non-empty string"]
    return []


def validate_board_public_name(config):
    """Validate the optional public board name.

    A board sold under another board's name reports that name to people and LAN software; board.name
    and board.ota_id stay unique, because builds, flashing and the OTA board lock need them.
    """
    board = config.get('board', {}) if isinstance(config, dict) else {}
    if not isinstance(board, dict) or 'public_name' not in board:
        return []
    value = board.get('public_name')
    if not isinstance(value, str) or not BOARD_PUBLIC_NAME_PATTERN.match(value):
        return [f"board.public_name: '{value}' must match [a-z0-9_] and be at most 31 characters"]
    return []


def validate_board_release(config):
    """Validate the optional release flag: release.yml builds and publishes only flagged boards."""
    board = config.get('board', {}) if isinstance(config, dict) else {}
    if not isinstance(board, dict) or 'release' not in board:
        return []
    if not isinstance(board.get('release'), bool):
        return ["board.release must be true or false"]
    return []


def resolve_update_manifest_url(config):
    """The release manifest a board pulls updates from, <firmware_url>/manifest.json.

    Empty (no pulled updates) for a board that is not released, and in a build whose
    product.yaml names no firmware_url: an image must only update itself from the
    publisher that built it.
    """
    board = config.get('board', {}) if isinstance(config, dict) else {}
    released = isinstance(board, dict) and board.get('release') is True
    firmware_url = product_setting('firmware_url')
    return f"{firmware_url}/manifest.json" if released and firmware_url else ''


def resolve_wifi_ap_ssid_prefix(config):
    """Return the provisioning SoftAP SSID prefix (before '-XXXXXX')."""
    wifi = config.get('wifi', {}) if isinstance(config, dict) else {}
    if isinstance(wifi, dict):
        value = wifi.get('ap_ssid_prefix')
        if isinstance(value, str) and value.strip() != '':
            return value.strip()
    return WIFI_AP_SSID_PREFIX_DEFAULT


def _validate_board_identity(config):
    """Required top-level sections and the board identity."""
    errors = []
    for key in REQUIRED_TOP_LEVEL:
        if key not in config:
            errors.append(f"Missing required top-level section '{key}'")

    if 'board' in config:
        errors += validate_fields(config['board'], REQUIRED_BOARD_FIELDS, 'board')
        errors += validate_board_ota_id(config)
        errors += validate_board_product_name(config)
        errors += validate_board_public_name(config)
        errors += validate_board_release(config)
    return errors


def _validate_buses(config):
    """I2C and UART bus entries."""
    errors = []
    for idx, bus in enumerate(config.get('i2c', {}).get('buses', [])):
        errors += validate_fields(bus, REQUIRED_I2C_BUS_FIELDS, f'i2c.buses[{idx}]')

    for idx, bus in enumerate(config.get('uart', {}).get('buses', [])):
        errors += validate_fields(bus, REQUIRED_UART_BUS_FIELDS, f'uart.buses[{idx}]')
    return errors


def _validate_power_domains(config):
    """power_domain entries."""
    errors = []
    for idx, domain in enumerate(config.get('power_domain', [])):
        context = f'power_domain[{idx}]'
        errors += validate_fields(domain, REQUIRED_POWER_DOMAIN_FIELDS, context)
        if 'i2c_address' in domain:
            errors += validate_i2c_address(
                domain['i2c_address'], f"{context}.i2c_address"
            )
        for numeric_field in ('requested_voltage_mv', 'requested_current_ma'):
            if numeric_field in domain:
                value = domain.get(numeric_field)
                if isinstance(value, bool) or not isinstance(value, int) or value <= 0:
                    errors.append(f"{context}.{numeric_field} must be a positive integer")
    return errors


def _validate_asics(config, param_specs):
    """asic entries and their driver_params."""
    errors = []
    for idx, asic in enumerate(config.get('asic', [])):
        errors += validate_fields(asic, REQUIRED_ASIC_FIELDS, f'asic[{idx}]')
        asic_context = f'asic[{idx}]'
        if 'power_topology' in asic:
            topology_value = asic.get('power_topology')
            if not isinstance(topology_value, str):
                errors.append(f"{asic_context}: power_topology must be a string")
            else:
                topology = topology_value.strip().lower()
                if topology not in VALID_ASIC_POWER_TOPOLOGIES:
                    errors.append(
                        f"{asic_context}: power_topology must be one of "
                        f"{', '.join(VALID_ASIC_POWER_TOPOLOGIES)}"
                    )

        # Driver-owned fields (ss_th0..4, spdlog_window_lsb, ...) are declared by the driver's
        # manifest driver_params schema.
        errors += validate_driver_params(asic, asic_context, param_specs)
        errors += validate_burn_in_params(asic, asic_context, param_specs)
    return errors


def fan_full_speed_rpm(config):
    """The fastest fan's thermal.fans[].full_speed_rpm; 0 when no fan declares one."""
    fans = config.get('thermal', {}).get('fans') or []
    return max((parse_u32(fan.get('full_speed_rpm', 0), 0) for fan in fans
                if isinstance(fan, dict)), default=0)


def _validate_preset_fan_cap(config, preset, context):
    """max_fan_rpm and fan_target_c: both or neither, and the target below every warning."""
    if ('max_fan_rpm' in preset) != ('fan_target_c' in preset):
        return [f"{context}: max_fan_rpm and fan_target_c must be set together"]
    target = preset.get('fan_target_c')
    if isinstance(target, bool) or not isinstance(target, int):
        return []  # absent, or already reported as not a positive integer
    thermal = config.get('thermal', {})
    errors = []
    if fan_full_speed_rpm(config) == 0:
        errors.append(f"{context}.max_fan_rpm needs a fan with full_speed_rpm in thermal.fans")
    thresholds = thermal.get('thresholds')
    for entry in thresholds if isinstance(thresholds, list) else []:
        warning = entry.get('warning_temp') if isinstance(entry, dict) else None
        if isinstance(warning, (int, float)) and not isinstance(warning, bool) and target >= warning:
            errors.append(f"{context}.fan_target_c {target} must be below the "
                          f"'{entry.get('zone')}' warning_temp {warning}")
    return errors


def _validate_mining_modes(config):
    """mining_modes presets and the default mode."""
    errors = []
    mining_modes = config.get('mining_modes')
    if mining_modes is not None:
        if not isinstance(mining_modes, dict):
            errors.append("mining_modes must be a mapping")
        else:
            presets = mining_modes.get('presets')
            if not isinstance(presets, list) or len(presets) == 0:
                errors.append("mining_modes.presets must be a non-empty list")
            else:
                seen_mode_ids = set()
                for idx, preset in enumerate(presets):
                    preset_context = f'mining_modes.presets[{idx}]'
                    if not isinstance(preset, dict):
                        errors.append(f"{preset_context} must be a mapping")
                        continue

                    for field_name in ('id', 'frequency_mhz', 'voltage_mv'):
                        if field_name not in preset:
                            errors.append(
                                f"{preset_context}: missing required field '{field_name}'"
                            )

                    preset_id = normalize_mining_mode_id(preset.get('id'))
                    if preset_id is None:
                        errors.append(f"{preset_context}.id must be a non-empty string")
                    elif preset_id in seen_mode_ids:
                        errors.append(f"{preset_context}.id '{preset_id}' is duplicated")
                    else:
                        seen_mode_ids.add(preset_id)

                    for numeric_field in ('frequency_mhz', 'voltage_mv', 'vr_frequency_khz',
                                          'max_fan_rpm', 'fan_target_c'):
                        if numeric_field not in preset:
                            continue
                        numeric_value = preset.get(numeric_field)
                        if (isinstance(numeric_value, bool) or
                                not isinstance(numeric_value, int) or
                                numeric_value <= 0):
                            errors.append(
                                f"{preset_context}.{numeric_field} must be a positive integer"
                            )
                    errors += _validate_preset_fan_cap(config, preset, preset_context)

                default_mode_id = normalize_mining_mode_id(mining_modes.get('default_mode'))
                if default_mode_id is not None and default_mode_id not in seen_mode_ids:
                    errors.append(
                        "mining_modes.default_mode must reference one of "
                        "mining_modes.presets[].id"
                    )
    return errors


# ---- voltage autotune ----
# The ASIC family's manifest declares the defaults (drivers.<asic>.voltage_autotune); a board's
# top-level voltage_autotune may override any of them, set max_voltage_mv outright, or switch the
# autotune off with enabled: false.
VOLTAGE_AUTOTUNE_FAMILY_FIELDS = (
    'min_quality', 'ceiling_pct_over_preset', 'settle_s', 'judge_s', 'hold_s'
)
VOLTAGE_AUTOTUNE_BOARD_FIELDS = VOLTAGE_AUTOTUNE_FAMILY_FIELDS + ('max_voltage_mv', 'enabled')
# The firmware's judge window counts 1 Hz samples in a uint32_t: anything this long is a typo.
VOLTAGE_AUTOTUNE_MAX_SECONDS = 86400


def _is_positive_int(value):
    return isinstance(value, int) and not isinstance(value, bool) and value > 0


def resolve_voltage_autotune(config, driver_specs=None):
    """The board's voltage autotune as (settings or None, errors).

    settings: the merged fields plus max_voltage_mv, the per-ASIC ceiling: the board's highest
    preset (its ASIC default_voltage without modes) raised by ceiling_pct_over_preset, never above
    the primary hash regulator's voltage_range maximum. None: the ASIC family declares no
    autotune, the board switches it off, or no hash regulator can move the rail (a fixed rail,
    or a fixed rail with a trim device)."""
    errors = []
    board = config.get('voltage_autotune', {})
    if board is None:
        board = {}
    if not isinstance(board, dict):
        return None, ['voltage_autotune must be a mapping']
    unknown = sorted(set(board) - set(VOLTAGE_AUTOTUNE_BOARD_FIELDS))
    if unknown:
        errors.append('voltage_autotune has unknown keys: ' + ', '.join(unknown))
    if 'enabled' in board and not isinstance(board['enabled'], bool):
        errors.append('voltage_autotune.enabled must be a boolean')

    asics = config.get('asic', []) or []
    if not asics or not isinstance(asics[0], dict):
        return None, errors
    asic = asics[0]
    platform = asic.get('platform')
    spec = (driver_specs or {}).get(platform)
    family = spec.get('voltage_autotune') if isinstance(spec, dict) else driver_trait(
        platform, 'voltage_autotune')
    if not isinstance(family, dict) or board.get('enabled', True) is False:
        return None, errors

    hash_vrs = [vr for vr in get_hash_engine_voltage_regulators(config) if isinstance(vr, dict)]
    fixed = [vr for vr in hash_vrs if is_gpio_only_vr_platform(vr.get('platform'))]
    adjustable = [vr for vr in hash_vrs if not is_gpio_only_vr_platform(vr.get('platform'))]
    if not adjustable or fixed:
        return None, errors

    settings = {key: family.get(key) for key in VOLTAGE_AUTOTUNE_FAMILY_FIELDS}
    for key in VOLTAGE_AUTOTUNE_FAMILY_FIELDS:
        if key in board:
            settings[key] = board[key]
    quality = settings['min_quality']
    if (isinstance(quality, bool) or not isinstance(quality, (int, float))
            or not 0.0 < quality <= 1.0):
        errors.append('voltage_autotune.min_quality must be a number in (0, 1]')
    for key in ('settle_s', 'judge_s', 'hold_s'):
        if not _is_positive_int(settings[key]) or settings[key] > VOLTAGE_AUTOTUNE_MAX_SECONDS:
            errors.append(f'voltage_autotune.{key} must be an integer from 1 to '
                          f'{VOLTAGE_AUTOTUNE_MAX_SECONDS}')
    pct = settings['ceiling_pct_over_preset']
    if isinstance(pct, bool) or not isinstance(pct, int) or pct < 0:
        errors.append('voltage_autotune.ceiling_pct_over_preset must be a non-negative integer')
    if errors:
        return None, errors

    # Presets are per-ASIC millivolts; default_voltage and the regulator range are the rail's.
    chips = asic.get('chip_count', 1)
    series = asic.get('power_topology', 'parallel') == 'series' and _is_positive_int(chips)

    def per_asic(rail_mv):
        return rail_mv // chips if series else rail_mv

    presets = get_mining_mode_presets(config)
    if presets:
        base = max(parse_u32(preset.get('voltage_mv', 0), 0) for preset in presets)
    else:
        base = per_asic(parse_u32(asic.get('default_voltage', 0), 0))
    vr_range = adjustable[0].get('voltage_range', [0, 0])
    vr_max = per_asic(vr_range[1]) if isinstance(vr_range, list) and len(vr_range) == 2 else 0
    if 'max_voltage_mv' in board:
        ceiling = board['max_voltage_mv']
        if not _is_positive_int(ceiling):
            return None, errors + ['voltage_autotune.max_voltage_mv must be a positive integer']
        if ceiling > vr_max:
            errors.append(f'voltage_autotune.max_voltage_mv {ceiling} is above the hash '
                          f'regulator maximum ({vr_max} mV per ASIC)')
    else:
        ceiling = min((base * (100 + pct) + 50) // 100, vr_max)
    if base > ceiling:
        errors.append(f'voltage_autotune ceiling {ceiling} mV is below the highest preset '
                      f'({base} mV)')
    if errors:
        return None, errors
    settings['max_voltage_mv'] = ceiling
    return settings, errors


def _validate_voltage_autotune(config, driver_specs):
    """The merged voltage autotune settings and the ceiling."""
    return resolve_voltage_autotune(config, driver_specs)[1]


def _validate_voltage_regulators(config, manifests, driver_specs, param_specs):
    """The voltage_regulator groups, then each regulator."""
    errors = []
    vr_section = config.get('voltage_regulator', {})
    if 'voltage_regulator' in config and not isinstance(vr_section, dict):
        errors.append(
            "voltage_regulator must be a mapping with "
            "'hash_engine' and 'auxiliary' lists"
        )
    elif isinstance(vr_section, dict):
        for key in vr_section:
            if key not in VALID_VR_ROLE_KEYS:
                errors.append(
                    "voltage_regulator: unsupported group "
                    f"'{key}' (expected hash_engine or auxiliary)"
                )
        for role in VALID_VR_ROLE_KEYS:
            if role in vr_section and not isinstance(vr_section.get(role), list):
                errors.append(f"voltage_regulator.{role} must be a list")

    for _, _, _, vr_context, vr in iter_voltage_regulators(config):
        errors += _validate_voltage_regulator(vr_context, vr, manifests, driver_specs,
                                              param_specs)
    return errors


def _validate_voltage_regulator(vr_context, vr, manifests, driver_specs, param_specs):
    """One regulator: common, interface (GPIO-only or I2C) and driver-owned fields."""
    errors = []
    errors += validate_fields(vr, REQUIRED_VR_FIELDS, vr_context)
    spec = driver_specs.get(vr.get('platform'), {})
    if 'default_switching_frequency_khz' in vr:
        switching_frequency_khz = vr.get('default_switching_frequency_khz')
        if (isinstance(switching_frequency_khz, bool) or
                not isinstance(switching_frequency_khz, int) or
                switching_frequency_khz < 0):
            errors.append(
                f"{vr_context}: default_switching_frequency_khz "
                "must be a non-negative integer"
            )
    if 'default_slew_rate_mv_per_us' in vr:
        slew_rate = vr.get('default_slew_rate_mv_per_us')
        if (isinstance(slew_rate, bool) or
                not isinstance(slew_rate, (int, float)) or
                float(slew_rate) < 0.0):
            errors.append(
                f"{vr_context}: default_slew_rate_mv_per_us "
                "must be a non-negative number"
            )
    for range_field in ('voltage_range', 'input_voltage_range'):
        if range_field in vr:
            range_value = vr.get(range_field)
            if not isinstance(range_value, list) or len(range_value) != 2:
                errors.append(f"{vr_context}: {range_field} must have exactly 2 values")
            elif any(
                isinstance(value, bool) or not isinstance(value, int) or value < 0
                for value in range_value
            ):
                errors.append(
                    f"{vr_context}: {range_field} values must be non-negative integers"
                )
            elif range_value[0] > range_value[1]:
                errors.append(f"{vr_context}: {range_field} minimum must be <= maximum")
            elif range_field == 'input_voltage_range' and (
                range_value[0] == 0 or range_value[1] == 0
            ):
                errors.append(f"{vr_context}: input_voltage_range values must be greater than zero")
    for voltage_field in (
        'vin_on_voltage',
        'vin_uv_fault_limit_voltage',
        'vin_ov_fault_limit_voltage',
    ):
        if voltage_field in vr:
            value = vr.get(voltage_field)
            if isinstance(value, bool) or not isinstance(value, int) or value <= 0:
                errors.append(
                    f"{vr_context}: {voltage_field} must be a positive integer"
                )
    vr_platform = vr.get('platform')
    gpio_only = is_gpio_only_vr_platform(vr_platform)
    # Board-field rules come from the given manifests, or from the active
    # (repo) manifests when a caller validates without any (as driver_params).
    rules_spec = spec if manifests else get_active_driver_specs().get(vr_platform, {})
    # Common fields per interface, then the driver's own required board fields
    # (manifest board_fields) for every VR platform.
    required_vr_fields = list(
        REQUIRED_VR_DUMB_FIELDS if gpio_only else REQUIRED_VR_ADJUSTABLE_FIELDS
    )
    for field in rules_spec.get('board_fields', []):
        if field not in required_vr_fields:
            required_vr_fields.append(field)
    errors += validate_fields(vr, required_vr_fields, vr_context)
    if gpio_only:
        enable_pin = vr.get('enable_pin')
        if enable_pin == 'GPIO_NUM_NC':
            errors.append(
                f"{vr_context}: enable_pin cannot be GPIO_NUM_NC for {vr_platform} VR"
            )
        if isinstance(enable_pin, bool) or (isinstance(enable_pin, int) and enable_pin < 0):
            errors.append(
                f"{vr_context}: enable_pin must be a valid non-negative GPIO"
            )

        if 'stabilization_delay_ms' in vr:
            delay = vr.get('stabilization_delay_ms')
            if isinstance(delay, bool) or not isinstance(delay, int) or delay < 0:
                errors.append(
                    f"{vr_context}: stabilization_delay_ms must be a non-negative integer"
                )
    else:
        fixed_i2c_address = spec.get('fixed_i2c_address')
        if fixed_i2c_address is None:
            errors += validate_fields(vr, ['i2c_address'], vr_context)
        elif 'i2c_address' in vr:
            errors.append(
                f"{vr_context}: i2c_address is fixed by manifest for "
                f"{vr.get('platform')}; omit field from board YAML"
            )
        if 'i2c_address' in vr and fixed_i2c_address is None:
            errors += validate_i2c_address(
                vr['i2c_address'], f"{vr_context}.i2c_address"
            )
        if 'trim_steps' in vr:
            trim_steps = vr.get('trim_steps')
            if not isinstance(trim_steps, int):
                errors.append(
                    f"{vr_context}: trim_steps must be an integer in range [-63, 63]"
                )
            elif trim_steps < -63 or trim_steps > 63:
                errors.append(
                    f"{vr_context}: trim_steps {trim_steps} outside allowed range [-63, 63]"
                )
        if 'phases' in vr:
            phase_count = vr.get('phases')
            if (isinstance(phase_count, bool) or
                    not isinstance(phase_count, int) or
                    phase_count < 1 or phase_count > 8):
                errors.append(
                    f"{vr_context}: phases must be an integer in range [1, 8]"
                )
        # Driver-owned fields (DS4412 resistors and output selector, ...)
        # are declared by the driver's manifest driver_params schema; the
        # driver's validateHardwareConfig() owns the cross-field rules.
        errors += validate_driver_params(vr, vr_context, param_specs)

    # Power-good input: required through board_fields, refused by
    # `power_good: unsupported` in the driver manifest, optional otherwise.
    if rules_spec.get('power_good', 'optional') == 'unsupported' and 'power_good_pin' in vr:
        errors.append(
            f"{vr_context}: power_good_pin is not supported for {vr_platform} VR"
        )
    elif 'power_good_pin' in vr:
        power_good_pin = vr.get('power_good_pin')
        if power_good_pin == 'GPIO_NUM_NC':
            errors.append(
                f"{vr_context}: power_good_pin cannot be GPIO_NUM_NC"
            )
        if (
            isinstance(power_good_pin, bool)
            or (isinstance(power_good_pin, int) and power_good_pin < 0)
        ):
            errors.append(
                f"{vr_context}: power_good_pin must be a valid non-negative GPIO"
            )
    if 'power_good_active_high' in vr and not isinstance(vr.get('power_good_active_high'), bool):
        errors.append(
            f"{vr_context}: power_good_active_high must be a boolean"
        )
    return errors


def _validate_thermal_sensors(config):
    """thermal.sensors entries."""
    errors = []
    for idx, sensor in enumerate(config.get('thermal', {}).get('sensors', [])):
        errors += validate_fields(sensor, REQUIRED_TEMP_SENSOR_FIELDS, f'thermal.sensors[{idx}]')
        if 'i2c_address' in sensor:
            errors += validate_i2c_address(
                sensor['i2c_address'], f"thermal.sensors[{idx}].i2c_address"
            )
        zone = sensor.get('zone', '')
        if not isinstance(zone, str) or zone.strip() == '':
            errors.append(f"thermal.sensors[{idx}]: field 'zone' must be a non-empty string")
    return errors


def _validate_thermal_thresholds(config):
    """thermal.thresholds: one entry per zone the sensors, ASICs and regulators need."""
    errors = []
    required_threshold_zones = set()
    for sensor in config.get('thermal', {}).get('sensors', []):
        zone = sensor.get('zone')
        if isinstance(zone, str) and zone.strip() != '':
            required_threshold_zones.add(zone.strip())
    if config.get('asic', []):
        required_threshold_zones.add('asic')
    if get_all_voltage_regulators(config):
        required_threshold_zones.add('voltage_regulator')

    thresholds = config.get('thermal', {}).get('thresholds')
    configured_threshold_zones = set()
    if required_threshold_zones:
        if thresholds is None:
            errors.append(
                "thermal.thresholds is required and must define per-zone thresholds"
            )
        elif not isinstance(thresholds, list):
            errors.append(
                "thermal.thresholds must be a list of per-zone entries "
                "(zone, warning_temp, critical_temp, shutdown_temp)"
            )
        else:
            for idx, entry in enumerate(thresholds):
                context = f'thermal.thresholds[{idx}]'
                if not isinstance(entry, dict):
                    errors.append(f"{context}: entry must be a mapping")
                    continue
                errors += validate_fields(entry, REQUIRED_ZONE_THRESHOLD_FIELDS, context)

                zone = entry.get('zone', '')
                if not isinstance(zone, str) or zone.strip() == '':
                    errors.append(f"{context}: field 'zone' must be a non-empty string")
                    continue
                zone = zone.strip()
                if zone in configured_threshold_zones:
                    errors.append(f"{context}: duplicate zone '{zone}'")
                configured_threshold_zones.add(zone)

                try:
                    warning = float(entry.get('warning_temp'))
                    critical = float(entry.get('critical_temp'))
                    shutdown = float(entry.get('shutdown_temp'))
                except (TypeError, ValueError):
                    errors.append(
                        f"{context}: warning_temp, critical_temp, shutdown_temp must be numeric"
                    )
                    continue

                if not (warning < critical < shutdown):
                    errors.append(
                        f"{context}: require warning_temp < critical_temp < shutdown_temp"
                    )

            missing = sorted(required_threshold_zones - configured_threshold_zones)
            for zone in missing:
                errors.append(
                    f"thermal.thresholds: missing thresholds for required zone '{zone}'"
                )
    return errors


def _validate_thermal_pid(config):
    """thermal.pid gains."""
    errors = []
    thermal_pid = config.get('thermal', {}).get('pid')
    if thermal_pid is not None:
        if not isinstance(thermal_pid, dict):
            errors.append("thermal.pid must be a mapping")
        else:
            for field in THERMAL_PID_NUMERIC_FIELDS:
                if field not in thermal_pid:
                    continue
                value = thermal_pid.get(field)
                if isinstance(value, bool):
                    errors.append(f"thermal.pid.{field} must be numeric")
                    continue
                try:
                    float(value)
                except (TypeError, ValueError):
                    errors.append(f"thermal.pid.{field} must be numeric")

            if 'output_min' in thermal_pid:
                errors.append(
                    "thermal.pid.output_min is not supported; configure limits via "
                    "thermal.fans[].min_speed/max_speed"
                )
            if 'output_max' in thermal_pid:
                errors.append(
                    "thermal.pid.output_max is not supported; configure limits via "
                    "thermal.fans[].min_speed/max_speed"
                )
    return errors


def _validate_fans(config):
    """thermal.fans entries."""
    errors = []
    for idx, fan in enumerate(config.get('thermal', {}).get('fans', [])):
        errors += validate_fields(fan, REQUIRED_FAN_FIELDS, f'thermal.fans[{idx}]')
        platform = fan.get('platform', '')
        if platform == 'pwm':
            errors += validate_fields(fan, REQUIRED_FAN_PWM_FIELDS, f'thermal.fans[{idx}]')
        else:
            errors += validate_fields(fan, REQUIRED_FAN_I2C_FIELDS, f'thermal.fans[{idx}]')
            if 'i2c_address' in fan:
                errors += validate_i2c_address(
                    fan['i2c_address'], f"thermal.fans[{idx}].i2c_address"
                )
    return errors


def _validate_displays(config, param_specs):
    """display entries."""
    errors = []
    for idx, display in enumerate(config.get('display', [])):
        errors += _validate_display(idx, display, param_specs)
    return errors


def _validate_display(idx, display, param_specs):
    """One display: SPI or i80 wiring, rotation and driver_params, or the I2C fields."""
    errors = []
    errors += validate_fields(display, REQUIRED_DISPLAY_FIELDS, f'display[{idx}]')
    if 'backlight_default' in display:
        backlight_default = normalize_display_backlight_default_percent(
            display.get('backlight_default')
        )
        if backlight_default is None:
            errors.append(
                f"display[{idx}].backlight_default must be an integer percent in range "
                f"[{DISPLAY_BACKLIGHT_MIN_PERCENT}, {DISPLAY_BACKLIGHT_MAX_PERCENT}]"
            )
        elif display.get('backlight_pin', 'GPIO_NUM_NC') == 'GPIO_NUM_NC':
            errors.append(
                f"display[{idx}].backlight_default requires a connected backlight_pin"
            )
    if is_spi_display_platform(display.get('platform')):
        raw_interface = display.get('interface')
        interface = parse_display_interface(raw_interface, 'spi')
        supports_i80 = is_i80_display_platform(display.get('platform'))
        valid_interfaces = ('spi', 'i80') if supports_i80 else ('spi',)
        if raw_interface is not None and (
            not isinstance(raw_interface, str)
            or raw_interface.strip().lower() not in valid_interfaces
        ):
            if len(valid_interfaces) == 1:
                allowed = f"'{valid_interfaces[0]}'"
            else:
                allowed = " or ".join(f"'{item}'" for item in valid_interfaces)
            errors.append(
                f"display[{idx}]: interface must be {allowed} for {display.get('platform')}"
            )

        if interface == 'spi':
            errors += validate_fields(display, REQUIRED_DISPLAY_ST7789_SPI_FIELDS, f'display[{idx}]')
            if 'spi_host' in display:
                errors += validate_spi_host(display['spi_host'], f"display[{idx}].spi_host")
            for pin_field in ('mosi_pin', 'miso_pin', 'sclk_pin', 'dc_pin', 'cs_pin'):
                pin_value = display.get(pin_field)
                if pin_value is None and pin_field == 'miso_pin':
                    continue
                if pin_value == 'GPIO_NUM_NC':
                    errors.append(
                        f"display[{idx}]: field '{pin_field}' cannot be GPIO_NUM_NC "
                        f"for {display.get('platform')} SPI"
                    )
                if isinstance(pin_value, bool) or (isinstance(pin_value, int) and pin_value < 0):
                    errors.append(
                        f"display[{idx}]: field '{pin_field}' must be a valid non-negative GPIO"
                    )
            if 'spi_clock_hz' in display:
                clock_hz = display.get('spi_clock_hz')
                if isinstance(clock_hz, bool) or not isinstance(clock_hz, int) or clock_hz <= 0:
                    errors.append(
                        f"display[{idx}]: spi_clock_hz must be a positive integer"
                    )
        else:
            if not supports_i80:
                errors.append(
                    f"display[{idx}]: interface 'i80' is not supported for {display.get('platform')}"
                )
                return errors
            errors += validate_fields(display, REQUIRED_DISPLAY_ST7789_I80_FIELDS, f'display[{idx}]')
            for pin_field in ('dc_pin', 'cs_pin', 'wr_pin'):
                pin_value = display.get(pin_field)
                if pin_value == 'GPIO_NUM_NC':
                    errors.append(
                        f"display[{idx}]: field '{pin_field}' cannot be GPIO_NUM_NC for st7789 i80"
                    )
                if isinstance(pin_value, bool) or (isinstance(pin_value, int) and pin_value < 0):
                    errors.append(
                        f"display[{idx}]: field '{pin_field}' must be a valid non-negative GPIO"
                    )

            data_pins = display.get('data_pins')
            if not isinstance(data_pins, list) or len(data_pins) != 8:
                errors.append(
                    f"display[{idx}]: data_pins must be a list of exactly 8 GPIO values for st7789 i80"
                )
            else:
                for pin_idx, pin_value in enumerate(data_pins):
                    if pin_value == 'GPIO_NUM_NC':
                        errors.append(
                            f"display[{idx}]: data_pins[{pin_idx}] cannot be GPIO_NUM_NC for st7789 i80"
                        )
                    if isinstance(pin_value, bool) or (isinstance(pin_value, int) and pin_value < 0):
                        errors.append(
                            f"display[{idx}]: data_pins[{pin_idx}] must be a valid non-negative GPIO"
                        )

            for pin_field in ('rd_pin', 'power_pin'):
                pin_value = display.get(pin_field)
                if isinstance(pin_value, bool) or (isinstance(pin_value, int) and pin_value < 0):
                    errors.append(
                        f"display[{idx}]: field '{pin_field}' must be a valid non-negative GPIO"
                    )

            if 'i80_pclk_hz' in display:
                pclk_hz = display.get('i80_pclk_hz')
                if isinstance(pclk_hz, bool) or not isinstance(pclk_hz, int) or pclk_hz <= 0:
                    errors.append(
                        f"display[{idx}]: i80_pclk_hz must be a positive integer"
                    )
        rotation_value = display.get('rotation_deg', display.get('rotation'))
        if rotation_value is not None:
            if isinstance(rotation_value, bool):
                errors.append(
                    f"display[{idx}]: rotation must be one of 0, 90, 180, 270"
                )
            else:
                try:
                    parsed_rotation = int(rotation_value)
                    if parsed_rotation not in (0, 90, 180, 270):
                        errors.append(
                            f"display[{idx}]: rotation {parsed_rotation} must be one of 0, 90, 180, 270"
                        )
                except (TypeError, ValueError):
                    errors.append(
                        f"display[{idx}]: rotation must be one of 0, 90, 180, 270"
                    )

        rotations = driver_trait(display.get('platform'), 'rotations')
        if rotations is not None and rotation_value is not None:
            if str(rotation_value).strip() not in [str(rotation) for rotation in rotations]:
                errors.append(
                    f"display[{idx}]: {display.get('platform')} rotation must be one of "
                    f"{', '.join(str(rotation) for rotation in rotations)}"
                )

        # Driver-owned fields (rotation_180_mode, ...) are declared by the
        # driver's manifest driver_params schema.
        errors += validate_driver_params(display, f'display[{idx}]', param_specs)
    else:
        errors += validate_fields(display, REQUIRED_DISPLAY_I2C_FIELDS, f'display[{idx}]')
        if 'i2c_address' in display:
            errors += validate_i2c_address(
                display['i2c_address'], f"display[{idx}].i2c_address"
            )
    return errors


def _validate_pixel_leds(config, manifests):
    """pixel_led entries."""
    errors = []
    for idx, pixel_led in enumerate(config.get('pixel_led', [])):
        errors += _validate_pixel_led(idx, pixel_led, manifests)
    return errors


def _validate_pixel_led(idx, pixel_led, manifests):
    """One pixel LED strip: count, pin, layout, mapping rules and defaults."""
    errors = []
    context = f'pixel_led[{idx}]'
    errors += validate_fields(pixel_led, REQUIRED_PIXEL_LED_FIELDS, context)
    platform = pixel_led.get('platform')
    max_led_count = resolve_pixel_led_max_count(manifests, platform)

    led_count = pixel_led.get('led_count')
    if isinstance(led_count, bool) or not isinstance(led_count, int):
        errors.append(f"{context}: led_count must be an integer in range 1..{max_led_count}")
    elif led_count < 1 or led_count > max_led_count:
        errors.append(
            f"{context}: led_count {led_count} outside allowed range 1..{max_led_count}"
        )
    else:
        data_pin = pixel_led.get('data_pin')
        if data_pin == 'GPIO_NUM_NC':
            errors.append(f"{context}: data_pin cannot be GPIO_NUM_NC")
        if isinstance(data_pin, bool) or (isinstance(data_pin, int) and data_pin < 0):
            errors.append(f"{context}: data_pin must be a valid non-negative GPIO")

        layout = normalize_pixel_led_layout(pixel_led.get('layout'))
        if pixel_led.get('layout') is not None and layout is None:
            errors.append(
                f"{context}: layout must be one of {list(VALID_PIXEL_LED_LAYOUTS)}"
            )
        elif layout == PIXEL_LED_LAYOUT_CORNERS_4 and led_count != 4:
            errors.append(
                f"{context}: layout corners_4 requires led_count == 4 (got {led_count})"
            )

        mapping_rules = pixel_led.get('mapping')
        if not isinstance(mapping_rules, list) or len(mapping_rules) == 0:
            errors.append(f"{context}: mapping must be a non-empty list")
            return errors

        for rule_idx, rule in enumerate(mapping_rules):
            errors += _validate_pixel_led_mapping_rule(context, rule_idx, rule, led_count)

        defaults = pixel_led.get('defaults')
        if defaults is not None:
            if not isinstance(defaults, dict):
                errors.append(f"{context}.defaults must be a mapping")
            else:
                if 'color_rgb' in defaults:
                    errors += validate_rgb_color(
                        defaults.get('color_rgb'),
                        f"{context}.defaults.color_rgb",
                    )
                if 'brightness' in defaults:
                    brightness = defaults.get('brightness')
                    if isinstance(brightness, bool) or not isinstance(brightness, int):
                        errors.append(
                            f"{context}.defaults.brightness must be an integer in range 0..100"
                        )
                    elif brightness < 0 or brightness > 100:
                        errors.append(
                            f"{context}.defaults.brightness {brightness} outside range 0..100"
                        )
                if 'enabled' in defaults and not isinstance(defaults.get('enabled'), bool):
                    errors.append(f"{context}.defaults.enabled must be a boolean")
    return errors


def _validate_pixel_led_mapping_rule(context, rule_idx, rule, led_count):
    """One pixel_led mapping rule (bool, threshold or fixed colour)."""
    errors = []
    rule_context = f"{context}.mapping[{rule_idx}]"
    if not isinstance(rule, dict):
        errors.append(f"{rule_context}: must be a mapping")
        return errors

    errors += validate_fields(rule, REQUIRED_PIXEL_LED_MAPPING_FIELDS, rule_context)

    source = normalize_pixel_led_mapping_source(rule.get('source'))
    if source is None:
        errors.append(
            f"{rule_context}: source must be one of "
            f"{list(VALID_PIXEL_LED_MAPPING_SOURCES)}"
        )

    mapping_type = normalize_pixel_led_mapping_type(rule.get('type'))
    if mapping_type is None:
        errors.append(
            f"{rule_context}: type must be one of {list(VALID_PIXEL_LED_MAPPING_TYPES)}"
        )

    led_start, led_end, led_errors = parse_pixel_led_led_range(
        rule.get('leds'), led_count, f"{rule_context}.leds"
    )
    errors += led_errors

    if mapping_type == PIXEL_LED_MAPPING_TYPE_BOOL:
        if 'on' in rule:
            errors += validate_grb_color(rule.get('on'), f"{rule_context}.on")
        else:
            errors.append(f"{rule_context}: missing required field 'on'")
        if 'off' in rule:
            errors += validate_grb_color(rule.get('off'), f"{rule_context}.off")
        else:
            errors.append(f"{rule_context}: missing required field 'off'")
    elif mapping_type == PIXEL_LED_MAPPING_TYPE_THRESHOLD:
        thresholds = rule.get('thresholds')
        if not isinstance(thresholds, list) or len(thresholds) == 0:
            errors.append(f"{rule_context}: thresholds must be a non-empty list")
        else:
            previous_max = None
            for step_idx, step in enumerate(thresholds):
                step_context = f"{rule_context}.thresholds[{step_idx}]"
                if not isinstance(step, dict):
                    errors.append(f"{step_context}: must be a mapping")
                    continue
                if 'max' not in step:
                    errors.append(f"{step_context}: missing required field 'max'")
                else:
                    max_value = step.get('max')
                    if isinstance(max_value, bool) or not isinstance(max_value, (int, float)):
                        errors.append(f"{step_context}.max: must be a number")
                    else:
                        max_value = float(max_value)
                        if previous_max is not None and max_value <= previous_max:
                            errors.append(
                                f"{step_context}.max: value {max_value} must be "
                                f"greater than previous threshold {previous_max}"
                            )
                        previous_max = max_value
                if 'color' in step:
                    errors += validate_grb_color(
                        step.get('color'), f"{step_context}.color"
                    )
                else:
                    errors.append(f"{step_context}: missing required field 'color'")
    elif mapping_type == PIXEL_LED_MAPPING_TYPE_FIXED:
        if 'color' in rule:
            errors += validate_grb_color(rule.get('color'), f"{rule_context}.color")
        else:
            errors.append(f"{rule_context}: missing required field 'color'")
    return errors


def _validate_pool(config):
    """pool.primary fields."""
    errors = []
    pool = config.get('pool', {})
    if pool and 'primary' in pool:
        errors += validate_fields(pool['primary'], REQUIRED_POOL_FIELDS, 'pool.primary')
    return errors


def _validate_web_ui(config, manifests):
    """The web_ui section; manifests list the dashboards and logos it may name."""
    errors = []
    web_ui = config.get('web_ui')
    if web_ui is not None:
        if not isinstance(web_ui, dict):
            errors.append("web_ui must be a mapping")
        else:
            errors += validate_fields(web_ui, REQUIRED_WEB_UI_FIELDS, 'web_ui')
            platform = web_ui.get('platform')
            if platform is not None and (
                not isinstance(platform, str) or platform.strip() == ''
            ):
                errors.append("web_ui.platform must be a non-empty string")
            if 'embed_dashboard' in web_ui and not isinstance(web_ui.get('embed_dashboard'), bool):
                errors.append("web_ui.embed_dashboard must be a boolean")
            for key, declared_by in (('dashboard_source', 'dashboards'), ('logo', 'dashboard_logos')):
                if key not in web_ui:
                    continue
                value = web_ui.get(key)
                allowed = manifest_values(manifests, declared_by)
                if not isinstance(value, str) or value.strip() == '':
                    errors.append(f"web_ui.{key} must be a non-empty string")
                elif allowed and value.strip() not in allowed:
                    errors.append(f"web_ui.{key} must be one of [{', '.join(allowed)}]")
    return errors


def _validate_wifi(config):
    """The wifi section."""
    errors = []
    wifi = config.get('wifi')
    if isinstance(wifi, dict) and 'mdns' in wifi and not isinstance(wifi.get('mdns'), bool):
        errors.append("wifi.mdns must be a boolean")
    if isinstance(wifi, dict) and 'ap_ssid_prefix' in wifi:
        prefix = wifi.get('ap_ssid_prefix')
        if not isinstance(prefix, str) or not WIFI_AP_SSID_PREFIX_PATTERN.match(prefix):
            errors.append(
                "wifi.ap_ssid_prefix must match [A-Za-z0-9] and be 1-12 characters "
                "(the SSID and BLE setup name are '<prefix>-XXXXXX')"
            )
    return errors


def _validate_bluetooth(config):
    """The bluetooth section."""
    errors = []
    bluetooth = config.get('bluetooth')
    if bluetooth is not None:
        if not isinstance(bluetooth, dict):
            errors.append("bluetooth must be a mapping")
        else:
            unknown_keys = sorted(set(bluetooth.keys()) - {'enabled'})
            if unknown_keys:
                errors.append(
                    "bluetooth has unknown keys: " + ', '.join(unknown_keys)
                )
            if 'enabled' in bluetooth and not isinstance(bluetooth.get('enabled'), bool):
                errors.append("bluetooth.enabled must be a boolean")
    return errors


def _validate_physical_ui(config):
    """physical_ui defaults, then its splash and its inputs."""
    errors = []
    physical_ui = config.get('physical_ui')
    if physical_ui is None:
        return errors
    if not isinstance(physical_ui, dict):
        errors.append("physical_ui must be a mapping")
        return errors
    errors += validate_fields(physical_ui, REQUIRED_PHYSICAL_UI_FIELDS, 'physical_ui')
    platform = physical_ui.get('platform')
    if platform is not None and (
        not isinstance(platform, str) or platform.strip() == ''
    ):
        errors.append("physical_ui.platform must be a non-empty string")

    if 'theme_default' in physical_ui:
        normalized_theme = normalize_physical_ui_theme(
            physical_ui.get('theme_default')
        )
        if normalized_theme is None:
            errors.append(
                "physical_ui.theme_default must be one of [dark, light]"
            )

    if 'clock_style_default' in physical_ui:
        normalized_clock_style = normalize_physical_ui_clock_style(
            physical_ui.get('clock_style_default')
        )
        if normalized_clock_style is None:
            errors.append(
                "physical_ui.clock_style_default must be one of [digital, analog]"
            )

    if 'idle_dim_default' in physical_ui and not isinstance(
        physical_ui.get('idle_dim_default'), bool
    ):
        errors.append("physical_ui.idle_dim_default must be true or false")

    if 'gamma_default' in physical_ui:
        normalized_gamma = normalize_physical_ui_gamma_default_tenths(
            physical_ui.get('gamma_default')
        )
        if normalized_gamma is None:
            errors.append(
                "physical_ui.gamma_default must be a number in range "
                "[1.0, 3.0] with step 0.1"
            )

    if 'color_temperature_default' in physical_ui:
        normalized_color_temp = normalize_physical_ui_color_temperature_default_kelvin(
            physical_ui.get('color_temperature_default')
        )
        if normalized_color_temp is None:
            errors.append(
                "physical_ui.color_temperature_default must be an integer Kelvin "
                "value in range [3000, 10000] with step 100"
            )
    errors += _validate_physical_ui_splash(physical_ui.get('splash'))
    errors += _validate_physical_ui_inputs(config, physical_ui.get('inputs', []))
    return errors


def _validate_physical_ui_splash(splash_cfg):
    """physical_ui.splash."""
    errors = []
    if splash_cfg is None:
        return errors
    if not isinstance(splash_cfg, dict):
        errors.append("physical_ui.splash must be a mapping")
    else:
        enabled_value = splash_cfg.get('enabled', False)
        if 'enabled' in splash_cfg and not isinstance(enabled_value, bool):
            errors.append("physical_ui.splash.enabled must be a boolean")
        splash_enabled = enabled_value if isinstance(enabled_value, bool) else False

        default_mode = (
            PHYSICAL_UI_SPLASH_MODE_ANIMATION
            if splash_enabled
            else PHYSICAL_UI_SPLASH_MODE_NONE
        )
        mode_value = splash_cfg.get('mode', default_mode)
        normalized_mode = normalize_physical_ui_splash_mode(mode_value)
        if normalized_mode is None:
            errors.append(
                "physical_ui.splash.mode must be one of [none, static, animation]"
            )
            normalized_mode = PHYSICAL_UI_SPLASH_MODE_NONE

        asset_value = splash_cfg.get('asset', '')
        if asset_value is not None and (
            not isinstance(asset_value, str) or asset_value.strip() == ''
        ):
            errors.append("physical_ui.splash.asset must be a non-empty string")

        if splash_enabled and normalized_mode != PHYSICAL_UI_SPLASH_MODE_NONE:
            if not isinstance(asset_value, str) or asset_value.strip() == '':
                errors.append(
                    "physical_ui.splash.asset must be set when splash is enabled"
                )

        if 'duration_ms' in splash_cfg:
            duration_ms = splash_cfg.get('duration_ms')
            if isinstance(duration_ms, bool) or not isinstance(duration_ms, int):
                errors.append("physical_ui.splash.duration_ms must be a non-negative integer")
            elif duration_ms < 0:
                errors.append("physical_ui.splash.duration_ms must be non-negative")

        if 'loop' in splash_cfg and not isinstance(splash_cfg.get('loop'), bool):
            errors.append("physical_ui.splash.loop must be a boolean")
    return errors


def _validate_physical_ui_inputs(config, input_devices):
    """physical_ui.inputs entries."""
    errors = []
    if input_devices is None:
        return errors
    if not isinstance(input_devices, list):
        errors.append("physical_ui.inputs must be a list")
        return errors
    for idx, input_device in enumerate(input_devices):
        errors += _validate_physical_ui_input(config, idx, input_device)
    return errors


def _validate_physical_ui_input(config, idx, input_device):
    """One input: name and platform, then the button or the touch fields."""
    errors = []
    context = f"physical_ui.inputs[{idx}]"
    if not isinstance(input_device, dict):
        errors.append(f"{context} must be a mapping")
        return errors
    input_platform = input_device.get('platform')
    if not isinstance(input_platform, str) or input_platform.strip() == '':
        errors.append(f"{context}.platform must be a non-empty string")
        return errors

    input_name = input_device.get('name')
    if not isinstance(input_name, str) or input_name.strip() == '':
        errors.append(f"{context}.name must be a non-empty string")

    input_kind = physical_ui_input_kind(input_platform)
    if input_kind not in PHYSICAL_UI_INPUT_KINDS:
        errors.append(
            f"{context}.platform '{input_platform}' is unsupported"
        )
        return errors

    input_board_fields = driver_trait(input_platform, 'board_fields', [])
    errors += validate_fields(
        input_device,
        REQUIRED_PHYSICAL_UI_INPUT_FIELDS + list(input_board_fields),
        context,
    )

    if input_kind == PHYSICAL_UI_INPUT_KIND_BUTTON:
        errors += _validate_button_input(context, input_device)
        return errors

    errors += _validate_touch_input(config, context, input_device, input_platform)
    return errors


def _validate_button_input(context, input_device):
    """A GPIO button: pin, pulls, actions and press timings."""
    errors = []
    input_pin = input_device.get('pin')
    if isinstance(input_pin, bool) or not isinstance(input_pin, (str, int)):
        errors.append(f"{context}.pin must be a GPIO string or integer")

    for bool_key in ('active_low', 'pull_up', 'pull_down'):
        if bool_key in input_device and not isinstance(input_device[bool_key], bool):
            errors.append(f"{context}.{bool_key} must be a boolean")

    for action_key in (
        'short_press_action',
        'long_press_action',
        'extra_long_press_action',
    ):
        action_value = input_device.get(action_key)
        normalized_action = normalize_physical_ui_input_action(action_value)
        if normalized_action is None:
            errors.append(
                f"{context}.{action_key} must be one of "
                f"[{PHYSICAL_UI_INPUT_ACTION_NONE}, "
                f"{PHYSICAL_UI_INPUT_ACTION_FACTORY_RESET}, "
                f"{PHYSICAL_UI_INPUT_ACTION_NEXT_SCREEN}, "
                f"{PHYSICAL_UI_INPUT_ACTION_PREVIOUS_SCREEN}, "
                f"{PHYSICAL_UI_INPUT_ACTION_WIFI_SETUP}]"
            )

    for u32_key in ('debounce_ms', 'poll_interval_ms', 'long_press_ms',
                    'extra_long_press_ms'):
        if u32_key in input_device:
            u32_value = input_device[u32_key]
            if isinstance(u32_value, bool) or not isinstance(u32_value, int):
                errors.append(f"{context}.{u32_key} must be a non-negative integer")
            elif u32_value < 0:
                errors.append(f"{context}.{u32_key} must be non-negative")

    if 'long_press_ms' in input_device and input_device['long_press_ms'] == 0:
        errors.append(f"{context}.long_press_ms must be greater than zero")
    if ('extra_long_press_ms' in input_device and
            input_device['extra_long_press_ms'] == 0):
        errors.append(f"{context}.extra_long_press_ms must be greater than zero")

    if ('long_press_ms' in input_device and
            'extra_long_press_ms' in input_device and
            isinstance(input_device['long_press_ms'], int) and
            isinstance(input_device['extra_long_press_ms'], int) and
            not isinstance(input_device['long_press_ms'], bool) and
            not isinstance(input_device['extra_long_press_ms'], bool) and
            input_device['extra_long_press_ms'] <= input_device['long_press_ms']):
        errors.append(
            f"{context}.extra_long_press_ms must be greater than long_press_ms"
        )
    return errors


def _validate_touch_input(config, context, input_device, input_platform):
    """A touch controller: bus, display mapping, fixed address, pins, flags and size."""
    errors = []
    i2c_bus = input_device.get('i2c_bus')
    if not isinstance(i2c_bus, str) or i2c_bus.strip() == '':
        errors.append(f"{context}.i2c_bus must be a non-empty string")

    display_name = input_device.get('display_name')
    if not isinstance(display_name, str) or display_name.strip() == '':
        errors.append(f"{context}.display_name must be a non-empty string")
    else:
        matching_displays = [
            display
            for display in config.get('display', [])
            if display.get('name') == display_name
        ]
        if len(matching_displays) != 1:
            errors.append(
                f"{context}.display_name must reference exactly one display"
            )
        else:
            mapped_display = matching_displays[0]
            if (
                mapped_display.get('width') != input_device.get('x_max')
                or mapped_display.get('height') != input_device.get('y_max')
            ):
                errors.append(
                    f"{context} dimensions must match display '{display_name}'"
                )

    fixed_input_address = driver_trait(input_platform, 'fixed_i2c_address')
    if 'i2c_address' in input_device and fixed_input_address is not None:
        i2c_address = input_device.get('i2c_address')
        if i2c_address != fixed_input_address:
            errors.append(
                f"{context}.i2c_address must be "
                f"{fixed_input_address:#04x} for {input_platform}"
            )

    for pin_key in ('reset_pin', 'interrupt_pin'):
        if pin_key in input_device:
            pin_value = input_device.get(pin_key)
            if isinstance(pin_value, bool) or not isinstance(pin_value, (str, int)):
                errors.append(f"{context}.{pin_key} must be a GPIO string or integer")

    for bool_key in ('reset_active_low', 'interrupt_active_low',
                     'swap_xy', 'mirror_x', 'mirror_y',
                     'gesture_mode', 'glove_mode', 'cover_mode', 'charger_mode'):
        if bool_key in input_device and not isinstance(input_device[bool_key], bool):
            errors.append(f"{context}.{bool_key} must be a boolean")

    for u16_key in ('x_max', 'y_max'):
        u16_value = input_device.get(u16_key)
        if isinstance(u16_value, bool) or not isinstance(u16_value, int):
            errors.append(f"{context}.{u16_key} must be a positive integer")
        elif u16_value <= 0:
            errors.append(f"{context}.{u16_key} must be greater than zero")

    if 'poll_interval_ms' in input_device:
        poll_interval_ms = input_device['poll_interval_ms']
        if isinstance(poll_interval_ms, bool) or not isinstance(poll_interval_ms, int):
            errors.append(f"{context}.poll_interval_ms must be a non-negative integer")
        elif poll_interval_ms < 0:
            errors.append(f"{context}.poll_interval_ms must be non-negative")
    return errors


def _validate_logging(config):
    """The logging section."""
    errors = []
    logging_cfg = config.get('logging')
    if logging_cfg is not None:
        if not isinstance(logging_cfg, dict):
            errors.append("logging must be a mapping")
        else:
            if 'tcp_mirror' in logging_cfg:
                tcp_mirror = logging_cfg['tcp_mirror']
                if not isinstance(tcp_mirror, dict):
                    errors.append("logging.tcp_mirror must be a mapping")
                else:
                    if 'enable' in tcp_mirror and not isinstance(tcp_mirror['enable'], bool):
                        errors.append("logging.tcp_mirror.enable must be a boolean")
                    if 'port' in tcp_mirror:
                        port = tcp_mirror['port']
                        if isinstance(port, bool) or not isinstance(port, int):
                            errors.append("logging.tcp_mirror.port must be an integer in range 1..65535")
                        elif port < TCP_PORT_MIN or port > TCP_PORT_MAX:
                            errors.append("logging.tcp_mirror.port must be in range 1..65535")
    return errors


def validate_board_config(config, manifests=None):
    """Validate board YAML against schema: one helper per section, errors in section order."""
    driver_specs = build_driver_spec_lookup(manifests)
    # driver_params schemas come from the given manifests, or from the
    # active (repo) manifests when a caller validates without any.
    param_specs = driver_specs if manifests else None

    errors = []
    errors += _validate_board_identity(config)
    errors += _validate_buses(config)
    errors += _validate_power_domains(config)
    errors += _validate_asics(config, param_specs)
    errors += _validate_mining_modes(config)
    errors += _validate_voltage_regulators(config, manifests, driver_specs, param_specs)
    errors += _validate_voltage_autotune(config, driver_specs)
    errors += _validate_thermal_sensors(config)
    errors += _validate_thermal_thresholds(config)
    errors += _validate_thermal_pid(config)
    errors += _validate_fans(config)
    errors += _validate_displays(config, param_specs)
    errors += _validate_pixel_leds(config, manifests)
    errors += _validate_pool(config)
    errors += _validate_web_ui(config, manifests)
    errors += _validate_wifi(config)
    errors += _validate_bluetooth(config)
    errors += _validate_physical_ui(config)
    errors += _validate_logging(config)
    return errors


# =============================================================================
# Cross-cutting Validations
# =============================================================================

def collect_gpio_pins(board_config):
    """Collect all GPIO pin assignments from board YAML, returns list of (pin, usage)."""
    pins = []
    for bus in board_config.get('i2c', {}).get('buses', []):
        pins.append((bus['sda'], f"i2c.{bus['id']}.sda"))
        pins.append((bus['scl'], f"i2c.{bus['id']}.scl"))

    for bus in board_config.get('uart', {}).get('buses', []):
        pins.append((bus['tx'], f"uart.{bus['id']}.tx"))
        pins.append((bus['rx'], f"uart.{bus['id']}.rx"))

    for asic in board_config.get('asic', []):
        if 'reset_pin' in asic:
            pins.append((asic['reset_pin'], f"asic.{asic['name']}.reset_pin"))
        if 'mode_pin' in asic:
            pins.append((asic['mode_pin'], f"asic.{asic['name']}.mode_pin"))

    for _, _, _, _, vr in iter_voltage_regulators(board_config):
        if 'enable_pin' in vr:
            pins.append((vr['enable_pin'], f"vr.{vr['name']}.enable_pin"))
        if 'power_good_pin' in vr:
            pins.append((vr['power_good_pin'], f"vr.{vr['name']}.power_good_pin"))

    for fan in board_config.get('thermal', {}).get('fans', []):
        if 'pwm_pin' in fan:
            pins.append((fan['pwm_pin'], f"fan.{fan['name']}.pwm_pin"))
        if fan.get('tach_pin') and str(fan['tach_pin']) != 'GPIO_NUM_NC':
            pins.append((fan['tach_pin'], f"fan.{fan['name']}.tach_pin"))
        if fan.get('tach_pin_2') and str(fan['tach_pin_2']) != 'GPIO_NUM_NC':
            pins.append((fan['tach_pin_2'], f"fan.{fan['name']}.tach_pin_2"))

    for display in board_config.get('display', []):
        if not is_spi_display_platform(display.get('platform')):
            continue
        interface = parse_display_interface(display.get('interface'), 'spi')
        if interface == 'i80':
            for pin_field in ('dc_pin', 'cs_pin', 'wr_pin', 'rd_pin', 'power_pin',
                              'reset_pin', 'backlight_pin'):
                if pin_field in display:
                    pins.append((display[pin_field], f"display.{display['name']}.{pin_field}"))
            for idx, data_pin in enumerate(display.get('data_pins', [])):
                pins.append((data_pin, f"display.{display['name']}.data_pins[{idx}]"))
        else:
            for pin_field in ('mosi_pin', 'miso_pin', 'sclk_pin', 'dc_pin', 'cs_pin',
                              'reset_pin', 'backlight_pin', 'te_pin'):
                if pin_field in display:
                    pins.append((display[pin_field], f"display.{display['name']}.{pin_field}"))

    for pixel_led in board_config.get('pixel_led', []):
        if 'data_pin' in pixel_led:
            pins.append(
                (pixel_led['data_pin'], f"pixel_led.{pixel_led.get('name', 'unknown')}.data_pin")
            )

    physical_ui = board_config.get('physical_ui', {})
    if isinstance(physical_ui, dict):
        for idx, input_device in enumerate(physical_ui.get('inputs', [])):
            if not isinstance(input_device, dict):
                continue
            input_name = input_device.get('name', f'input_{idx}')
            if 'pin' in input_device:
                pins.append((input_device['pin'], f"physical_ui.inputs.{input_name}.pin"))
            if 'reset_pin' in input_device:
                pins.append(
                    (input_device['reset_pin'], f"physical_ui.inputs.{input_name}.reset_pin")
                )
            if 'interrupt_pin' in input_device:
                pins.append(
                    (input_device['interrupt_pin'], f"physical_ui.inputs.{input_name}.interrupt_pin")
                )

    return pins


def _normalize_gpio_key(pin):
    """Normalize a GPIO pin value to a canonical numeric string for conflict detection.

    Handles integer pins, "GPIO5", and "GPIO_NUM_5" forms — all map to "5".
    Returns None for GPIO_NUM_NC (not-connected sentinel).
    """
    if isinstance(pin, int):
        return str(pin)
    s = str(pin)
    if s == "GPIO_NUM_NC":
        return None
    if s.startswith("GPIO_NUM_"):
        return s[len("GPIO_NUM_"):]
    if s.startswith("GPIO"):
        return s[len("GPIO"):]
    return s


def validate_gpio_conflicts(board_config):
    """Check for GPIO pins used by multiple components."""
    errors = []
    pins = collect_gpio_pins(board_config)
    seen = {}
    for pin, usage in pins:
        key = _normalize_gpio_key(pin)
        if key is None:
            continue  # GPIO_NUM_NC — not a real pin
        if key in seen:
            errors.append(f"GPIO conflict: {key} used by {seen[key]} and {usage}")
        else:
            seen[key] = usage
    return errors


def fan_channel_count(platform):
    """PWM channels a fan driver serves behind one I2C address (manifest fan_channels, default 1)."""
    channels = driver_trait(platform, 'fan_channels', 1)
    if isinstance(channels, bool) or not isinstance(channels, int) or channels < 1:
        return 1
    return channels


def validate_i2c_conflicts(board_config, manifests=None):
    """Check for duplicate I2C addresses on the same bus.

    A sensor+fan pair at the same address is allowed (combo chip like EMC2101).
    Fan-only sharing is allowed for known multi-channel fan controllers.
    Any other collision (e.g., VR + sensor, two VRs, display + fan) is flagged.
    """
    errors = []
    buses = {}
    fan_platforms = {}
    driver_specs = build_driver_spec_lookup(manifests)

    for _, _, _, _, vr in iter_voltage_regulators(board_config):
        if 'i2c_bus' not in vr:
            continue
        spec = driver_specs.get(vr.get('platform'), {})
        i2c_address = vr.get('i2c_address', spec.get('fixed_i2c_address'))
        if i2c_address is None:
            continue
        key = (vr['i2c_bus'], i2c_address)
        buses.setdefault(key, []).append(f"vr.{vr['name']}")

    for domain in board_config.get('power_domain', []):
        if 'i2c_bus' not in domain or 'i2c_address' not in domain:
            continue
        key = (domain['i2c_bus'], domain['i2c_address'])
        buses.setdefault(key, []).append(f"power_domain.{domain['name']}")

    for sensor in board_config.get('thermal', {}).get('sensors', []):
        key = (sensor['i2c_bus'], sensor['i2c_address'])
        buses.setdefault(key, []).append(f"sensor.{sensor['name']}")

    for fan in board_config.get('thermal', {}).get('fans', []):
        if 'i2c_bus' not in fan or 'i2c_address' not in fan:
            continue
        key = (fan['i2c_bus'], fan['i2c_address'])
        buses.setdefault(key, []).append(f"fan.{fan['name']}")
        fan_platforms.setdefault(key, set()).add(fan.get('platform'))

    for display in board_config.get('display', []):
        if 'i2c_bus' not in display or 'i2c_address' not in display:
            continue
        key = (display['i2c_bus'], display['i2c_address'])
        buses.setdefault(key, []).append(f"display.{display['name']}")

    physical_ui = board_config.get('physical_ui', {})
    if isinstance(physical_ui, dict):
        for idx, input_device in enumerate(physical_ui.get('inputs', [])):
            if not isinstance(input_device, dict):
                continue
            input_platform = input_device.get('platform')
            if not is_touch_input_platform(input_platform):
                continue
            i2c_bus = input_device.get('i2c_bus')
            if i2c_bus is None:
                continue
            i2c_address = input_device.get(
                'i2c_address', physical_ui_input_default_i2c_address(input_platform))
            input_name = input_device.get('name', f'input_{idx}')
            key = (i2c_bus, i2c_address)
            buses.setdefault(key, []).append(f"physical_ui_input.{input_name}")

    for (bus, addr), users in buses.items():
        if len(users) <= 1:
            continue
        # Allow exactly one sensor + one fan at the same address (combo chip)
        types = [u.split('.')[0] for u in users]
        is_combo = (sorted(types) == ['fan', 'sensor'] and len(users) == 2)
        # Allow fan-only sharing for multi-channel fan controllers (manifest
        # fan_channels > 1). Example: EMC2302 has two channels and is modeled as
        # two fan entries on the same I2C address with different pwm_channel values.
        platforms = fan_platforms.get((bus, addr), set())
        is_multi_channel_fan = (
            len(users) >= 2
            and all(t == 'fan' for t in types)
            and len(platforms) == 1
            and fan_channel_count(next(iter(platforms))) > 1
        )
        if not is_combo and not is_multi_channel_fan:
            errors.append(
                f"I2C conflict: bus={bus} addr={hex(addr)} shared by {', '.join(users)}"
            )
    return errors


def validate_uart_bus_references(board_config):
    """Verify that all ASIC uart_bus references point to declared UART buses."""
    errors = []
    uart_bus_ids = set()
    for bus in board_config.get('uart', {}).get('buses', []):
        uart_bus_ids.add(bus['id'])

    for idx, asic in enumerate(board_config.get('asic', [])):
        bus_ref = asic.get('uart_bus')
        if bus_ref and bus_ref not in uart_bus_ids:
            errors.append(
                f"asic[{idx}]: uart_bus '{bus_ref}' not found in uart.buses"
            )
    return errors


def validate_asic_defaults_vs_manifest(board_config, manifests):
    """Validate board ASIC defaults fall within manifest-declared ranges."""
    errors = []
    driver_specs = build_driver_spec_lookup(manifests)

    for idx, asic in enumerate(board_config.get('asic', [])):
        platform = asic.get('platform')
        spec = driver_specs.get(platform)
        if spec is None:
            continue  # validate_driver_availability handles missing platforms

        freq_range = spec.get('frequency_range')
        if freq_range:
            freq = asic.get('default_frequency')
            if freq is not None and (freq < freq_range[0] or freq > freq_range[1]):
                errors.append(
                    f"asic[{idx}]: default_frequency {freq} MHz outside "
                    f"{platform} range [{freq_range[0]}, {freq_range[1]}]"
                )

        volt_range = spec.get('voltage_range')
        if volt_range:
            volt = asic.get('default_voltage')
            if volt is not None and (volt < volt_range[0] or volt > volt_range[1]):
                errors.append(
                    f"asic[{idx}]: default_voltage {volt} mV outside "
                    f"{platform} range [{volt_range[0]}, {volt_range[1]}]"
                )

    return errors


def validate_vr_config_vs_manifest(board_config, manifests):
    """Validate board VR config against manifest-declared capabilities."""
    errors = []
    driver_specs = build_driver_spec_lookup(manifests)

    for _, _, _, vr_context, vr in iter_voltage_regulators(board_config):
        platform = vr.get('platform')
        spec = driver_specs.get(platform)
        if spec is None:
            continue  # validate_driver_availability handles missing platforms
        fixed_i2c_address = spec.get('fixed_i2c_address')
        if fixed_i2c_address is not None and 'i2c_address' in vr:
            errors.append(
                f"{vr_context}: i2c_address is fixed by manifest for "
                f"{platform}; omit field from board YAML"
            )
        if spec.get('limits_source') == 'board':
            continue

        # Check board voltage_range fits within at least one manifest range
        manifest_ranges = spec.get('voltage_ranges')
        board_range = vr.get('voltage_range')
        if manifest_ranges and board_range and len(board_range) == 2:
            fits = False
            for mr in manifest_ranges:
                if board_range[0] >= mr[0] and board_range[1] <= mr[1]:
                    fits = True
                    break
            if not fits:
                range_strs = ', '.join(f'[{r[0]}, {r[1]}]' for r in manifest_ranges)
                errors.append(
                    f"{vr_context}: voltage_range "
                    f"[{board_range[0]}, {board_range[1]}] does not fit within "
                    f"any {platform} range ({range_strs})"
                )

        # Check board current_limit ≤ manifest max_current
        max_current = spec.get('max_current')
        current_limit = vr.get('current_limit')
        if max_current and current_limit and current_limit > max_current:
            errors.append(
                f"{vr_context}: current_limit {current_limit} mA "
                f"exceeds {platform} max_current {max_current} mA"
            )

    return errors


def validate_voltage_default_source(board_config):
    """Enforce a single default voltage source under asic[].default_voltage."""
    errors = []
    asics = board_config.get('asic', [])
    vrs = get_hash_engine_voltage_regulators(board_config)

    if vrs and not asics:
        errors.append(
            "voltage_regulator requires asic[0].default_voltage "
            "as the single startup voltage source"
        )

    for role, _, _, vr_context, vr in iter_voltage_regulators(board_config):
        if role != VR_ROLE_HASH_ENGINE:
            continue
        if 'default_voltage' in vr:
            errors.append(
                f"{vr_context}: default_voltage is not supported; "
                "use asic[0].default_voltage"
            )

    return errors


def collect_active_platforms(board_config):
    """Collect all platform strings from board YAML."""
    platforms = set()
    for power_domain in board_config.get('power_domain', []):
        platforms.add(power_domain['platform'])
    for asic in board_config.get('asic', []):
        platforms.add(asic['platform'])
    for _, _, _, _, vr in iter_voltage_regulators(board_config):
        platforms.add(vr['platform'])
    for sensor in board_config.get('thermal', {}).get('sensors', []):
        platforms.add(sensor['platform'])
    for fan in board_config.get('thermal', {}).get('fans', []):
        platforms.add(fan['platform'])
    for display in board_config.get('display', []):
        platforms.add(display['platform'])
    for pixel_led in board_config.get('pixel_led', []):
        platforms.add(pixel_led['platform'])
    physical_ui = board_config.get('physical_ui', {})
    if isinstance(physical_ui, dict):
        for input_device in physical_ui.get('inputs', []):
            if isinstance(input_device, dict) and isinstance(input_device.get('platform'), str):
                platforms.add(input_device['platform'])
    return platforms


def missing_drivers(board_config, manifests):
    """The platforms the board names that no manifest declares, sorted."""
    return sorted(collect_active_platforms(board_config) - set(build_driver_spec_lookup(manifests)))


def validate_driver_availability(board_config, manifests):
    """Verify each platform in board YAML has a corresponding manifest driver."""
    return [f"Board references platform '{platform}' but no manifest declares this driver"
            for platform in missing_drivers(board_config, manifests)]


def drop_unprovided_parts(board_config, manifests):
    """The board without the user-interface parts no source root provides, and their names.

    A miner works without displays, LEDs, inputs, an on-device UI and a dashboard, so a
    board file may name parts that only a product's source root has. Every other driver is
    required (validate_driver_availability()).
    """
    known = build_driver_spec_lookup(manifests)
    config = dict(board_config)
    left_out = []

    def provided(section, entries):
        kept = []
        for entry in entries:
            if isinstance(entry, dict) and isinstance(entry.get('platform'), str) \
                    and entry['platform'] not in known:
                left_out.append(f"{section} {entry['platform']}")
            else:
                kept.append(entry)
        return kept

    for section in ('display', 'pixel_led'):
        if isinstance(config.get(section), list):
            config[section] = provided(section, config[section])
    physical_ui = config.get('physical_ui')
    if isinstance(physical_ui, dict):
        if isinstance(physical_ui.get('inputs'), list):
            config['physical_ui'] = dict(physical_ui, inputs=provided('input', physical_ui['inputs']))
        if 'physical_ui' not in provided_types(manifests):
            left_out.append(f"on-device UI {physical_ui.get('platform')}")
    if should_embed_web_ui_dashboard(config) and not manifest_values(manifests, 'dashboards'):
        left_out.append('web dashboard')
    return config, left_out


def topological_sort(manifests):
    """Topological sort of init phases based on manifest dependencies.

    Only includes phases that explicitly participate in the init loop:
    - Phases from driver init_phase declarations
    - Phases from provides entries with init_after declarations

    Components without these (core, hal, pool) are excluded since they
    are initialized separately outside the component init loop.

    Returns ordered list of init phase strings (ComponentRegistry type tags).
    """
    # Collect phases and their dependencies
    phase_deps = {}  # phase -> set of phases it depends on

    for m in manifests.values():
        # Driver-level: init_phase + init_after
        for driver in m.get('drivers', {}).values():
            phase = driver.get('init_phase')
            if phase:
                phase_deps.setdefault(phase, set())
                for dep in driver.get('init_after', []):
                    phase_deps[phase].add(dep)

        # Provides-level: entries with init_after participate in init loop
        for prov in m.get('provides', []):
            if 'init_after' in prov:
                phase = prov['type']
                phase_deps.setdefault(phase, set())
                for dep in prov['init_after']:
                    phase_deps[phase].add(dep)

    # Validate: all dependencies must reference known phases
    all_phases = set(phase_deps.keys())
    for phase, deps in phase_deps.items():
        for dep in deps:
            if dep not in all_phases:
                return None, (f"Phase '{phase}' depends on '{dep}' "
                              f"but no manifest declares init phase '{dep}'")

    # Kahn's algorithm for topological sort
    in_degree = {p: 0 for p in all_phases}
    dependents = {p: [] for p in all_phases}
    for phase, deps in phase_deps.items():
        for dep in deps:
            dependents[dep].append(phase)
            in_degree[phase] += 1

    queue = sorted([p for p in all_phases if in_degree[p] == 0])
    result = []

    while queue:
        node = queue.pop(0)
        result.append(node)
        for dependent in dependents[node]:
            in_degree[dependent] -= 1
            if in_degree[dependent] == 0:
                queue.append(dependent)
        queue.sort()

    if len(result) != len(all_phases):
        missing = all_phases - set(result)
        return None, f"Dependency cycle detected involving: {', '.join(sorted(missing))}"

    return result, None


# =============================================================================
# Code Generation: board_config.h / board_config.cpp
# =============================================================================

def cpp_escape(value):
    """Escape a string for safe embedding in a C++ string literal."""
    s = str(value)
    s = s.replace('\\', '\\\\')
    s = s.replace('"',  '\\"')
    s = s.replace('\n', '\\n')
    s = s.replace('\r', '\\r')
    s = s.replace('\t', '\\t')
    s = s.replace('\0', '\\0')
    result = []
    for ch in s:
        if ord(ch) < 0x20 and ch not in ('\n', '\r', '\t'):
            result.append(f'\\x{ord(ch):02x}')
        else:
            result.append(ch)
    return ''.join(result)


def parse_gpio_pin(pin_str):
    """Convert GPIO pin string to ESP-IDF GPIO number."""
    if isinstance(pin_str, str):
        if pin_str == "GPIO_NUM_NC":
            return "GPIO_NUM_NC"
        if pin_str.startswith("GPIO_NUM_"):
            return pin_str
        if pin_str.startswith("GPIO"):
            return f"GPIO_NUM_{pin_str[4:]}"
    return str(pin_str)


def parse_spi_host(host_value):
    """Convert board SPI host field to ESP-IDF spi_host_device_t constant."""
    if isinstance(host_value, bool):
        return "SPI2_HOST"
    if isinstance(host_value, int):
        if host_value == 3:
            return "SPI3_HOST"
        return "SPI2_HOST"
    if isinstance(host_value, str):
        host = host_value.strip().upper()
        if host in ('SPI3_HOST', 'SPI3', '3'):
            return "SPI3_HOST"
        if host in ('SPI2_HOST', 'SPI2', '2'):
            return "SPI2_HOST"
    return "SPI2_HOST"


def detect_tls(url):
    """Detect TLS from URL scheme."""
    return 'true' if url.startswith(('stratum+ssl://', 'stratum+tls://')) else 'false'


def parse_u32(value, default=0):
    """Parse optional unsigned integer values from YAML with safe fallback."""
    try:
        parsed = int(value)
    except (TypeError, ValueError):
        return int(default)
    if parsed < 0:
        return 0
    return parsed


def parse_f32(value, default=0.0):
    """Parse optional floating point values from YAML with safe fallback."""
    try:
        return float(value)
    except (TypeError, ValueError):
        return float(default)


def parse_bool(value, default=False):
    """Parse optional boolean values from YAML with safe fallback."""
    if isinstance(value, bool):
        return value
    if isinstance(value, int):
        return value != 0
    if isinstance(value, str):
        normalized = value.strip().lower()
        if normalized in ('1', 'true', 'yes', 'on'):
            return True
        if normalized in ('0', 'false', 'no', 'off'):
            return False
    return bool(default)


def parse_i32(value, default=0):
    """Parse optional signed integer values from YAML with safe fallback."""
    try:
        return int(value)
    except (TypeError, ValueError):
        return int(default)


def parse_physical_ui_input_action_cpp(value):
    """Convert physical UI input action token to BoardConfig enum literal."""
    normalized = normalize_physical_ui_input_action(value)
    if normalized == PHYSICAL_UI_INPUT_ACTION_FACTORY_RESET:
        return "PhysicalUiInputAction::FactoryReset"
    if normalized == PHYSICAL_UI_INPUT_ACTION_NEXT_SCREEN:
        return "PhysicalUiInputAction::NextScreen"
    if normalized == PHYSICAL_UI_INPUT_ACTION_PREVIOUS_SCREEN:
        return "PhysicalUiInputAction::PreviousScreen"
    if normalized == PHYSICAL_UI_INPUT_ACTION_WIFI_SETUP:
        return "PhysicalUiInputAction::WifiSetup"
    return "PhysicalUiInputAction::None"


def parse_physical_ui_splash_mode_cpp(value):
    """Convert physical UI splash mode token to BoardConfig enum literal."""
    normalized = normalize_physical_ui_splash_mode(value)
    if normalized == PHYSICAL_UI_SPLASH_MODE_STATIC:
        return "PhysicalUiSplashMode::Static"
    if normalized == PHYSICAL_UI_SPLASH_MODE_ANIMATION:
        return "PhysicalUiSplashMode::Animation"
    return "PhysicalUiSplashMode::None"


def resolve_default_mining_frequency_mhz(board_config, fallback=0):
    """Resolve board startup frequency from mining mode defaults or ASIC defaults."""
    default_mode_id = resolve_default_mining_mode_id(board_config)
    preset = find_mining_mode_preset(board_config, default_mode_id)
    if preset is not None:
        return parse_u32(preset.get('frequency_mhz', fallback), fallback)

    asics = board_config.get('asic', [])
    if asics:
        return parse_u32(asics[0].get('default_frequency', fallback), fallback)
    return parse_u32(fallback, 0)


def resolve_default_mining_voltage_mv(board_config, fallback=0):
    """Resolve board startup voltage from mining mode defaults or ASIC defaults."""
    default_mode_id = resolve_default_mining_mode_id(board_config)
    preset = find_mining_mode_preset(board_config, default_mode_id)
    if preset is not None:
        return parse_u32(preset.get('voltage_mv', fallback), fallback)

    asics = board_config.get('asic', [])
    if asics:
        return parse_u32(asics[0].get('default_voltage', fallback), fallback)
    return parse_u32(fallback, 0)


def resolve_default_trim_steps(board_config, fallback=0):
    """Resolve default VID trim steps from the first voltage-adjustable VR."""
    vrs = get_hash_engine_voltage_regulators(board_config)
    trim_steps = parse_i32(fallback, fallback)
    for vr in vrs:
        if is_gpio_only_vr_platform(vr.get('platform')):
            continue
        trim_steps = parse_i32(vr.get('trim_steps', fallback), fallback)
        break

    if trim_steps < -63:
        return -63
    if trim_steps > 63:
        return 63
    return trim_steps


def resolve_default_vr_switching_frequency_khz(board_config, fallback=0):
    """Resolve VR switching frequency default from the first adjustable VR."""
    default_mode_id = resolve_default_mining_mode_id(board_config)
    preset = find_mining_mode_preset(board_config, default_mode_id)
    if preset is not None and 'vr_frequency_khz' in preset:
        return parse_u32(preset.get('vr_frequency_khz', fallback), fallback)

    vrs = get_hash_engine_voltage_regulators(board_config)
    switching_frequency_khz = parse_u32(fallback, fallback)
    for vr in vrs:
        if is_gpio_only_vr_platform(vr.get('platform')):
            continue
        switching_frequency_khz = parse_u32(
            vr.get('default_switching_frequency_khz', fallback), fallback
        )
        break
    return switching_frequency_khz


def resolve_default_vr_slew_rate_uv_per_us(board_config, fallback=0):
    """Resolve VR slew-rate default from the first adjustable VR."""
    vrs = get_hash_engine_voltage_regulators(board_config)
    slew_rate_uv_per_us = parse_u32(fallback, fallback)
    for vr in vrs:
        if is_gpio_only_vr_platform(vr.get('platform')):
            continue
        slew_rate_mv_per_us = parse_f32(vr.get('default_slew_rate_mv_per_us', 0.0), 0.0)
        if slew_rate_mv_per_us > 0.0:
            slew_rate_uv_per_us = int(round(slew_rate_mv_per_us * 1000.0))
        break
    return slew_rate_uv_per_us


def resolve_fan_speed_bounds(board_config, default_min=20, default_max=100):
    """Resolve conservative controller fan bounds from board fan configs."""
    fans = board_config.get('thermal', {}).get('fans', [])
    if not fans:
        return (int(default_min), int(default_max))

    min_speed = parse_u32(fans[0].get('min_speed', default_min), default_min)
    max_speed = parse_u32(fans[0].get('max_speed', default_max), default_max)
    for fan in fans[1:]:
        fan_min = parse_u32(fan.get('min_speed', default_min), default_min)
        fan_max = parse_u32(fan.get('max_speed', default_max), default_max)
        if fan_min > min_speed:
            min_speed = fan_min
        if fan_max < max_speed:
            max_speed = fan_max

    if min_speed > max_speed:
        min_speed = max_speed
    return (int(min_speed), int(max_speed))


def compute_thermal_device_pairs(config):
    """One row per physical thermal device: (platform, sensor index, fan index).

    A sensor and a fan describe the same device (a combo chip such as the EMC2101) when they share a
    platform, an I2C bus and an address; every other sensor or fan is a device of its own. The board
    tables are static, so the join happens here and the firmware just walks the result.
    """
    thermal = config.get('thermal', {})
    sensors = thermal.get('sensors', [])
    fans = thermal.get('fans', [])

    rows = []
    paired_fans = set()
    for si, sensor in enumerate(sensors):
        fan_index = None
        for fi, fan in enumerate(fans):
            if (fi not in paired_fans
                    and fan.get('platform') == sensor.get('platform')
                    and fan.get('i2c_bus') is not None
                    and fan.get('i2c_bus') == sensor.get('i2c_bus')
                    and fan.get('i2c_address') == sensor.get('i2c_address')):
                fan_index = fi
                paired_fans.add(fi)
                break
        rows.append((sensor.get('platform'), si, fan_index))
    for fi, fan in enumerate(fans):
        if fi not in paired_fans:
            rows.append((fan.get('platform'), None, fi))
    return rows


def driver_param_default_storage(param):
    """C type of a driver_params struct member when the schema names none."""
    if param.get('type') == 'enum':
        return 'uint8_t'
    if param.get('type') == 'f32':
        return 'float'
    return 'uint32_t'


def driver_params_struct_name(platform):
    """CamelCase struct name for a driver's params block (a3197 -> A3197Params)."""
    return ''.join(part.capitalize() for part in platform.split('_')) + 'Params'


def iter_driver_param_instances(config):
    """Yield every board entry that can carry driver_params (asic, VR, display)."""
    for asic in config.get('asic', []) or []:
        yield asic
    for _, _, _, _, vr in iter_voltage_regulators(config):
        yield vr
    for display in config.get('display', []) or []:
        yield display


def generate_driver_params_header(config, manifests):
    """Generate driver_params.h: per-driver param structs keyed by instance name.

    Every driver whose manifest declares driver_params gets its struct and a find function (so the
    driver compiles on every board); the table holds only this board's instances. Only the owning
    driver's factory reads its block.
    """
    specs = build_driver_spec_lookup(manifests)

    out = "/**\n"
    out += " * @file driver_params.h\n"
    out += " * @brief Driver-owned board parameters (GENERATED - DO NOT EDIT)\n"
    out += " *\n"
    out += " * Generated by: build_pipeline.py\n"
    out += " */\n\n"
    out += "#pragma once\n\n"
    out += "#include <cstdint>\n"
    out += "#include <cstring>\n\n"
    out += "namespace BoardConfig {\n"

    for platform in sorted(specs):
        schema = driver_params_schema(specs.get(platform))
        if not schema:
            continue
        struct_name = driver_params_struct_name(platform)

        out += f"\nstruct {struct_name} {{\n"
        out += "    const char* instance_name;\n"
        for param in schema:
            member = param.get('field', param.get('name'))
            storage = param.get('storage', driver_param_default_storage(param))
            if param.get('type') == 'enum':
                canonical = {}
                for token, enum_value in param.get('values', {}).items():
                    canonical.setdefault(enum_value, token)
                tokens = ', '.join(f"{canonical[v]}={v}" for v in sorted(canonical))
                out += f"    {storage} {member};  ///< {tokens}\n"
            else:
                out += f"    {storage} {member};\n"
        out += "};\n\n"

        instances = [entry for entry in iter_driver_param_instances(config)
                     if entry.get('platform') == platform]
        if instances:
            out += f"inline constexpr {struct_name} k{struct_name}[] = {{\n"
            for entry in instances:
                out += "    {\n"
                out += f"        .instance_name = \"{cpp_escape(entry['name'])}\",\n"
                for param in schema:
                    member = param.get('field', param.get('name'))
                    value = parse_driver_param_value(param, entry.get(param.get('name')))
                    if param.get('type') == 'f32':
                        value = f"{value!r}f"
                    out += f"        .{member} = {value},\n"
                out = out[:-2] + "\n    },\n"
            out += "};\n\n"
            out += (f"inline const {struct_name}* find{struct_name}"
                    "(const char* instance_name)\n")
            out += "{\n"
            out += "    if (instance_name == nullptr)\n"
            out += "    {\n"
            out += "        return nullptr;\n"
            out += "    }\n"
            out += f"    for (const {struct_name} &entry : k{struct_name})\n"
            out += "    {\n"
            out += "        if (std::strcmp(entry.instance_name, instance_name) == 0)\n"
            out += "        {\n"
            out += "            return &entry;\n"
            out += "        }\n"
            out += "    }\n"
            out += "    return nullptr;\n"
            out += "}\n"
        else:
            out += (f"inline const {struct_name}* find{struct_name}"
                    "(const char* instance_name)\n")
            out += "{\n"
            out += "    (void)instance_name;\n"
            out += "    return nullptr;\n"
            out += "}\n"

    out += "\n} // namespace BoardConfig\n"
    return out


def generate_board_capacity_constants(config):
    """Generate board capacity constants."""
    i2c_count = len(config.get('i2c', {}).get('buses', []))
    uart_count = len(config.get('uart', {}).get('buses', []))
    power_domain_count = len(config.get('power_domain', []))
    asic_count = len(config.get('asic', []))
    hash_vr_count = len(get_hash_engine_voltage_regulators(config))
    aux_vr_count = len(get_voltage_regulator_groups(config)[VR_ROLE_AUXILIARY])
    vr_count = hash_vr_count + aux_vr_count
    temp_sensor_count = len(config.get('thermal', {}).get('sensors', []))
    fan_count = len(config.get('thermal', {}).get('fans', []))
    thermal_device_count = len(compute_thermal_device_pairs(config))
    display_count = len(config.get('display', []))
    thermal_threshold_count = len(config.get('thermal', {}).get('thresholds', []))
    pixel_led_count = len(config.get('pixel_led', []))
    pixel_led_max_leds_per_string = resolve_pixel_led_string_capacity(config)
    physical_ui = config.get('physical_ui', {})
    if not isinstance(physical_ui, dict):
        physical_ui = {}
    physical_ui_input_count = len(
        [entry for entry in physical_ui.get('inputs', []) if isinstance(entry, dict)]
    )
    physical_ui_touch_count = len([
        entry for entry in physical_ui.get('inputs', [])
        if isinstance(entry, dict) and is_touch_input_platform(entry.get('platform'))
    ])
    logging_cfg = config.get('logging', {})
    if not isinstance(logging_cfg, dict):
        logging_cfg = {}
    tcp_mirror_cfg = logging_cfg.get('tcp_mirror', {})
    if not isinstance(tcp_mirror_cfg, dict):
        tcp_mirror_cfg = {}
    telemetry_count = 1 if tcp_mirror_cfg.get('enable', False) is True else 0

    bluetooth_count = 1 if is_bluetooth_enabled(config) else 0

    component_entry_count = (
        vr_count + power_domain_count + asic_count +
        temp_sensor_count + fan_count + vr_count + asic_count + 1 +
        1 + 1 + display_count + pixel_led_count +
        (1 if pixel_led_count > 0 else 0) + physical_ui_input_count +
        physical_ui_touch_count +
        1 + (1 if display_count > 0 else 0) + 1 + telemetry_count + bluetooth_count
    )
    thermal_sensor_capacity = max(1, temp_sensor_count + vr_count + asic_count)
    thermal_fan_capacity = max(1, fan_count)
    thermal_zone_capacity = max(
        1, thermal_threshold_count + temp_sensor_count + vr_count + asic_count
    )
    def has_gpio_pin(value):
        if value is None:
            return False
        text = str(value).strip()
        return text not in ('', 'GPIO_NUM_NC', 'GPIO_NC', '-1')

    gpio_capacity = (i2c_count * 2) + (uart_count * 2)
    for fan in config.get('thermal', {}).get('fans', []):
        if isinstance(fan, dict):
            if has_gpio_pin(fan.get('pwm_pin')):
                gpio_capacity += 1
            if has_gpio_pin(fan.get('tach_pin')):
                gpio_capacity += 1
            if has_gpio_pin(fan.get('tach_pin_2')):
                gpio_capacity += 1
    for led in config.get('pixel_led', []):
        if isinstance(led, dict) and has_gpio_pin(led.get('data_pin')):
            gpio_capacity += 1
    gpio_capacity = max(1, gpio_capacity)
    return f"""/**
 * @file board_capacity.h
 * @brief Board storage capacity constants (GENERATED - DO NOT EDIT)
 *
 * Generated by: build_pipeline.py
 */

#pragma once

#include <cstddef>

namespace BoardConfig {{

static constexpr size_t kI2CBusConfigCount = {i2c_count}U;
static constexpr size_t kUartBusConfigCount = {uart_count}U;
static constexpr size_t kAsicConfigCount = {asic_count}U;
static constexpr size_t kPowerDomainConfigCount = {power_domain_count}U;
static constexpr size_t kVRConfigCount = {vr_count}U;
static constexpr size_t kTempSensorConfigCount = {temp_sensor_count}U;
static constexpr size_t kFanConfigCount = {fan_count}U;
static constexpr size_t kThermalDeviceConfigCount = {thermal_device_count}U;
static constexpr size_t kDisplayConfigCount = {display_count}U;
static constexpr size_t kThermalZoneThresholdConfigCount = {thermal_threshold_count}U;
static constexpr size_t kPhysicalUiInputConfigCount = {physical_ui_input_count}U;
static constexpr size_t kPixelLedStringConfigCount = {pixel_led_count}U;
static constexpr size_t kPixelLedStringCapacity = {max(1, pixel_led_count)}U;
static constexpr size_t kPixelLedMaxLedsPerString = {pixel_led_max_leds_per_string}U;
static constexpr size_t kComponentRegistryMaxEntries = {max(1, component_entry_count)}U;
static constexpr size_t kThermalControllerMaxSensors = {thermal_sensor_capacity}U;
static constexpr size_t kThermalControllerMaxFans = {thermal_fan_capacity}U;
static constexpr size_t kThermalControllerMaxZones = {thermal_zone_capacity}U;
static constexpr size_t kMiningCoordinatorMaxAsics = {max(1, asic_count)}U;
static constexpr size_t kHalMaxI2CBuses = {max(1, i2c_count)}U;
static constexpr size_t kHalMaxUartBuses = {max(1, uart_count)}U;
static constexpr size_t kHalMaxGpioAllocations = {gpio_capacity}U;

}} // namespace BoardConfig
"""


def generate_board_header(config):
    """Generate board_config.h: the types and accessor declarations, the same for every board.

    The C++ text lives in tools/templates/board_config.h.in; board_config.cpp carries the
    board's data."""
    del config  # one header for every board
    return BOARD_CONFIG_HEADER_TEMPLATE.read_text(encoding='utf-8')


def _emit_board_info(config):
    """File header and the BoardInfo record."""
    board = config['board']

    source = f"""/**
 * @file board_config.cpp
 * @brief Board configuration implementation (GENERATED - DO NOT EDIT)
 *
 * Board: {cpp_escape(board['name'])}
 * MCU: {cpp_escape(board['mcu'])}
 * Variant: {cpp_escape(board['variant'])}
 *
 * Generated by: build_pipeline.py
 */

#include "board_config.h"

namespace BoardConfig {{

static const BoardInfo board_info = {{
    .name = "{cpp_escape(board['name'])}",
    .mcu = "{cpp_escape(board['mcu'])}",
    .variant = "{cpp_escape(board['variant'])}",
    .description = "{cpp_escape(board.get('description', ''))}",
    .ota_id = "{cpp_escape(resolve_board_ota_id(config))}",
    .product_name = "{cpp_escape(board.get('product_name', '').strip())}",
    .public_name = "{cpp_escape(str(board.get('public_name', '')).strip())}"
}};

"""
    return source


def _emit_bus_tables(config, present):
    """I2C and UART bus tables."""
    source = ''
    # I2C buses
    i2c_buses = config.get('i2c', {}).get('buses', [])
    if i2c_buses:
        source += "static const I2CBusConfig i2c_buses[] = {\n"
        for idx, bus in enumerate(i2c_buses):
            port = bus.get('port', idx)
            source += f"""    {{
        .id = "{cpp_escape(bus['id'])}",
        .sda_pin = {parse_gpio_pin(bus['sda'])},
        .scl_pin = {parse_gpio_pin(bus['scl'])},
        .frequency = {bus['frequency']},
        .pullup_enable = {'true' if bus.get('pullup_enable', False) else 'false'},
        .port = I2C_NUM_{port}
    }},\n"""
        source += "};\n\n"

    # UART buses
    uart_buses = config.get('uart', {}).get('buses', [])
    if uart_buses:
        source += "static const UartBusConfig uart_buses[] = {\n"
        for bus in uart_buses:
            port = bus.get('port', 1)
            invert_tx = 'true' if parse_bool(bus.get('invert_tx', False), False) else 'false'
            invert_rx = 'true' if parse_bool(bus.get('invert_rx', False), False) else 'false'
            source += f"""    {{
        .id = "{cpp_escape(bus['id'])}",
        .tx_pin = {parse_gpio_pin(bus['tx'])},
        .rx_pin = {parse_gpio_pin(bus['rx'])},
        .invert_tx = {invert_tx},
        .invert_rx = {invert_rx},
        .baud_rate = {bus['baud_rate']},
        .port = UART_NUM_{port}
    }},\n"""
        source += "};\n\n"
    present['i2c_buses'] = bool(i2c_buses)
    present['uart_buses'] = bool(uart_buses)
    return source


def _emit_power_domain_table(config, present):
    """Power-domain controller table."""
    source = ''
    # Power-domain controllers
    power_domains = config.get('power_domain', [])
    if power_domains:
        source += "static const PowerDomainConfig power_domain_configs[] = {\n"
        for power_domain in power_domains:
            source += f"""    {{
        .platform = "{cpp_escape(power_domain['platform'])}",
        .name = "{cpp_escape(power_domain['name'])}",
        .i2c_bus = "{cpp_escape(power_domain['i2c_bus'])}",
        .i2c_address = {hex(power_domain['i2c_address'])},
        .requested_voltage_mv = {power_domain['requested_voltage_mv']},
        .requested_current_ma = {power_domain['requested_current_ma']}
    }},\n"""
        source += "};\n\n"
    present['power_domain_configs'] = bool(power_domains)
    return source


def _emit_mining_mode_tables(config, present):
    """Mining-mode presets and the default mode id."""
    source = ''
    mining_mode_presets = get_mining_mode_presets(config)
    default_mining_mode_id = resolve_default_mining_mode_id(config)
    if mining_mode_presets:
        source += "static const MiningModeConfig mining_mode_configs[] = {\n"
        for preset in mining_mode_presets:
            mode_id = normalize_mining_mode_id(preset.get('id'))
            vr_frequency_khz = parse_u32(preset.get('vr_frequency_khz', 0), 0)
            source += f"""    {{
        .id = "{cpp_escape(mode_id)}",
        .frequency_mhz = {parse_u32(preset.get('frequency_mhz', 0), 0)},
        .voltage_mv = {parse_u32(preset.get('voltage_mv', 0), 0)},
        .vr_frequency_khz = {vr_frequency_khz},
        .max_fan_rpm = {parse_u32(preset.get('max_fan_rpm', 0), 0)},
        .fan_target_c = {parse_u32(preset.get('fan_target_c', 0), 0)},
        .fan_full_rpm = {fan_full_speed_rpm(config) if preset.get('max_fan_rpm') else 0}
    }},\n"""
        source += "};\n\n"

    if default_mining_mode_id is not None:
        source += (
            f'static const char *default_mining_mode_id = '
            f'"{cpp_escape(default_mining_mode_id)}";\n\n'
        )
    else:
        source += "static const char *default_mining_mode_id = nullptr;\n\n"
    present['mining_mode_configs'] = bool(mining_mode_presets)
    return source


def _emit_voltage_autotune_config(config, driver_specs, present):
    """The board's voltage autotune record (resolve_voltage_autotune()), when it has one."""
    settings, _ = resolve_voltage_autotune(config, driver_specs)
    present['voltage_autotune_config'] = settings is not None
    if settings is None:
        return ''
    return f"""static const VoltageAutotuneConfig voltage_autotune_config = {{
    .max_voltage_mv = {settings['max_voltage_mv']},
    .min_quality = {float(settings['min_quality'])}f,
    .settle_s = {settings['settle_s']},
    .judge_s = {settings['judge_s']},
    .hold_s = {settings['hold_s']}
}};

"""


def _emit_asic_entry(asic, driver_specs):
    """One AsicConfig initialiser."""
    spec = driver_specs.get(asic['platform'], {})
    power_topology = parse_asic_power_topology_cpp(asic.get('power_topology', 'parallel'))
    freq_range = spec.get('frequency_range', [0, 0])
    volt_range = spec.get('voltage_range', [0, 0])
    startup_baud = asic.get('startup_baud', spec.get('startup_baud', 115200))
    work_baud = asic.get('work_baud', spec.get('work_baud', 115200))
    periodic_reset_required = parse_bool(spec.get('periodic_reset_required', False), False)
    periodic_reset_interval_ms = parse_u32(
        spec.get('periodic_reset_interval_ms', 0), 0
    )
    if not periodic_reset_required:
        periodic_reset_interval_ms = 0
    no_work_hash_gate = parse_bool(spec.get('no_work_hash_gate', False), False)
    work_rotation_interval_ms = parse_u32(
        spec.get('work_rotation_interval_ms', 0), 0
    )
    return f"""    {{
        .platform = "{cpp_escape(asic['platform'])}",
        .name = "{cpp_escape(asic['name'])}",
        .uart_bus = "{cpp_escape(asic['uart_bus'])}",
        .reset_pin = {parse_gpio_pin(asic.get('reset_pin', 'GPIO_NUM_NC'))},
        .mode_pin = {parse_gpio_pin(asic.get('mode_pin', 'GPIO_NUM_NC'))},
        .power_topology = {power_topology},
        .chip_count = {asic['chip_count']},
        .default_frequency = {asic['default_frequency']},
        .default_voltage = {asic['default_voltage']},
        .small_core_count = {asic.get('small_core_count', 0)},
        .min_frequency = {freq_range[0]},
        .max_frequency = {freq_range[1]},
        .min_voltage = {volt_range[0]},
        .max_voltage = {volt_range[1]},
        .startup_baud = {startup_baud},
        .work_baud = {work_baud},
        .periodic_reset_required = {'true' if periodic_reset_required else 'false'},
        .periodic_reset_interval_ms = {periodic_reset_interval_ms},
        .no_work_hash_gate = {'true' if no_work_hash_gate else 'false'},
        .work_rotation_interval_ms = {work_rotation_interval_ms}
    }},\n"""


def _emit_asic_table(config, driver_specs, present):
    """ASIC table."""
    source = ''
    asic_list = config.get('asic', [])
    if asic_list:
        source += "static const AsicConfig asic_configs[] = {\n"
        for asic in asic_list:
            source += _emit_asic_entry(asic, driver_specs)
        source += "};\n\n"
    present['asic_configs'] = bool(asic_list)
    return source


def _emit_vr_entry(config, role, vr, driver_specs):
    """One VRConfig initialiser (GPIO-only or I2C; startup values for the hash-engine rail)."""
    is_gpio_only = is_gpio_only_vr_platform(vr.get('platform'))
    spec = driver_specs.get(vr['platform'], {})
    max_current = spec.get('max_current', 0) if not is_gpio_only else 0

    if is_gpio_only:
        i2c_bus_expr = "nullptr"
        i2c_address_expr = "0"
        voltage_range = vr.get('voltage_range', [0, 0])
        min_voltage = voltage_range[0]
        max_voltage = voltage_range[1]
        input_min_voltage = 0
        input_max_voltage = 0
        vin_on_voltage = 0
        vin_uv_fault_limit_voltage = 0
        vin_ov_fault_limit_voltage = 0
        current_limit = 0
        phase_count = 0
        startup_voltage_mv = 0
        startup_trim_steps = 0
        startup_switching_frequency_khz = 0
        startup_slew_rate_uv_per_us = 0
    else:
        i2c_bus_expr = f"\"{cpp_escape(vr['i2c_bus'])}\""
        fixed_i2c_address = spec.get('fixed_i2c_address')
        i2c_address = fixed_i2c_address if fixed_i2c_address is not None else vr['i2c_address']
        i2c_address_expr = hex(i2c_address)
        min_voltage = vr['voltage_range'][0]
        max_voltage = vr['voltage_range'][1]
        input_voltage_range = vr.get('input_voltage_range', [0, 0])
        input_min_voltage = input_voltage_range[0]
        input_max_voltage = input_voltage_range[1]
        vin_on_voltage = parse_u32(vr.get('vin_on_voltage', 0), 0)
        vin_uv_fault_limit_voltage = parse_u32(
            vr.get('vin_uv_fault_limit_voltage', 0), 0
        )
        vin_ov_fault_limit_voltage = parse_u32(
            vr.get('vin_ov_fault_limit_voltage', 0), 0
        )
        current_limit = vr['current_limit']
        phase_count = parse_u32(vr.get('phases', 3), 3)
        if phase_count < 1:
            phase_count = 1
        if phase_count > 8:
            phase_count = 8
        if role == VR_ROLE_HASH_ENGINE:
            startup_voltage_mv = resolve_default_mining_voltage_mv(config, min_voltage)
            startup_trim_steps = parse_i32(vr.get('trim_steps', 0), 0)
            if startup_trim_steps < -63:
                startup_trim_steps = -63
            if startup_trim_steps > 63:
                startup_trim_steps = 63
            startup_switching_frequency_khz = parse_u32(
                vr.get('default_switching_frequency_khz', 0), 0
            )
            startup_slew_rate_mv_per_us = parse_f32(
                vr.get('default_slew_rate_mv_per_us', 0.0), 0.0
            )
            startup_slew_rate_uv_per_us = (
                int(round(startup_slew_rate_mv_per_us * 1000.0))
                if startup_slew_rate_mv_per_us > 0.0 else 0
            )
        else:
            startup_voltage_mv = 0
            startup_trim_steps = 0
            startup_switching_frequency_khz = 0
            startup_slew_rate_uv_per_us = 0

    stabilization_delay_ms = parse_u32(vr.get('stabilization_delay_ms', 0), 0)
    return f"""    {{
        .role = {'VRRole::HashEngine' if role == VR_ROLE_HASH_ENGINE else 'VRRole::Auxiliary'},
        .platform = "{cpp_escape(vr['platform'])}",
        .name = "{cpp_escape(vr['name'])}",
        .i2c_bus = {i2c_bus_expr},
        .i2c_address = {i2c_address_expr},
        .enable_pin = {parse_gpio_pin(vr.get('enable_pin', 'GPIO_NUM_NC'))},
        .power_good_pin = {parse_gpio_pin(vr.get('power_good_pin', 'GPIO_NUM_NC'))},
        .power_good_active_high = {'true' if vr.get('power_good_active_high', True) else 'false'},
        .stabilization_delay_ms = {stabilization_delay_ms},
        .min_voltage = {min_voltage},
        .max_voltage = {max_voltage},
        .input_min_voltage = {input_min_voltage},
        .input_max_voltage = {input_max_voltage},
        .vin_on_voltage = {vin_on_voltage},
        .vin_uv_fault_limit_voltage = {vin_uv_fault_limit_voltage},
        .vin_ov_fault_limit_voltage = {vin_ov_fault_limit_voltage},
        .current_limit = {current_limit},
        .phases = {phase_count},
        .default_voltage = {startup_voltage_mv},
        .default_trim_steps = {startup_trim_steps},
        .default_switching_frequency_khz = {startup_switching_frequency_khz},
        .default_slew_rate_uv_per_us = {startup_slew_rate_uv_per_us},
        .max_current = {max_current}
    }},\n"""


def _emit_vr_table(config, driver_specs, present):
    """Voltage-regulator table."""
    source = ''
    vr_entries = list(iter_voltage_regulators(config))
    vr_list = [vr for _, _, _, _, vr in vr_entries]
    if vr_list:
        source += "static const VRConfig vr_configs[] = {\n"
        for role, _, _, _, vr in vr_entries:
            source += _emit_vr_entry(config, role, vr, driver_specs)
        source += "};\n\n"
    present['vr_configs'] = bool(vr_list)
    return source


def _emit_thermal_tables(config, present):
    """Temperature sensors, fans and the sensor/fan device pairs."""
    source = ''
    # Temperature sensors
    temp_sensors = config.get('thermal', {}).get('sensors', [])
    if temp_sensors:
        source += "static const TempSensorConfig temp_sensor_configs[] = {\n"
        for sensor in temp_sensors:
            source += f"""    {{
        .platform = "{cpp_escape(sensor['platform'])}",
        .name = "{cpp_escape(sensor['name'])}",
        .zone = "{cpp_escape(sensor['zone'])}",
        .i2c_bus = "{cpp_escape(sensor['i2c_bus'])}",
        .i2c_address = {hex(sensor['i2c_address'])},
        .update_interval = {sensor.get('update_interval', 1000)}
    }},\n"""
        source += "};\n\n"

    # Fans
    fans = config.get('thermal', {}).get('fans', [])
    if fans:
        source += "static const FanConfig fan_configs[] = {\n"
        for fan in fans:
            is_pwm = (fan.get('platform') == 'pwm')
            i2c_bus = 'nullptr' if is_pwm else f'"{cpp_escape(fan["i2c_bus"])}"'
            i2c_addr = '0' if is_pwm else hex(fan['i2c_address'])
            pwm_pin = parse_gpio_pin(fan['pwm_pin']) if 'pwm_pin' in fan else 'GPIO_NUM_NC'
            tach_pin_val = fan.get('tach_pin', 'GPIO_NUM_NC')
            tach_pin = parse_gpio_pin(tach_pin_val) if tach_pin_val else 'GPIO_NUM_NC'
            tach_pin_2_val = fan.get('tach_pin_2', 'GPIO_NUM_NC')
            tach_pin_2 = parse_gpio_pin(tach_pin_2_val) if tach_pin_2_val else 'GPIO_NUM_NC'
            source += f"""    {{
        .platform = "{cpp_escape(fan['platform'])}",
        .name = "{cpp_escape(fan['name'])}",
        .i2c_bus = {i2c_bus},
        .i2c_address = {i2c_addr},
        .pwm_channel = {fan.get('pwm_channel', 0)},
        .default_speed = {fan.get('default_speed', 50)},
        .min_speed = {fan.get('min_speed', 20)},
        .max_speed = {fan.get('max_speed', 100)},
        .pwm_pin = {pwm_pin},
        .tach_pin = {tach_pin},
        .tach_pin_2 = {tach_pin_2}
    }},\n"""
        source += "};\n\n"

    # Thermal devices: the generate-time join of sensors and fans.
    thermal_device_pairs = compute_thermal_device_pairs(config)
    if thermal_device_pairs:
        source += "static const ThermalDeviceConfig thermal_device_configs[] = {\n"
        for platform, sensor_index, fan_index in thermal_device_pairs:
            sensor_ref = (f"&temp_sensor_configs[{sensor_index}]"
                          if sensor_index is not None else "nullptr")
            fan_ref = f"&fan_configs[{fan_index}]" if fan_index is not None else "nullptr"
            source += f"""    {{
        .platform = "{cpp_escape(platform)}",
        .sensor = {sensor_ref},
        .fan = {fan_ref}
    }},\n"""
        source += "};\n\n"
    present['temp_sensor_configs'] = bool(temp_sensors)
    present['fan_configs'] = bool(fans)
    present['thermal_device_configs'] = bool(thermal_device_pairs)
    return source


def _emit_display_entry(display):
    """One DisplayConfig initialiser."""
    is_spi_display = is_spi_display_platform(display.get('platform'))
    display_interface = 'i2c'
    if is_spi_display:
        display_interface = parse_display_interface(display.get('interface'), 'spi')
    # i80 only where the driver declares it (validation refuses it elsewhere).
    is_i80 = (display_interface == 'i80'
              and is_i80_display_platform(display.get('platform')))

    i2c_bus = f"\"{cpp_escape(display['i2c_bus'])}\"" if not is_spi_display else "nullptr"
    i2c_address = hex(display['i2c_address']) if not is_spi_display else "0"
    width_default, height_default = display_default_resolution(display.get('platform'))

    spi_host = "SPI2_HOST"
    if is_spi_display and display_interface == 'spi':
        spi_host = parse_spi_host(display.get('spi_host', 'SPI2_HOST'))

    mosi_pin = 'GPIO_NUM_NC'
    miso_pin = 'GPIO_NUM_NC'
    sclk_pin = 'GPIO_NUM_NC'
    if is_spi_display and display_interface == 'spi':
        mosi_pin = parse_gpio_pin(display.get('mosi_pin', 'GPIO_NUM_NC'))
        miso_pin = parse_gpio_pin(display.get('miso_pin', 'GPIO_NUM_NC'))
        sclk_pin = parse_gpio_pin(display.get('sclk_pin', 'GPIO_NUM_NC'))

    dc_pin = parse_gpio_pin(display.get('dc_pin', 'GPIO_NUM_NC'))
    cs_pin = parse_gpio_pin(display.get('cs_pin', 'GPIO_NUM_NC'))
    wr_pin = parse_gpio_pin(display.get('wr_pin', 'GPIO_NUM_NC'))
    rd_pin = parse_gpio_pin(display.get('rd_pin', 'GPIO_NUM_NC'))
    power_pin = parse_gpio_pin(display.get('power_pin', 'GPIO_NUM_NC'))

    data_pins = []
    if is_i80 and isinstance(display.get('data_pins'), list):
        data_pins = display.get('data_pins', [])

    def data_pin_or_nc(index):
        if index < len(data_pins):
            return parse_gpio_pin(data_pins[index])
        return 'GPIO_NUM_NC'

    data0_pin = data_pin_or_nc(0)
    data1_pin = data_pin_or_nc(1)
    data2_pin = data_pin_or_nc(2)
    data3_pin = data_pin_or_nc(3)
    data4_pin = data_pin_or_nc(4)
    data5_pin = data_pin_or_nc(5)
    data6_pin = data_pin_or_nc(6)
    data7_pin = data_pin_or_nc(7)

    reset_pin = parse_gpio_pin(display.get('reset_pin', 'GPIO_NUM_NC'))
    backlight_pin = parse_gpio_pin(display.get('backlight_pin', 'GPIO_NUM_NC'))
    backlight_default_percent = normalize_display_backlight_default_percent(
        display.get('backlight_default', DISPLAY_BACKLIGHT_DEFAULT_PERCENT)
    )
    if backlight_default_percent is None:
        backlight_default_percent = DISPLAY_BACKLIGHT_DEFAULT_PERCENT
    te_pin = parse_gpio_pin(display.get('te_pin', 'GPIO_NUM_NC'))
    te_active_high = (
        'true' if parse_bool(display.get('te_active_high', True), True) else 'false'
    )
    spi_clock_hz = parse_u32(display.get('spi_clock_hz', 40000000), 40000000)
    if not (is_spi_display and display_interface == 'spi'):
        spi_clock_hz = 0
    i80_pclk_hz = parse_u32(display.get('i80_pclk_hz', 10000000), 10000000)
    if not is_i80:
        i80_pclk_hz = 0
    x_offset = parse_u32(display.get('x_offset', 0), 0)
    y_offset = parse_u32(display.get('y_offset', 0), 0)
    rotation_deg = parse_display_rotation(
        display.get('rotation_deg', display.get('rotation', 0)), 0
    )
    invert_color = 'true' if parse_bool(display.get('invert_color', False), False) else 'false'
    return f"""    {{
        .platform = "{cpp_escape(display['platform'])}",
        .name = "{cpp_escape(display['name'])}",
        .interface = "{display_interface}",
        .i2c_bus = {i2c_bus},
        .i2c_address = {i2c_address},
        .width = {display.get('width', width_default)},
        .height = {display.get('height', height_default)},
        .spi_host = {spi_host},
        .mosi_pin = {mosi_pin},
        .miso_pin = {miso_pin},
        .sclk_pin = {sclk_pin},
        .dc_pin = {dc_pin},
        .cs_pin = {cs_pin},
        .wr_pin = {wr_pin},
        .rd_pin = {rd_pin},
        .reset_pin = {reset_pin},
        .backlight_pin = {backlight_pin},
        .backlight_default_percent = {backlight_default_percent},
        .te_pin = {te_pin},
        .te_active_high = {te_active_high},
        .power_pin = {power_pin},
        .data0_pin = {data0_pin},
        .data1_pin = {data1_pin},
        .data2_pin = {data2_pin},
        .data3_pin = {data3_pin},
        .data4_pin = {data4_pin},
        .data5_pin = {data5_pin},
        .data6_pin = {data6_pin},
        .data7_pin = {data7_pin},
        .spi_clock_hz = {spi_clock_hz},
        .i80_pclk_hz = {i80_pclk_hz},
        .x_offset = {x_offset},
        .y_offset = {y_offset},
        .rotation_deg = {rotation_deg},
        .invert_color = {invert_color}
    }},\n"""


def _emit_display_table(config, present):
    """Display table."""
    source = ''
    # Display configurations
    display_list = config.get('display', [])
    if display_list:
        source += "static const DisplayConfig display_configs[] = {\n"
        for display in display_list:
            source += _emit_display_entry(display)
        source += "};\n\n"
    present['display_configs'] = bool(display_list)
    return source


def _emit_pixel_led_tables(config, present):
    """Pixel LED threshold steps, mapping rules, strings and the user defaults."""
    source = ''
    pixel_led_strings = config.get('pixel_led', [])
    pixel_led_threshold_steps = []
    pixel_led_mapping_rules = []

    # Pixel LED strings and mapping rules
    if pixel_led_strings:
        for string_idx, pixel_led in enumerate(pixel_led_strings):
            led_count = parse_u32(pixel_led.get('led_count', 0), 0)
            mapping_rules = pixel_led.get('mapping', [])
            if not isinstance(mapping_rules, list):
                mapping_rules = []

            mapping_rule_start = len(pixel_led_mapping_rules)
            for rule in mapping_rules:
                if not isinstance(rule, dict):
                    continue

                led_start, led_end, _ = parse_pixel_led_led_range(
                    rule.get('leds'), led_count, 'pixel_led.mapping'
                )
                if led_start is None or led_end is None:
                    led_start = 0
                    led_end = 0

                mapping_type = normalize_pixel_led_mapping_type(rule.get('type'))
                on_color = rule.get('on', [0, 0, 0])
                off_color = rule.get('off', [0, 0, 0])
                fixed_color = rule.get('color', [0, 0, 0])
                threshold_ptr = 'nullptr'
                threshold_count = 0

                if mapping_type == PIXEL_LED_MAPPING_TYPE_THRESHOLD:
                    thresholds = rule.get('thresholds', [])
                    if isinstance(thresholds, list) and thresholds:
                        threshold_start = len(pixel_led_threshold_steps)
                        for step in thresholds:
                            if not isinstance(step, dict):
                                continue
                            color = step.get('color', [0, 0, 0])
                            if not isinstance(color, list) or len(color) != 3:
                                color = [0, 0, 0]
                            pixel_led_threshold_steps.append({
                                'max_value': float(step.get('max', 0)),
                                'color_grb': color,
                            })
                        threshold_count = len(pixel_led_threshold_steps) - threshold_start
                        if threshold_count > 0:
                            threshold_ptr = (
                                f"&pixel_led_threshold_steps[{threshold_start}]"
                            )

                pixel_led_mapping_rules.append({
                    'string_index': string_idx,
                    'led_start': led_start,
                    'led_end': led_end,
                    'source': parse_pixel_led_mapping_source_cpp(rule.get('source')),
                    'type': parse_pixel_led_mapping_type_cpp(rule.get('type')),
                    'on_color_grb': on_color if isinstance(on_color, list) else [0, 0, 0],
                    'off_color_grb': off_color if isinstance(off_color, list) else [0, 0, 0],
                    'fixed_color_grb': fixed_color if isinstance(fixed_color, list) else [0, 0, 0],
                    'threshold_count': threshold_count,
                    'threshold_ptr': threshold_ptr,
                })

            pixel_led['_mapping_rule_start'] = mapping_rule_start
            pixel_led['_mapping_rule_count'] = len(pixel_led_mapping_rules) - mapping_rule_start

        if pixel_led_threshold_steps:
            source += "static const PixelLedThresholdStep pixel_led_threshold_steps[] = {\n"
            for step in pixel_led_threshold_steps:
                color = step['color_grb']
                source += f"""    {{
        .max_value = {step['max_value']:.3f}f,
        .color_grb = {{{color[0]}, {color[1]}, {color[2]}}}
    }},\n"""
            source += "};\n\n"

        if pixel_led_mapping_rules:
            source += "static const PixelLedMappingRuleConfig pixel_led_mapping_rules[] = {\n"
            for rule in pixel_led_mapping_rules:
                on_color = rule['on_color_grb']
                off_color = rule['off_color_grb']
                fixed_color = rule['fixed_color_grb']
                source += f"""    {{
        .string_index = {rule['string_index']},
        .led_start = {rule['led_start']},
        .led_end = {rule['led_end']},
        .source = {rule['source']},
        .type = {rule['type']},
        .on_color_grb = {{{on_color[0]}, {on_color[1]}, {on_color[2]}}},
        .off_color_grb = {{{off_color[0]}, {off_color[1]}, {off_color[2]}}},
        .fixed_color_grb = {{{fixed_color[0]}, {fixed_color[1]}, {fixed_color[2]}}},
        .threshold_count = {rule['threshold_count']},
        .thresholds = {rule['threshold_ptr']}
    }},\n"""
            source += "};\n\n"

        source += "static const PixelLedStringConfig pixel_led_string_configs[] = {\n"
        for pixel_led in pixel_led_strings:
            data_pin = parse_gpio_pin(pixel_led.get('data_pin', 'GPIO_NUM_NC'))
            layout_cpp = parse_pixel_led_layout_cpp(pixel_led.get('layout'))
            source += f"""    {{
        .platform = "{cpp_escape(pixel_led['platform'])}",
        .name = "{cpp_escape(pixel_led['name'])}",
        .data_pin = {data_pin},
        .led_count = {parse_u32(pixel_led.get('led_count', 0), 0)},
        .layout = {layout_cpp},
        .mapping_rule_start = {pixel_led.get('_mapping_rule_start', 0)},
        .mapping_rule_count = {pixel_led.get('_mapping_rule_count', 0)}
    }},\n"""
        source += "};\n\n"

    pixel_led_user_defaults = resolve_pixel_led_user_defaults(config)
    if pixel_led_user_defaults is not None:
        color_rgb = pixel_led_user_defaults['color_rgb']
        source += f"""static const PixelLedUserDefaults pixel_led_user_defaults = {{
    .color_rgb = {{{color_rgb[0]}, {color_rgb[1]}, {color_rgb[2]}}},
    .brightness = {pixel_led_user_defaults['brightness']},
    .enabled = {'true' if pixel_led_user_defaults['enabled'] else 'false'}
}};

"""
    present['pixel_led_string_configs'] = bool(pixel_led_strings)
    present['pixel_led_mapping_rules'] = bool(pixel_led_mapping_rules)
    present['pixel_led_threshold_steps'] = bool(pixel_led_threshold_steps)
    present['pixel_led_user_defaults'] = pixel_led_user_defaults is not None
    return source


def _emit_thermal_zone_and_pid_configs(config, present):
    """Per-zone thermal thresholds and the fan PID gains."""
    source = ''
    # Thermal thresholds (per-zone)
    thresholds = config.get('thermal', {}).get('thresholds', [])
    if isinstance(thresholds, dict):
        thresholds = [{
            'zone': 'board',
            'warning_temp': thresholds.get('warning_temp', 75),
            'critical_temp': thresholds.get('critical_temp', 85),
            'shutdown_temp': thresholds.get('shutdown_temp', 95),
        }]
    if thresholds:
        source += "static const ThermalZoneThresholdConfig thermal_zone_thresholds[] = {\n"
        for entry in thresholds:
            source += f"""    {{
        .zone = "{cpp_escape(entry.get('zone', 'board'))}",
        .warning_temp_c = {float(entry.get('warning_temp', 75))}f,
        .critical_temp_c = {float(entry.get('critical_temp', 85))}f,
        .shutdown_temp_c = {float(entry.get('shutdown_temp', 95))}f
    }},\n"""
        source += "};\n\n"

    pid_cfg = config.get('thermal', {}).get('pid', {})
    if not isinstance(pid_cfg, dict):
        pid_cfg = {}
    target_temp = parse_f32(pid_cfg.get('target_temp', 55.0), 55.0)
    pid_kp = parse_f32(pid_cfg.get('kp', 6.0), 6.0)
    pid_ki = parse_f32(pid_cfg.get('ki', 0.1), 0.1)
    pid_kd = parse_f32(pid_cfg.get('kd', 10.0), 10.0)

    source += f"""static const ThermalPidConfig thermal_pid_config = {{
    .target_temp_c = {target_temp:.3f}f,
    .kp = {pid_kp:.6f}f,
    .ki = {pid_ki:.6f}f,
    .kd = {pid_kd:.6f}f
}};

"""
    present['thermal_zone_thresholds'] = bool(thresholds)
    return source


def _emit_service_configs(config):
    """Pool, Wi-Fi, web and Bluetooth records."""
    source = ''
    # Pool configuration
    pool = config.get('pool', {})
    primary = pool.get('primary', {})
    fallback = pool.get('fallback', {})
    primary_url = primary.get('url', '')
    fallback_url = fallback.get('url', '')
    source += f"""static const PoolConfig pool_config = {{
    .primary = {{
        .url = "{cpp_escape(primary_url)}",
        .username = "{cpp_escape(primary.get('username', ''))}",
        .password = "{cpp_escape(primary.get('password', 'x'))}",
        .suggest_difficulty = {parse_u32(primary.get('suggest_difficulty', 0))},
        .use_tls = {detect_tls(primary_url)}
    }},
    .fallback = {{
        .url = "{cpp_escape(fallback_url)}",
        .username = "{cpp_escape(fallback.get('username', ''))}",
        .password = "{cpp_escape(fallback.get('password', 'x'))}",
        .suggest_difficulty = {parse_u32(fallback.get('suggest_difficulty', 0))},
        .use_tls = {detect_tls(fallback_url)}
    }}
}};

"""

    # WiFi
    wifi = config.get('wifi', {})
    source += f"""static const WiFiConfig wifi_config = {{
    .hostname = "{cpp_escape(wifi.get('hostname', 'pm-miner'))}",
    .ssid = "{cpp_escape(wifi.get('ssid', ''))}",
    .password = "{cpp_escape(wifi.get('password', ''))}",
    .mdns = {'true' if is_mdns_enabled(config) else 'false'},
    .ap_ssid_prefix = "{cpp_escape(resolve_wifi_ap_ssid_prefix(config))}"
}};

"""

    # Web
    web = config.get('web', {})
    source += f"""static const WebConfig web_config = {{
    .port = {web.get('port', 80)},
    .enable_ota = {'true' if web.get('enable_ota', True) else 'false'},
    .update_manifest_url = "{resolve_update_manifest_url(config)}",
    .auto_update_default = {'true' if web.get('auto_update') is True else 'false'}
}};

"""

    # Bluetooth (BLE setup service)
    source += f"""static const BluetoothConfig bluetooth_config = {{
    .enabled = {'true' if is_bluetooth_enabled(config) else 'false'}
}};

"""
    return source


def _emit_physical_ui_input_entry(input_device):
    """One PhysicalUiInputConfig initialiser."""
    input_platform = input_device.get('platform', '')
    input_name = input_device.get('name', '')
    input_display_name = input_device.get('display_name', '')
    input_pin = parse_gpio_pin(input_device.get('pin', 'GPIO_NUM_NC'))
    input_i2c_bus = input_device.get('i2c_bus', '')
    if not isinstance(input_i2c_bus, str):
        input_i2c_bus = ''
    input_i2c_address_default = physical_ui_input_default_i2c_address(input_platform)
    input_i2c_address = parse_u32(
        input_device.get('i2c_address', input_i2c_address_default), input_i2c_address_default
    )
    reset_pin = parse_gpio_pin(input_device.get('reset_pin', 'GPIO_NUM_NC'))
    interrupt_pin = parse_gpio_pin(input_device.get('interrupt_pin', 'GPIO_NUM_NC'))
    active_low = 'true' if parse_bool(input_device.get('active_low', True), True) else 'false'
    pull_up = 'true' if parse_bool(input_device.get('pull_up', True), True) else 'false'
    pull_down = 'true' if parse_bool(input_device.get('pull_down', False), False) else 'false'
    reset_active_low = (
        'true' if parse_bool(input_device.get('reset_active_low', True), True) else 'false'
    )
    interrupt_active_low = (
        'true'
        if parse_bool(input_device.get('interrupt_active_low', True), True)
        else 'false'
    )
    swap_xy = 'true' if parse_bool(input_device.get('swap_xy', False), False) else 'false'
    mirror_x = 'true' if parse_bool(input_device.get('mirror_x', False), False) else 'false'
    mirror_y = 'true' if parse_bool(input_device.get('mirror_y', False), False) else 'false'
    gesture_mode = (
        'true' if parse_bool(input_device.get('gesture_mode', False), False) else 'false'
    )
    glove_mode = (
        'true' if parse_bool(input_device.get('glove_mode', False), False) else 'false'
    )
    cover_mode = (
        'true' if parse_bool(input_device.get('cover_mode', False), False) else 'false'
    )
    charger_mode = (
        'true' if parse_bool(input_device.get('charger_mode', False), False) else 'false'
    )
    debounce_ms = parse_u32(input_device.get('debounce_ms', 30), 30)
    poll_interval_ms = parse_u32(input_device.get('poll_interval_ms', 20), 20)
    long_press_ms = parse_u32(input_device.get('long_press_ms', 3000), 3000)
    extra_long_press_ms = parse_u32(input_device.get('extra_long_press_ms', 10000), 10000)
    x_max = parse_u32(input_device.get('x_max', 0), 0)
    y_max = parse_u32(input_device.get('y_max', 0), 0)
    if long_press_ms == 0:
        long_press_ms = 3000
    if extra_long_press_ms <= long_press_ms:
        extra_long_press_ms = long_press_ms + 1
    short_press_action = parse_physical_ui_input_action_cpp(
        input_device.get('short_press_action', PHYSICAL_UI_INPUT_ACTION_NONE)
    )
    long_press_action = parse_physical_ui_input_action_cpp(
        input_device.get('long_press_action', PHYSICAL_UI_INPUT_ACTION_NONE)
    )
    extra_long_press_action = parse_physical_ui_input_action_cpp(
        input_device.get('extra_long_press_action', PHYSICAL_UI_INPUT_ACTION_NONE)
    )
    return f"""    {{
        .platform = "{cpp_escape(input_platform)}",
        .name = "{cpp_escape(input_name)}",
        .display_name = "{cpp_escape(input_display_name)}",
        .pin = {input_pin},
        .i2c_bus = "{cpp_escape(input_i2c_bus)}",
        .i2c_address = {input_i2c_address},
        .reset_pin = {reset_pin},
        .interrupt_pin = {interrupt_pin},
        .active_low = {active_low},
        .pull_up = {pull_up},
        .pull_down = {pull_down},
        .reset_active_low = {reset_active_low},
        .interrupt_active_low = {interrupt_active_low},
        .swap_xy = {swap_xy},
        .mirror_x = {mirror_x},
        .mirror_y = {mirror_y},
        .gesture_mode = {gesture_mode},
        .glove_mode = {glove_mode},
        .cover_mode = {cover_mode},
        .charger_mode = {charger_mode},
        .debounce_ms = {debounce_ms},
        .poll_interval_ms = {poll_interval_ms},
        .long_press_ms = {long_press_ms},
        .extra_long_press_ms = {extra_long_press_ms},
        .x_max = {x_max},
        .y_max = {y_max},
        .short_press_action = {short_press_action},
        .long_press_action = {long_press_action},
        .extra_long_press_action = {extra_long_press_action}
    }},
"""


def _emit_physical_ui_configs(config, present):
    """Web UI and layout records, then the physical UI input table."""
    source = ''
    web_ui = config.get('web_ui', {})
    if not isinstance(web_ui, dict):
        web_ui = {}
    web_ui_platform = web_ui.get('platform', 'http_server')
    if not isinstance(web_ui_platform, str) or web_ui_platform.strip() == '':
        web_ui_platform = 'http_server'

    physical_ui = config.get('physical_ui', {})
    if not isinstance(physical_ui, dict):
        physical_ui = {}
    layout_platform = physical_ui.get('platform', 'gateway_display_ui')
    if not isinstance(layout_platform, str) or layout_platform.strip() == '':
        layout_platform = 'gateway_display_ui'
    theme_default = normalize_physical_ui_theme(
        physical_ui.get('theme_default', PHYSICAL_UI_THEME_DARK)
    )
    if theme_default is None:
        theme_default = PHYSICAL_UI_THEME_DARK
    clock_style_default = normalize_physical_ui_clock_style(
        physical_ui.get('clock_style_default', PHYSICAL_UI_CLOCK_STYLE_DIGITAL)
    )
    if clock_style_default is None:
        clock_style_default = PHYSICAL_UI_CLOCK_STYLE_DIGITAL
    idle_dim_default = resolve_physical_ui_idle_dim_default(physical_ui)
    gamma_default_tenths = normalize_physical_ui_gamma_default_tenths(
        physical_ui.get('gamma_default', DISPLAY_GAMMA_DEFAULT_TENTHS / 10.0)
    )
    if gamma_default_tenths is None:
        gamma_default_tenths = DISPLAY_GAMMA_DEFAULT_TENTHS
    color_temperature_default_k = normalize_physical_ui_color_temperature_default_kelvin(
        physical_ui.get('color_temperature_default', DISPLAY_COLOR_TEMP_DEFAULT_KELVIN)
    )
    if color_temperature_default_k is None:
        color_temperature_default_k = DISPLAY_COLOR_TEMP_DEFAULT_KELVIN

    splash_cfg = physical_ui.get('splash', {})
    if not isinstance(splash_cfg, dict):
        splash_cfg = {}
    splash_enabled = parse_bool(splash_cfg.get('enabled', False), False)
    splash_default_mode = (
        PHYSICAL_UI_SPLASH_MODE_ANIMATION
        if splash_enabled
        else PHYSICAL_UI_SPLASH_MODE_NONE
    )
    splash_mode_raw = splash_cfg.get('mode', splash_default_mode)
    splash_mode_cpp = parse_physical_ui_splash_mode_cpp(splash_mode_raw)
    if not splash_enabled:
        splash_mode_cpp = "PhysicalUiSplashMode::None"
    splash_asset = splash_cfg.get('asset', '')
    if not isinstance(splash_asset, str):
        splash_asset = ''
    if not splash_enabled or splash_mode_cpp == "PhysicalUiSplashMode::None":
        splash_asset = ''
    splash_duration_ms = parse_u32(splash_cfg.get('duration_ms', 0), 0)
    splash_loop = parse_bool(splash_cfg.get('loop', False), False)
    if not splash_enabled or splash_mode_cpp == "PhysicalUiSplashMode::None":
        splash_duration_ms = 0
        splash_loop = False

    physical_ui_inputs = physical_ui.get('inputs', [])
    if not isinstance(physical_ui_inputs, list):
        physical_ui_inputs = []
    physical_ui_input_entries = []
    for input_device in physical_ui_inputs:
        if isinstance(input_device, dict):
            physical_ui_input_entries.append(input_device)

    source += f"""static const WebUiConfig web_ui_config = {{
    .platform = "{cpp_escape(web_ui_platform)}"
}};

static const LayoutConfig layout_config = {{
    .platform = "{cpp_escape(layout_platform)}",
    .theme_default = "{cpp_escape(theme_default)}",
    .clock_style_default = "{cpp_escape(clock_style_default)}",
    .idle_dim_default = {'true' if idle_dim_default else 'false'},
    .gamma_default_tenths = {gamma_default_tenths},
    .color_temperature_default_k = {color_temperature_default_k},
    .splash = {{
        .enabled = {'true' if splash_enabled else 'false'},
        .mode = {splash_mode_cpp},
        .asset = "{cpp_escape(splash_asset)}",
        .duration_ms = {splash_duration_ms},
        .loop = {'true' if splash_loop else 'false'}
    }}
}};

"""

    if physical_ui_input_entries:
        source += "static const PhysicalUiInputConfig physical_ui_input_configs[] = {\n"
        for input_device in physical_ui_input_entries:
            source += _emit_physical_ui_input_entry(input_device)
        source += "};\n\n"
    present['physical_ui_input_configs'] = bool(physical_ui_input_entries)
    return source


def _emit_logging_config(config):
    """Logging record."""
    source = ''
    # Logging
    logging_cfg = config.get('logging', {})
    if not isinstance(logging_cfg, dict):
        logging_cfg = {}

    log_level = logging_cfg.get('level', 'INFO')
    if not isinstance(log_level, str) or log_level.strip() == '':
        log_level = 'INFO'

    tcp_mirror_cfg = logging_cfg.get('tcp_mirror', {})
    if not isinstance(tcp_mirror_cfg, dict):
        tcp_mirror_cfg = {}

    tcp_mirror_enable = tcp_mirror_cfg.get('enable', False)
    if not isinstance(tcp_mirror_enable, bool):
        tcp_mirror_enable = False

    tcp_mirror_port = tcp_mirror_cfg.get('port', 2323)
    if (isinstance(tcp_mirror_port, bool) or not isinstance(tcp_mirror_port, int)
            or tcp_mirror_port < TCP_PORT_MIN or tcp_mirror_port > TCP_PORT_MAX):
        tcp_mirror_port = 2323

    source += f"""static const LoggingConfig logging_config = {{
    .level = "{cpp_escape(log_level)}",
    .tcp_mirror_enable = {'true' if tcp_mirror_enable else 'false'},
    .tcp_mirror_port = {tcp_mirror_port}
}};

"""
    return source


# The accessors board_config.cpp ends with, in order: (C type, count function or None for a
# single record, getter, the table name or the record expression). A table or optional
# record a board does not have answers 0 / nullptr.
BOARD_SOURCE_ACCESSORS = (
    ('BoardInfo', None, 'getBoardInfo', '&board_info'),
    ('I2CBusConfig', 'getI2CBusCount', 'getI2CBuses', 'i2c_buses'),
    ('UartBusConfig', 'getUartBusCount', 'getUartBuses', 'uart_buses'),
    ('AsicConfig', 'getAsicCount', 'getAsicConfigs', 'asic_configs'),
    ('PowerDomainConfig', 'getPowerDomainCount', 'getPowerDomainConfigs',
     'power_domain_configs'),
    ('MiningModeConfig', 'getMiningModeCount', 'getMiningModeConfigs', 'mining_mode_configs'),
    ('char', None, 'getDefaultMiningModeId', 'default_mining_mode_id'),
    ('VoltageAutotuneConfig', None, 'getVoltageAutotuneConfig', '&voltage_autotune_config'),
    ('VRConfig', 'getVRCount', 'getVRConfigs', 'vr_configs'),
    ('TempSensorConfig', 'getTempSensorCount', 'getTempSensorConfigs', 'temp_sensor_configs'),
    ('FanConfig', 'getFanCount', 'getFanConfigs', 'fan_configs'),
    ('ThermalDeviceConfig', 'getThermalDeviceCount', 'getThermalDeviceConfigs',
     'thermal_device_configs'),
    ('DisplayConfig', 'getDisplayCount', 'getDisplayConfigs', 'display_configs'),
    ('ThermalZoneThresholdConfig', 'getThermalZoneThresholdCount', 'getThermalZoneThresholds',
     'thermal_zone_thresholds'),
    ('ThermalPidConfig', None, 'getThermalPidConfig', '&thermal_pid_config'),
    ('PoolConfig', None, 'getPoolConfig', '&pool_config'),
    ('WiFiConfig', None, 'getWiFiConfig', '&wifi_config'),
    ('WebConfig', None, 'getWebConfig', '&web_config'),
    ('WebUiConfig', None, 'getWebUiConfig', '&web_ui_config'),
    ('BluetoothConfig', None, 'getBluetoothConfig', '&bluetooth_config'),
    ('LayoutConfig', None, 'getLayoutConfig', '&layout_config'),
    ('PhysicalUiInputConfig', 'getPhysicalUiInputCount', 'getPhysicalUiInputConfigs',
     'physical_ui_input_configs'),
    ('PixelLedStringConfig', 'getPixelLedStringCount', 'getPixelLedStringConfigs',
     'pixel_led_string_configs'),
    ('PixelLedMappingRuleConfig', 'getPixelLedMappingRuleCount', 'getPixelLedMappingRules',
     'pixel_led_mapping_rules'),
    ('PixelLedThresholdStep', 'getPixelLedThresholdStepCount', 'getPixelLedThresholdSteps',
     'pixel_led_threshold_steps'),
    ('PixelLedUserDefaults', None, 'getPixelLedUserDefaults', '&pixel_led_user_defaults'),
    ('LoggingConfig', None, 'getLoggingConfig', '&logging_config'),
)


def _emit_table_accessors(present):
    """The accessor functions, one row of BOARD_SOURCE_ACCESSORS each."""
    source = ''
    for ctype, count_name, getter_name, target in BOARD_SOURCE_ACCESSORS:
        available = present.get(target.lstrip('&'), True)
        if count_name is None:
            value = target if available else 'nullptr'
            source += f"const {ctype}* {getter_name}() {{\n    return {value};\n}}\n\n"
        elif available:
            source += (f"size_t {count_name}() {{\n"
                       f"    return sizeof({target}) / sizeof({target}[0]);\n}}\n\n")
            source += f"const {ctype}* {getter_name}() {{\n    return {target};\n}}\n\n"
        else:
            source += f"size_t {count_name}() {{\n    return 0;\n}}\n\n"
            source += f"const {ctype}* {getter_name}() {{\n    return nullptr;\n}}\n\n"
    return source


def generate_board_source(config, manifests=None):
    """Generate board_config.cpp: one emitter per section, then the accessors."""
    present = {}  # table / optional record name -> the board has it
    source = _emit_board_info(config)
    source += _emit_bus_tables(config, present)
    source += _emit_power_domain_table(config, present)
    source += _emit_mining_mode_tables(config, present)
    driver_specs = build_driver_spec_lookup(manifests)
    source += _emit_asic_table(config, driver_specs, present)
    source += _emit_voltage_autotune_config(config, driver_specs, present)
    source += _emit_vr_table(config, driver_specs, present)
    source += _emit_thermal_tables(config, present)
    source += _emit_display_table(config, present)
    source += _emit_pixel_led_tables(config, present)
    source += _emit_thermal_zone_and_pid_configs(config, present)
    source += _emit_service_configs(config)
    source += _emit_physical_ui_configs(config, present)
    source += _emit_logging_config(config)
    source += _emit_table_accessors(present)
    source += "} // namespace BoardConfig\n"
    return source


# =============================================================================
# Code Generation: component_manifest.h
# =============================================================================

def to_pascal_case(name):
    """Convert snake_case to PascalCase (e.g., 'pm_hal' -> 'PmHal')."""
    return ''.join(word.capitalize() for word in name.split('_'))


def generate_component_manifest(manifests):
    """Generate component_manifest.h with task params and constants."""
    lines = [
        "/**",
        " * @file component_manifest.h",
        " * @brief Component resource declarations (GENERATED - DO NOT EDIT)",
        " *",
        " * Generated by: build_pipeline.py",
        " */",
        "",
        "#pragma once",
        "",
        "#include <cstddef>",
        "#include <cstdint>",
        "",
        "namespace GeneratedConfig {",
        "",
    ]

    for name in sorted(manifests.keys()):
        m = manifests[name]
        resources = m.get('resources', {})
        tasks = resources.get('tasks', [])
        constants = resources.get('constants', {})

        if not tasks and not constants:
            continue

        ns = to_pascal_case(name)
        lines.append(f"namespace {ns} {{")

        for task in tasks:
            # Convert snake_case task name to kCamelCase
            words = task['name'].split('_')
            camel = ''.join(w.capitalize() for w in words)
            lines.append(f'    static constexpr const char* k{camel}Name = "{task["name"]}";')
            lines.append(f'    static constexpr uint32_t k{camel}Priority = {task["priority"]};')
            lines.append(f'    static constexpr uint32_t k{camel}StackSize = {task["stack_size"]};')

        for const_name, const_val in sorted(constants.items()):
            # Convert snake_case constant name to kCamelCase
            words = const_name.split('_')
            camel = ''.join(w.capitalize() for w in words)
            if isinstance(const_val, int):
                lines.append(f'    static constexpr uint32_t k{camel} = {const_val};')
            elif isinstance(const_val, float):
                lines.append(f'    static constexpr float k{camel} = {const_val}f;')
            else:
                lines.append(f'    static constexpr const char* k{camel} = "{cpp_escape(str(const_val))}";')

        lines.append("}")
        lines.append("")

    lines.append("} // namespace GeneratedConfig")
    lines.append("")

    return '\n'.join(lines)


# =============================================================================
# Code Generation: init_order.h
# =============================================================================

def generate_init_order(init_phases):
    """Generate init_order.h with topologically sorted phases."""
    lines = [
        "/**",
        " * @file init_order.h",
        " * @brief Component initialization order (GENERATED - DO NOT EDIT)",
        " *",
        " * Topological sort based on manifest dependency declarations.",
        " * Generated by: build_pipeline.py",
        " */",
        "",
        "#pragma once",
        "",
        "#include <cstddef>",
        "",
        "namespace GeneratedConfig {",
        "",
        "static constexpr const char* kInitOrder[] = {",
    ]

    for phase in init_phases:
        lines.append(f'    "{phase}",')

    lines.append("};")
    lines.append("")
    lines.append("static constexpr size_t kInitOrderCount =")
    lines.append("    sizeof(kInitOrder) / sizeof(kInitOrder[0]);")
    lines.append("")
    lines.append("} // namespace GeneratedConfig")
    lines.append("")

    return '\n'.join(lines)


# =============================================================================
# Code Generation: active_drivers.cmake
# =============================================================================

# Components that compile only the board's active drivers, and the CMake list
# variable their CMakeLists reads from active_drivers.cmake.
ACTIVE_DRIVER_SOURCE_LISTS = (
    ('asic', 'PM_ASIC_DRIVER_SRCS'),
    ('voltage_regulator', 'PM_VR_DRIVER_SRCS'),
)


def collect_active_driver_sources(board_config, manifests):
    """Sources of the board's active drivers, per conditionally compiled component.

    Each driver manifest's `sources:` are relative to the manifest; they are
    returned relative to this repo's component directory (components/<component>/),
    whichever source root holds the driver, sorted, each once (BM1370 and BM1373
    share bm1370_algorithms.cpp, every PMBus regulator pmbus_vr_driver.cpp).
    """
    active = collect_active_platforms(board_config)
    sources = {component: set() for component, _ in ACTIVE_DRIVER_SOURCE_LISTS}
    for manifest in manifests.values():
        if '_path' not in manifest:
            continue
        manifest_dir = Path(manifest['_path']).resolve().parent
        parts = manifest_dir.relative_to(Path(manifest['_components_dir']).resolve()).parts
        if not parts or parts[0] not in sources:
            continue
        component_dir = PROJECT_ROOT / 'components' / parts[0]
        for driver_name, driver in manifest.get('drivers', {}).items():
            if driver_name not in active:
                continue
            for source in driver.get('sources', []):
                resolved = os.path.normpath(str(manifest_dir / source))
                sources[parts[0]].add(Path(os.path.relpath(resolved, component_dir)).as_posix())
    return {component: sorted(found) for component, found in sources.items()}


def generate_active_drivers_cmake(board_config, manifests):
    """Generate active_drivers.cmake: the source lists of the board's active drivers."""
    sources = collect_active_driver_sources(board_config, manifests)
    lines = [
        "# Active driver sources (GENERATED - DO NOT EDIT)",
        "#",
        "# Generated by: build_pipeline.py from the board's platforms and each driver",
        "# manifest's `sources:`.",
        "# Consumed by: components/asic and components/voltage_regulator CMakeLists,",
        "# which compile only these drivers.",
        "",
    ]
    for component, variable in ACTIVE_DRIVER_SOURCE_LISTS:
        if not sources[component]:
            lines.append(f'set({variable} "")')
            continue
        lines.append(f"set({variable}")
        for source in sources[component]:
            lines.append(f'    "{cmake_escape(source)}"')
        lines.append(")")
    lines.append("")
    return "\n".join(lines)


# =============================================================================
# NVS Defaults Generation
# =============================================================================

def collect_nvs_default_entries(board_config):
    """Collect shipped NVS default entries for pm_miner namespace.

    Returns a list of dicts: {"key", "encoding", "value"} where value is str.
    """
    entries = []

    def add_string(key, value):
        if value is None:
            return
        entries.append({"key": key, "encoding": "string", "value": str(value)})

    def add_u8(key, value):
        entries.append({"key": key, "encoding": "u8", "value": str(int(value))})

    def add_u32(key, value):
        entries.append({"key": key, "encoding": "u32", "value": str(int(value))})

    def add_i32(key, value):
        entries.append({"key": key, "encoding": "i32", "value": str(int(value))})

    pool = board_config.get("pool", {})
    primary = pool.get("primary", {})
    fallback = pool.get("fallback", {})

    add_string("pool_url", primary.get("url", ""))
    add_string("pool_user", primary.get("username", ""))
    add_string("pool_pass", primary.get("password", ""))
    add_u32("pool_sdiff", parse_u32(primary.get("suggest_difficulty", 0)))
    # NVS key names are limited to 15 chars (ESP-IDF NVS format).
    add_string("pool_fb_url", fallback.get("url", ""))
    add_string("pool_fb_user", fallback.get("username", ""))
    add_string("pool_fb_pass", fallback.get("password", ""))
    add_u32("pool_fb_sdf", parse_u32(fallback.get("suggest_difficulty", 0)))

    wifi = board_config.get("wifi", {})
    add_string("wifi_host", wifi.get("hostname", ""))
    add_string("wifi_ssid", wifi.get("ssid", ""))
    add_string("wifi_pass", wifi.get("password", ""))

    power_domains = board_config.get("power_domain", [])
    if power_domains:
        add_u32("pd_req_mv", power_domains[0].get("requested_voltage_mv", 0))
        add_u32("pd_req_ma", power_domains[0].get("requested_current_ma", 0))

    asics = board_config.get("asic", [])
    if asics:
        add_u32("asic_frequency", resolve_default_mining_frequency_mhz(board_config, 0))
        add_u32("asic_voltage", resolve_default_mining_voltage_mv(board_config, 0))
    default_mining_mode_id = resolve_default_mining_mode_id(board_config)
    if default_mining_mode_id is not None:
        add_string("mining_mode", default_mining_mode_id)
    physical_ui = board_config.get("physical_ui", {})
    if isinstance(physical_ui, dict):
        theme_default = normalize_physical_ui_theme(
            physical_ui.get("theme_default", PHYSICAL_UI_THEME_DARK)
        )
        if theme_default is None:
            theme_default = PHYSICAL_UI_THEME_DARK
        clock_style_default = normalize_physical_ui_clock_style(
            physical_ui.get("clock_style_default", PHYSICAL_UI_CLOCK_STYLE_DIGITAL)
        )
        if clock_style_default is None:
            clock_style_default = PHYSICAL_UI_CLOCK_STYLE_DIGITAL
        add_string("lcd_theme", theme_default)
        add_string("lcd_clock_style", clock_style_default)
        add_string("lcd_idle_dim", "on" if resolve_physical_ui_idle_dim_default(physical_ui) else "off")
    if board_has_rgb565_display(board_config):
        physical_ui = board_config.get("physical_ui", {})
        if not isinstance(physical_ui, dict):
            physical_ui = {}
        gamma_default_tenths = normalize_physical_ui_gamma_default_tenths(
            physical_ui.get("gamma_default", DISPLAY_GAMMA_DEFAULT_TENTHS / 10.0)
        )
        if gamma_default_tenths is None:
            gamma_default_tenths = DISPLAY_GAMMA_DEFAULT_TENTHS
        add_u32("lcd_gamma", gamma_default_tenths)
        color_temp_default_k = normalize_physical_ui_color_temperature_default_kelvin(
            physical_ui.get('color_temperature_default', DISPLAY_COLOR_TEMP_DEFAULT_KELVIN)
        )
        if color_temp_default_k is None:
            color_temp_default_k = DISPLAY_COLOR_TEMP_DEFAULT_KELVIN
        add_u32("lcd_color_temp", color_temp_default_k)
    backlight_default_percent = resolve_display_backlight_default_percent(board_config)
    if backlight_default_percent is not None:
        add_u32("lcd_backlight", backlight_default_percent)
    pixel_led_defaults = resolve_pixel_led_user_defaults(board_config)
    if pixel_led_defaults is not None:
        color_rgb = pixel_led_defaults['color_rgb']
        add_u32("led_color_r", color_rgb[0])
        add_u32("led_color_g", color_rgb[1])
        add_u32("led_color_b", color_rgb[2])
        add_u32("led_bright", pixel_led_defaults['brightness'])
        # Read and written at runtime with getBool/setBool, which are u8.
        add_u8("led_enabled", 1 if pixel_led_defaults['enabled'] else 0)
    has_adjustable_vr = any(
        not is_gpio_only_vr_platform(vr.get("platform"))
        for vr in get_hash_engine_voltage_regulators(board_config)
    )
    if has_adjustable_vr:
        add_i32("asic_trim_steps", resolve_default_trim_steps(board_config, 0))
        default_vr_frequency_khz = resolve_default_vr_switching_frequency_khz(board_config, 0)
        if default_vr_frequency_khz > 0:
            add_u32("vr_freq_khz", default_vr_frequency_khz)
        default_vr_slew_rate_uv_per_us = resolve_default_vr_slew_rate_uv_per_us(board_config, 0)
        if default_vr_slew_rate_uv_per_us > 0:
            add_u32("vr_slew_uvus", default_vr_slew_rate_uv_per_us)
    fan_min, fan_max = resolve_fan_speed_bounds(
        board_config,
        default_min=20,
        default_max=100,
    )
    # Read and written at runtime with getUint8/setUint8 (PMThermal settings).
    add_u8("fan_min_spd", fan_min)
    add_u8("fan_max_spd", fan_max)

    return entries


def generate_nvs_defaults_csv(board_config):
    """Generate NVS defaults CSV from board YAML defaults.

    The generated CSV is consumed by ESP-IDF nvs_create_partition_image().
    Runtime precedence remains NVS-first; board defaults are compile-time
    initialization values only.
    """
    rows = [
        ["key", "type", "encoding", "value"],
        ["pm_miner", "namespace", "", ""],
    ]
    for entry in collect_nvs_default_entries(board_config):
        rows.append([entry["key"], "data", entry["encoding"], entry["value"]])

    output = io.StringIO()
    writer = csv.writer(output, lineterminator="\n")
    writer.writerows(rows)
    return output.getvalue()


def _escape_c_string_literal(value):
    return (
        str(value)
        .replace("\\", "\\\\")
        .replace('"', '\\"')
        .replace("\n", "\\n")
        .replace("\r", "\\r")
        .replace("\t", "\\t")
    )


def generate_board_identity_cmake(board_config):
    """Generate board_identity.cmake consumed by the top-level CMakeLists.

    The top-level CMakeLists includes this to build PROJECT_VER as
    "<ota_id>@<git-describe>" before ESP-IDF's project.cmake would derive its own
    version.  Keeping the derivation here means board.ota_id has exactly one
    source of truth (and one set of validation rules).  The board's web_ui choices
    are for the component that embeds a dashboard; empty is that component's default.
    """
    board = board_config.get('board', {})
    lines = [
        "# Board identity (GENERATED - DO NOT EDIT)",
        "#",
        "# Generated by: build_pipeline.py",
        "# Consumed by: top-level CMakeLists.txt to build PROJECT_VER, and a dashboard component.",
        "",
        f'set(PM_BOARD_NAME "{cmake_escape(board.get("name", ""))}")',
        f'set(PM_BOARD_OTA_ID "{cmake_escape(resolve_board_ota_id(board_config))}")',
        f"set(PM_BOARD_OTA_ID_MAX_LENGTH {BOARD_OTA_ID_MAX_LENGTH})",
        f'set(PM_WEB_UI_EMBED {"ON" if should_embed_web_ui_dashboard(board_config) else "OFF"})',
        f'set(PM_WEB_UI_SOURCE "{cmake_escape(web_ui_choice(board_config, "dashboard_source"))}")',
        f'set(PM_WEB_UI_LOGO_ID "{cmake_escape(web_ui_choice(board_config, "logo"))}")',
        "",
    ]
    return "\n".join(lines)


def cmake_escape(value):
    """Escape a string for use inside a double-quoted CMake argument."""
    if value is None:
        return ""
    return str(value).replace("\\", "\\\\").replace('"', '\\"').replace("$", "\\$")


def generate_nvs_defaults_apply_h():
    """Generate header for runtime shipped NVS default application."""
    lines = [
        "/**",
        " * @file nvs_defaults_apply.h",
        " * @brief Shipped NVS default application (GENERATED - DO NOT EDIT)",
        " *",
        " * Generated by: build_pipeline.py",
        " */",
        "",
        "#pragma once",
        "",
        "#include \"esp_err.h\"",
        "",
        "namespace PMCore",
        "{",
        "",
        "class ConfigManager;",
        "",
        "esp_err_t applyShippedNvsDefaults(ConfigManager &cfg_mgr);",
        "",
        "} // namespace PMCore",
        "",
    ]
    return "\n".join(lines)


def generate_nvs_defaults_apply_cpp(board_config):
    """Generate runtime apply source matching nvs_defaults.csv shipped values."""
    entries = collect_nvs_default_entries(board_config)
    lines = [
        "/**",
        " * @file nvs_defaults_apply.cpp",
        " * @brief Shipped NVS default application (GENERATED - DO NOT EDIT)",
        " *",
        " * Generated by: build_pipeline.py",
        " */",
        "",
        "#include \"nvs_defaults_apply.h\"",
        "#include \"core/config_manager.h\"",
        "",
        "namespace PMCore",
        "{",
        "",
        "esp_err_t applyShippedNvsDefaults(ConfigManager &cfg_mgr)",
        "{",
        "    esp_err_t err = ESP_OK;",
        "",
    ]

    for entry in entries:
        key = _escape_c_string_literal(entry["key"])
        encoding = entry["encoding"]
        value = entry["value"]
        if encoding == "string":
            escaped_value = _escape_c_string_literal(value)
            lines.append(f'    err = cfg_mgr.setString("{key}", "{escaped_value}");')
        elif encoding == "u8":
            lines.append(f'    err = cfg_mgr.setUint8("{key}", {value}U);')
        elif encoding == "u32":
            lines.append(f'    err = cfg_mgr.setUint32("{key}", {value}U);')
        elif encoding == "i32":
            lines.append(f'    err = cfg_mgr.setInt32("{key}", {value});')
        else:
            raise ValueError(f"unsupported NVS default encoding: {encoding}")
        lines.extend(
            [
                "    if (err != ESP_OK)",
                "    {",
                "        return err;",
                "    }",
                "",
            ]
        )

    lines.extend(
        [
            "    return cfg_mgr.commit();",
            "}",
            "",
            "} // namespace PMCore",
            "",
        ]
    )
    return "\n".join(lines)


# =============================================================================
# File Writing (only writes if content changed)
# =============================================================================

def write_if_changed(path, content):
    """Write file only if content differs, to avoid unnecessary rebuilds."""
    path = Path(path)
    if path.exists():
        existing = path.read_text()
        if existing == content:
            return False
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content)
    return True


# =============================================================================
# Merge Binary
# =============================================================================

import shutil
import subprocess


# Fallback partition offsets (used only when CSV parsing is unavailable)
BOOTLOADER_OFFSET = 0x0000
PARTITION_TABLE_OFFSET = 0x8000
NVS_OFFSET = 0x9000
APP_OFFSET = 0x20000

# Default build directory (ESP-IDF convention)
DEFAULT_BUILD_DIR = 'build'
GENERATE_ONLY_FLAGS = ('--output',)
FLASH_SIZE_TO_PARTITION_TABLE = {
    '4MB': 'partitions_4mb_ota.csv',
    '8MB': 'partitions_8mb_ota.csv',
    '16MB': 'partitions.csv',
}
FLASH_SIZE_TO_KCONFIG = {
    '2MB': 'CONFIG_ESPTOOLPY_FLASHSIZE_2MB',
    '4MB': 'CONFIG_ESPTOOLPY_FLASHSIZE_4MB',
    '8MB': 'CONFIG_ESPTOOLPY_FLASHSIZE_8MB',
    '16MB': 'CONFIG_ESPTOOLPY_FLASHSIZE_16MB',
}
FLASH_MODE_TO_KCONFIG = {
    'qio': 'CONFIG_ESPTOOLPY_FLASHMODE_QIO',
    'qout': 'CONFIG_ESPTOOLPY_FLASHMODE_QOUT',
    'dio': 'CONFIG_ESPTOOLPY_FLASHMODE_DIO',
    'dout': 'CONFIG_ESPTOOLPY_FLASHMODE_DOUT',
}
FLASH_MODE_TO_ESPTOOL = {
    'qio': 'dio',
    'qout': 'dio',
    'dio': 'dio',
    'dout': 'dout',
}
FLASH_FREQ_TO_KCONFIG = {
    '20m': 'CONFIG_ESPTOOLPY_FLASHFREQ_20M',
    '26m': 'CONFIG_ESPTOOLPY_FLASHFREQ_26M',
    '40m': 'CONFIG_ESPTOOLPY_FLASHFREQ_40M',
    '80m': 'CONFIG_ESPTOOLPY_FLASHFREQ_80M',
}
PSRAM_MODE_TO_KCONFIG = {
    'quad': 'CONFIG_SPIRAM_MODE_QUAD',
    'oct': 'CONFIG_SPIRAM_MODE_OCT',
    'hex': 'CONFIG_SPIRAM_MODE_HEX',
}
PSRAM_SPEED_TO_KCONFIG = {
    '20m': 'CONFIG_SPIRAM_SPEED_20M',
    '26m': 'CONFIG_SPIRAM_SPEED_26M',
    '40m': 'CONFIG_SPIRAM_SPEED_40M',
    '80m': 'CONFIG_SPIRAM_SPEED_80M',
    '120m': 'CONFIG_SPIRAM_SPEED_120M',
    '200m': 'CONFIG_SPIRAM_SPEED_200M',
    '250m': 'CONFIG_SPIRAM_SPEED_250M',
}


def normalize_mcu_target(value):
    if not isinstance(value, str) or value.strip() == '':
        return 'esp32'
    return value.strip().lower().replace('-', '')


def normalize_flash_size(value):
    if value is None:
        return '4MB'
    text = str(value).strip().upper()
    if text.endswith('M') and not text.endswith('MB'):
        text = f'{text}B'
    return text


def normalize_freq_token(value, default):
    if value is None:
        return default
    text = str(value).strip().lower()
    if text.endswith('mhz'):
        text = text[:-3] + 'm'
    return text


def normalize_flash_mode(value):
    if value is None:
        return 'dio'
    return str(value).strip().lower()


def get_esptool_flash_mode(value):
    return FLASH_MODE_TO_ESPTOOL.get(normalize_flash_mode(value), normalize_flash_mode(value))


def get_board_build_config(board_config):
    board = board_config.get('board', {})
    build = board_config.get('build', {})
    if not isinstance(build, dict):
        build = {}

    target = normalize_mcu_target(build.get('target', board.get('mcu', 'esp32')))
    flash_size = normalize_flash_size(build.get('flash_size', '4MB'))
    flash_mode = normalize_flash_mode(build.get('flash_mode', 'dio'))
    flash_freq = normalize_freq_token(build.get('flash_freq', '40m'), '40m')
    partition_table = build.get('partition_table')
    if not isinstance(partition_table, str) or partition_table.strip() == '':
        partition_table = FLASH_SIZE_TO_PARTITION_TABLE.get(flash_size, 'partitions_4mb_ota.csv')

    psram = build.get('psram', {})
    if not isinstance(psram, dict):
        psram = {}

    return {
        'target': target,
        'flash_size': flash_size,
        'flash_mode': flash_mode,
        'flash_freq': flash_freq,
        'partition_table': partition_table.strip(),
        'console': build.get('console', 'uart_default'),
        'psram': psram,
    }


def is_mdns_enabled(board_config):
    """Return True when the board announces itself over mDNS (default on)."""
    wifi = board_config.get('wifi', {})
    if not isinstance(wifi, dict):
        return True
    return parse_bool(wifi.get('mdns', True), True)


def is_bluetooth_enabled(board_config):
    """Return True when the board opts in to the BLE setup service."""
    bluetooth = board_config.get('bluetooth', {})
    if not isinstance(bluetooth, dict):
        return False
    return parse_bool(bluetooth.get('enabled', False), False)


def bluetooth_sdkconfig_lines():
    """NimBLE Kconfig for the BLE setup service.

    The first seven entries mirror ESP-Miner sdkconfig.defaults so the radio behaves identically.
    The central/observer roles are switched off because the service is peripheral-only, and the
    NimBLE host heap is pushed into PSRAM: internal DRAM during SoftAP provisioning is the tightest
    budget in the product.
    """
    return [
        'CONFIG_BT_ENABLED=y',
        'CONFIG_BT_NIMBLE_ENABLED=y',
        '# CONFIG_BT_BLUEDROID_ENABLED is not set',
        'CONFIG_BT_NIMBLE_ROLE_PERIPHERAL=y',
        'CONFIG_BT_NIMBLE_ROLE_BROADCASTER=y',
        'CONFIG_BT_NIMBLE_MAX_CONNECTIONS=1',
        'CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU=256',
        '# CONFIG_BT_NIMBLE_ROLE_CENTRAL is not set',
        '# CONFIG_BT_NIMBLE_ROLE_OBSERVER is not set',
        'CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL=y',
        # IDF's 4096 left 672 bytes free (16 %) after a setup session on the
        # Bitcube; 5120 restores >= 20 %. Internal heap, and only while BLE runs.
        'CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE=5120',
        # Controller capabilities we never use. The service only advertises and
        # accepts one connection, so scanning (and the duplicate-report cache
        # and advertising-report flow control that hang off it) is dead weight,
        # and 2 activities cover 1 adv + 1 connection at 828 bytes each.
        'CONFIG_BT_CTRL_BLE_MAX_ACT=2',
        '# CONFIG_BT_CTRL_BLE_SCAN is not set',
        '# CONFIG_BT_CTRL_BLE_SCAN_DUPL is not set',
    ]


def should_embed_web_ui_dashboard(board_config):
    """Return true when board should embed full dashboard static assets."""
    web_ui = board_config.get('web_ui', {})
    if not isinstance(web_ui, dict):
        return True
    return parse_bool(web_ui.get('embed_dashboard', True), True)


def web_ui_choice(board_config, key):
    """A web_ui string of the board YAML, or '' when the board leaves it to the default."""
    web_ui = board_config.get('web_ui', {})
    value = web_ui.get(key) if isinstance(web_ui, dict) else None
    return value.strip() if isinstance(value, str) else ''


def usb_serial_jtag_console_lines():
    """Kconfig lines that put the console (output and stdin) on USB-Serial-JTAG."""
    return [
        '# CONFIG_ESP_CONSOLE_UART_DEFAULT is not set',
        '# CONFIG_ESP_CONSOLE_USB_CDC is not set',
        'CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y',
        '# CONFIG_ESP_CONSOLE_UART_CUSTOM is not set',
        '# CONFIG_ESP_CONSOLE_NONE is not set',
        'CONFIG_ESP_CONSOLE_SECONDARY_NONE=y',
        '# CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG is not set',
    ]


def production_test_forces_usb_console(board_config):
    """A QC image talks to its host over native USB on every ESP32-S3 board."""
    return get_board_build_config(board_config)['target'] == 'esp32s3'


def production_test_sdkconfig_lines(board_config):
    """The symbols a production-test (QC) image adds to the board's defaults."""
    lines = []
    if production_test_forces_usb_console(board_config):
        lines.extend(usb_serial_jtag_console_lines())
    # Log lines share the console with the JSON link; colour escapes would land
    # in front of the "# " prefix the host filters on.
    lines.append('# CONFIG_LOG_COLORS is not set')
    lines.append('CONFIG_PM_PRODUCTION_TEST=y')
    return lines


def generate_board_sdkconfig_defaults(board_config, production_test=False):
    build = get_board_build_config(board_config)
    lines = [
        '# Generated from boards/<board>.yaml. Do not edit by hand.',
        f'CONFIG_IDF_TARGET="{build["target"]}"',
    ]

    flash_size_key = FLASH_SIZE_TO_KCONFIG.get(build['flash_size'])
    if flash_size_key is not None:
        lines.append(f'{flash_size_key}=y')
    flash_mode_key = FLASH_MODE_TO_KCONFIG.get(build['flash_mode'])
    if flash_mode_key is not None:
        lines.append(f'{flash_mode_key}=y')
    flash_freq_key = FLASH_FREQ_TO_KCONFIG.get(build['flash_freq'])
    if flash_freq_key is not None:
        lines.append(f'{flash_freq_key}=y')

    lines.extend([
        'CONFIG_PARTITION_TABLE_CUSTOM=y',
        f'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="{build["partition_table"]}"',
    ])

    console = str(build.get('console', 'uart_default')).strip().lower()
    if console == 'usb_serial_jtag':
        lines.extend(usb_serial_jtag_console_lines())
    elif console == 'none':
        lines.extend([
            '# CONFIG_ESP_CONSOLE_UART_DEFAULT is not set',
            '# CONFIG_ESP_CONSOLE_USB_CDC is not set',
            '# CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG is not set',
            '# CONFIG_ESP_CONSOLE_UART_CUSTOM is not set',
            'CONFIG_ESP_CONSOLE_NONE=y',
            'CONFIG_ESP_CONSOLE_SECONDARY_NONE=y',
            '# CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG is not set',
        ])

    psram = build['psram']
    if psram.get('enabled', False):
        lines.append('CONFIG_SPIRAM=y')
        psram_mode = PSRAM_MODE_TO_KCONFIG.get(str(psram.get('mode', '')).strip().lower())
        if psram_mode is not None:
            lines.append(f'{psram_mode}=y')
        psram_speed = PSRAM_SPEED_TO_KCONFIG.get(
            normalize_freq_token(psram.get('speed', '40m'), '40m')
        )
        if psram_speed is not None:
            lines.append(f'{psram_speed}=y')
        if psram.get('use_malloc', True):
            lines.append('CONFIG_SPIRAM_USE_MALLOC=y')
        malloc_always_internal = psram.get('malloc_always_internal')
        if malloc_always_internal is not None:
            lines.append(f'CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL={int(malloc_always_internal)}')
        if psram.get('try_allocate_wifi_lwip', False):
            lines.append('CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y')
        if psram.get('allow_bss_external', False):
            lines.append('CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y')

    if is_bluetooth_enabled(board_config):
        lines.extend(bluetooth_sdkconfig_lines())

    logging_cfg = board_config.get('logging', {})
    if not isinstance(logging_cfg, dict):
        logging_cfg = {}

    log_level_raw = logging_cfg.get('level', 'INFO')
    if isinstance(log_level_raw, str):
        log_level_name = log_level_raw.strip().upper()
    else:
        log_level_name = 'INFO'

    log_level_map = {
        'NONE': ('NONE', 0),
        'ERROR': ('ERROR', 1),
        'WARN': ('WARN', 2),
        'WARNING': ('WARN', 2),
        'INFO': ('INFO', 3),
        'DEBUG': ('DEBUG', 4),
        'VERBOSE': ('VERBOSE', 5),
    }
    selected_level, selected_numeric = log_level_map.get(log_level_name, ('INFO', 3))

    lines.append(f'CONFIG_LOG_DEFAULT_LEVEL_{selected_level}=y')
    lines.append(f'CONFIG_LOG_DEFAULT_LEVEL={selected_numeric}')
    lines.append(f'CONFIG_LOG_MAXIMUM_LEVEL_{selected_level}=y')
    lines.append(f'CONFIG_LOG_MAXIMUM_LEVEL={selected_numeric}')

    if production_test:
        lines.extend(production_test_sdkconfig_lines(board_config))

    return '\n'.join(lines) + '\n'


def sync_debug_fault_injection_sdkconfig(sdkconfig_path, enabled):
    """Force CONFIG_PM_DEBUG_FAULT_INJECTION in the build sdkconfig.

    Enforced on every build, off as well as on: a build directory that once
    produced a test image must never carry the injection endpoint into a release.
    """
    path = Path(sdkconfig_path)
    key = 'CONFIG_PM_DEBUG_FAULT_INJECTION'
    active_line = f'{key}=y' if enabled else f'# {key} is not set'
    if not path.exists():
        if enabled:
            # ESP-IDF fills every other symbol from the defaults on first configure.
            path.write_text(active_line + '\n', encoding='utf-8', newline='\n')
        return

    with path.open('r', encoding='utf-8', newline='') as fh:
        lines = fh.read().splitlines()

    filtered = [line for line in lines
                if not line.startswith(f'{key}=') and line.strip() != f'# {key} is not set']
    filtered.append(active_line)
    path.write_text('\n'.join(filtered) + '\n', encoding='utf-8', newline='\n')


def sync_production_test_sdkconfig(sdkconfig_path, enabled, board_config=None):
    """Force CONFIG_PM_PRODUCTION_TEST (and the QC console) in the build sdkconfig.

    Enforced on every build, off as well as on: a build directory that once
    produced a QC image must never carry the host link into a release. When on,
    the console symbols of the QC image are forced too, so a build directory
    made before the override still talks over native USB.
    """
    path = Path(sdkconfig_path)
    key = 'CONFIG_PM_PRODUCTION_TEST'
    forced = [f'{key}=y'] if enabled else [f'# {key} is not set']
    if enabled and board_config is not None:
        forced = production_test_sdkconfig_lines(board_config)
    forced_keys = {line.split('=')[0] if '=' in line else line.split()[1] for line in forced}
    if not path.exists():
        if enabled:
            # ESP-IDF fills every other symbol from the defaults on first configure.
            path.write_text('\n'.join(forced) + '\n', encoding='utf-8', newline='\n')
        return

    with path.open('r', encoding='utf-8', newline='') as fh:
        lines = fh.read().splitlines()

    def names_forced_key(line):
        stripped = line.strip()
        if stripped.startswith('# ') and stripped.endswith(' is not set'):
            return stripped.split()[1] in forced_keys
        return stripped.split('=')[0] in forced_keys if '=' in stripped else False

    filtered = [line for line in lines if not names_forced_key(line)]
    filtered.extend(forced)
    path.write_text('\n'.join(filtered) + '\n', encoding='utf-8', newline='\n')


# The burn-in station's certificate for timeapi.io and mempool.space: a burn-in image trusts it on
# top of the public CAs so it runs against the station's simulated services. Relative to the
# source root that holds it.
BURN_IN_CERT = 'tools/burn_in/qc_station_cert.pem'


def burn_in_cert():
    """The burn-in station's certificate, from the source root that has it; None when none does."""
    return next((root / BURN_IN_CERT for root in source_roots() if (root / BURN_IN_CERT).exists()), None)


def burn_in_sdkconfig_lines():
    """The symbols a burn-in image adds to a release build."""
    return [
        'CONFIG_MBEDTLS_CUSTOM_CERTIFICATE_BUNDLE=y',
        f'CONFIG_MBEDTLS_CUSTOM_CERTIFICATE_BUNDLE_PATH="{burn_in_cert()}"',
    ]


def sync_burn_in_sdkconfig(sdkconfig_path, enabled):
    """Force the station certificate into the bundle of a burn-in image, and out of every other.

    Enforced on every build, off as well as on: a build directory that once produced a
    burn-in image must never carry the station's trust into a release.
    """
    path = Path(sdkconfig_path)
    keys = ('CONFIG_MBEDTLS_CUSTOM_CERTIFICATE_BUNDLE', 'CONFIG_MBEDTLS_CUSTOM_CERTIFICATE_BUNDLE_PATH')
    forced = burn_in_sdkconfig_lines() if enabled else [f'# {keys[0]} is not set']
    if not path.exists():
        if enabled:
            path.write_text('\n'.join(forced) + '\n', encoding='utf-8', newline='\n')
        return

    with path.open('r', encoding='utf-8', newline='') as fh:
        lines = fh.read().splitlines()

    def names_key(line):
        stripped = line.strip()
        if stripped.startswith('# ') and stripped.endswith(' is not set'):
            return stripped.split()[1] in keys
        return stripped.split('=')[0] in keys if '=' in stripped else False

    filtered = [line for line in lines if not names_key(line)]
    filtered.extend(forced)
    path.write_text('\n'.join(filtered) + '\n', encoding='utf-8', newline='\n')


def validate_build_config(board_config):
    build = get_board_build_config(board_config)
    errors = []
    if build['flash_size'] not in FLASH_SIZE_TO_KCONFIG:
        errors.append(f"build.flash_size: unsupported value '{build['flash_size']}'")
    if build['flash_mode'] not in FLASH_MODE_TO_KCONFIG:
        errors.append(f"build.flash_mode: unsupported value '{build['flash_mode']}'")
    if build['flash_freq'] not in FLASH_FREQ_TO_KCONFIG:
        errors.append(f"build.flash_freq: unsupported value '{build['flash_freq']}'")
    console = str(build.get('console', 'uart_default')).strip().lower()
    if console not in ('uart_default', 'usb_serial_jtag', 'none'):
        errors.append(
            "build.console: unsupported value "
            f"'{build.get('console')}' (expected uart_default, usb_serial_jtag, or none)"
        )

    partition_path = PROJECT_ROOT / build['partition_table']
    if not partition_path.exists():
        errors.append(f"build.partition_table: file not found: {build['partition_table']}")

    psram = build['psram']
    if psram.get('enabled', False):
        mode = str(psram.get('mode', '')).strip().lower()
        if mode != '' and mode not in PSRAM_MODE_TO_KCONFIG:
            errors.append(f"build.psram.mode: unsupported value '{mode}'")
        speed = normalize_freq_token(psram.get('speed', '40m'), '40m')
        if speed not in PSRAM_SPEED_TO_KCONFIG:
            errors.append(f"build.psram.speed: unsupported value '{speed}'")

    return errors


def find_esptool():
    """Locate esptool.py — prefer the one shipped with ESP-IDF.

    When IDF_PATH is set we use ``python -m esptool`` from the IDF virtual-env
    (found via ``idf_tools.py export --prefer-system``'s PYTHON var, or by
    falling back to ``shutil.which('python3')``).  This avoids running the IDF
    esptool script with the project venv which may lack the ``esptool`` package.
    """
    # 1. Standalone esptool on PATH (works when IDF shell is sourced)
    for executable in ('esptool.py', 'esptool.exe'):
        path = shutil.which(executable)
        if path:
            return [path]

    # 2. esptool as a Python module (``python -m esptool``)
    idf_python = os.environ.get('IDF_PYTHON_ENV_PATH')
    if idf_python:
        python_candidates = (
            os.path.join(idf_python, 'bin', 'python'),             # Linux/macOS
            os.path.join(idf_python, 'Scripts', 'python.exe'),     # Windows
        )
        for candidate in python_candidates:
            if os.path.isfile(candidate):
                return [candidate, '-m', 'esptool']

    return None


def parse_partition_numeric(value):
    """Parse partition CSV numeric token (supports hex and K/M suffix)."""
    if value is None:
        return None
    token = str(value).strip()
    if token == '':
        return None

    suffix = token[-1].lower()
    multiplier = 1
    if suffix in ('k', 'm'):
        token = token[:-1].strip()
        multiplier = 1024 if suffix == 'k' else 1024 * 1024

    try:
        base = int(token, 0)
    except (TypeError, ValueError):
        return None

    if base < 0:
        return None
    return base * multiplier


def resolve_app_partition_offsets(partition_table_csv):
    """Return sorted unique app-partition flash offsets from partition CSV."""
    offsets = [APP_OFFSET]

    if partition_table_csv is None:
        return offsets

    partition_path = resolve_path(partition_table_csv)
    if not partition_path.exists():
        return offsets

    parsed = []
    try:
        with partition_path.open('r', encoding='utf-8') as handle:
            reader = csv.reader(handle)
            for row in reader:
                if not row:
                    continue
                first_cell = str(row[0]).strip()
                if first_cell == '' or first_cell.startswith('#'):
                    continue

                part_type = str(row[1]).strip().lower() if len(row) > 1 else ''
                offset = parse_partition_numeric(row[3] if len(row) > 3 else None)

                if part_type == 'app' and offset is not None:
                    parsed.append(offset)
    except OSError:
        return offsets

    if parsed:
        return sorted(set(parsed))
    return offsets


def resolve_partition_offsets(partition_table_csv):
    """Resolve NVS/app offsets from partition CSV (fallback to defaults)."""
    offsets = {
        'nvs_offset': NVS_OFFSET,
        'app_offset': APP_OFFSET,
    }

    if partition_table_csv is None:
        return offsets

    partition_path = resolve_path(partition_table_csv)
    if not partition_path.exists():
        return offsets

    try:
        with partition_path.open('r', encoding='utf-8') as handle:
            reader = csv.reader(handle)
            for row in reader:
                if not row:
                    continue
                first_cell = str(row[0]).strip()
                if first_cell == '' or first_cell.startswith('#'):
                    continue

                name = first_cell
                part_type = str(row[1]).strip().lower() if len(row) > 1 else ''
                subtype = str(row[2]).strip().lower() if len(row) > 2 else ''
                offset = parse_partition_numeric(row[3] if len(row) > 3 else None)

                if name == 'nvs' and offset is not None:
                    offsets['nvs_offset'] = offset

                if part_type == 'app' and offset is not None:
                    offsets['app_offset'] = offset
                    break
    except OSError:
        return offsets

    return offsets


def merge_bin(build_dir, output_file, board_name, chip='esp32',
              flash_mode='dio', flash_size='4MB', flash_freq='40m',
              include_nvs=True, output_format='raw',
              partition_table_csv=None):
    """Merge bootloader + partition table + app into a single flashable image.

    Args:
        build_dir: ESP-IDF build directory containing compiled binaries
        output_file: Path for the combined output binary
        board_name: Board name for the output filename default
        chip: ESP chip type
        flash_mode: SPI flash mode
        flash_size: Flash size string
        flash_freq: Flash frequency string
        include_nvs: Include nvs.bin at NVS offset when available
        output_format: esptool merge format ('raw', 'hex', or 'uf2')
        partition_table_csv: Optional board partition CSV path to resolve offsets
    """
    build_path = Path(build_dir)
    partition_offsets = resolve_partition_offsets(partition_table_csv)
    nvs_offset = partition_offsets['nvs_offset']
    app_offsets = resolve_app_partition_offsets(partition_table_csv)

    bootloader = build_path / 'bootloader' / 'bootloader.bin'
    partition_table = build_path / 'partition_table' / 'partition-table.bin'
    nvs_bin = build_path / 'nvs.bin'
    app_bin = build_path / 'pm-miner.bin'

    # Validate all required binaries exist
    missing = []
    for label, path in [('bootloader', bootloader),
                        ('partition table', partition_table),
                        ('app binary', app_bin)]:
        if not path.exists():
            missing.append(f"  {label}: {path}")

    if missing:
        print("ERROR: Required binaries not found (run idf.py build first):",
              file=sys.stderr)
        for m in missing:
            print(m, file=sys.stderr)
        sys.exit(1)

    esptool = find_esptool()
    if esptool is None:
        print("ERROR: esptool.py not found. Install with: pip install esptool",
              file=sys.stderr)
        sys.exit(1)

    out_path = Path(output_file)
    out_path.parent.mkdir(parents=True, exist_ok=True)

    cmd = esptool + [
        '--chip', chip,
        'merge-bin',
        '--format', output_format,
        '--flash-mode', get_esptool_flash_mode(flash_mode),
        '--flash-size', flash_size,
        '--flash-freq', flash_freq,
        '-o', str(out_path),
        hex(BOOTLOADER_OFFSET), str(bootloader),
        hex(PARTITION_TABLE_OFFSET), str(partition_table),
    ]

    nvs_included = include_nvs and nvs_bin.exists()
    if nvs_included:
        cmd.extend([hex(nvs_offset), str(nvs_bin)])
    for app_offset in app_offsets:
        cmd.extend([hex(app_offset), str(app_bin)])

    mode = "with NVS defaults" if nvs_included else "without NVS partition"
    print(f"Merging binaries for {board_name} ({mode}):")
    print(f"  {hex(BOOTLOADER_OFFSET):>8s}  {bootloader}")
    print(f"  {hex(PARTITION_TABLE_OFFSET):>8s}  {partition_table}")
    if nvs_included:
        print(f"  {hex(nvs_offset):>8s}  {nvs_bin}")
    elif include_nvs and not nvs_bin.exists():
        print("  NOTE: nvs.bin not found, merged image omits NVS partition")
    for app_offset in app_offsets:
        print(f"  {hex(app_offset):>8s}  {app_bin}")

    result = subprocess.run(cmd, capture_output=True, text=True)
    if result.returncode != 0:
        print(f"ERROR: esptool merge-bin failed:\n{result.stderr}", file=sys.stderr)
        sys.exit(1)

    size_kb = out_path.stat().st_size / 1024
    print(f"  Output: {out_path} ({size_kb:.0f} KB, format={output_format})")


def resolve_path(path_value):
    """Resolve path relative to project root unless already absolute."""
    path = Path(path_value)
    if path.is_absolute():
        return path
    return PROJECT_ROOT / path


def resolve_board_yaml(board):
    """The YAML of a board given by name, or by path when it ends in .yaml. Exits when missing."""
    if str(board).endswith('.yaml'):
        path = Path(board)
        if path.exists():
            return path
        raise SystemExit(f"ERROR: Board YAML not found: {path}")
    boards = board_files()
    if board not in boards:
        raise SystemExit(f"ERROR: No board named '{board}'. Available boards: {', '.join(sorted(boards))}")
    return boards[board]


def resolve_build_dir(build_dir):
    """A build directory path; a relative one is in the last source root."""
    return source_roots()[-1] / build_dir


def find_idf_cmd():
    """Resolve an idf.py command list that is executable on this host."""
    idf_path = os.environ.get('IDF_PATH')
    idf_script = None
    if idf_path:
        candidate = Path(idf_path) / 'tools' / 'idf.py'
        if candidate.exists():
            idf_script = str(candidate)

    # Preferred: run IDF's own Python from the activated virtual environment.
    idf_python_env = os.environ.get('IDF_PYTHON_ENV_PATH')
    if idf_python_env and idf_script:
        python_candidates = [
            Path(idf_python_env) / 'Scripts' / 'python.exe',  # Windows
            Path(idf_python_env) / 'bin' / 'python',          # Linux/macOS
        ]
        for py in python_candidates:
            if py.is_file():
                return [str(py), idf_script]

    # On Windows, subprocess cannot execute a .py script directly by name.
    # Prefer the installed idf.py launcher executable when available.
    idf_exe = shutil.which('idf.py.exe')
    if idf_exe:
        return [idf_exe]

    idf_on_path = shutil.which('idf.py')
    if idf_on_path:
        if idf_on_path.lower().endswith('.py'):
            return [sys.executable, idf_on_path]
        return [idf_on_path]

    if idf_script:
        return [sys.executable, idf_script]

    return None


def toolchain_flags_have_duplicate_picolibc_specs(build_path):
    """Return true when an existing ESP-IDF build dir has stale duplicate specs."""
    flag_paths = [
        Path(build_path) / 'toolchain' / 'cflags',
        Path(build_path) / 'toolchain' / 'cxxflags',
        Path(build_path) / 'toolchain' / 'asmflags',
    ]
    for flag_path in flag_paths:
        if not flag_path.exists():
            continue
        text = flag_path.read_text(encoding='utf-8', errors='replace')
        matches = re.findall(r'-specs[=\s][^\s"]*picolibc\.specs', text)
        matches += re.findall(r'-specs[=\s]"[^"]*picolibc\.specs"', text)
        if len(matches) > 1:
            return True
    return False


def remove_stale_picolibc_build_dir_if_needed(build_path, project_root=PROJECT_ROOT):
    """Remove only generated build dirs with stale duplicate picolibc specs."""
    build_path = Path(build_path)
    if not build_path.exists():
        return False
    if not toolchain_flags_have_duplicate_picolibc_specs(build_path):
        return False

    resolved_build = build_path.resolve()
    resolved_project = Path(project_root).resolve()
    try:
        resolved_build.relative_to(resolved_project)
    except ValueError:
        raise RuntimeError(
            f"refusing to remove stale ESP-IDF build dir outside project: {resolved_build}"
        )

    if resolved_build == resolved_project:
        raise RuntimeError("refusing to remove project root as ESP-IDF build dir")

    print(f"WARNING: Removing stale ESP-IDF build dir with duplicate picolibc specs: {resolved_build}")
    shutil.rmtree(resolved_build)
    return True


def run_idf_build(board_name, build_dir, board_config, debug_inject=False, production_test=False,
                  burn_in=False, mark_dirty=False):
    """Run ESP-IDF build for a board into the selected build directory."""
    build_config = get_board_build_config(board_config)
    build_path = resolve_build_dir(build_dir)
    # Keep an isolated sdkconfig per build directory so board-specific
    # sdkconfig.defaults overlays take effect deterministically.
    sdkconfig_path = build_path / 'sdkconfig'
    build_path.mkdir(parents=True, exist_ok=True)
    sync_debug_fault_injection_sdkconfig(sdkconfig_path, debug_inject)
    sync_production_test_sdkconfig(sdkconfig_path, production_test, board_config)
    sync_burn_in_sdkconfig(sdkconfig_path, burn_in)
    idf_cmd = find_idf_cmd()
    if idf_cmd is None:
        print("ERROR: idf.py not found. Activate ESP-IDF environment first.",
              file=sys.stderr)
        sys.exit(1)

    cmd = idf_cmd + [
        '-B',
        str(build_path),
        f'-DSDKCONFIG={sdkconfig_path}',
        f'-DPM_BOARD={board_name}',
        f'-DIDF_TARGET={build_config["target"]}',
        # Every build names its roots, dirty mark and kind, so a cached value cannot leak
        # between images.
        f'-DPM_EXTRA_ROOTS={";".join(root.as_posix() for root in _EXTRA_ROOTS)}',
        f'-DPM_MARK_DIRTY={"ON" if mark_dirty else "OFF"}',
        f'-DPM_IMAGE_KIND={"qc" if production_test else ("burnin" if burn_in else "release")}',
        'build',
    ]
    print(f"Running ESP-IDF build for board '{board_name}':")
    print(f"  {' '.join(cmd)}")
    try:
        result = subprocess.run(cmd, check=False, cwd=PROJECT_ROOT)
    except (FileNotFoundError, OSError) as exc:
        print(f"ERROR: Unable to execute IDF build command: {exc}",
              file=sys.stderr)
        sys.exit(1)

    if result.returncode != 0:
        print(f"ERROR: idf.py build failed for board '{board_name}'",
              file=sys.stderr)
        sys.exit(result.returncode)


# =============================================================================
# Main
# =============================================================================

def run_generators(manifests, output_dir):
    """Run the generator scripts the manifests declare; returns the outputs that changed.

    A `generators:` entry names a script (path relative to its manifest) and the header it
    writes to the generated directory.
    """
    changed = []
    for manifest in manifests.values():
        for generator in manifest.get('generators') or []:
            script = (Path(manifest['_path']).parent / generator['script']).resolve()
            output = output_dir / generator['output']
            previous = output.read_text(encoding='utf-8') if output.exists() else None
            result = subprocess.run([sys.executable, str(script), '--output', str(output)],
                                    check=False, cwd=PROJECT_ROOT)
            if result.returncode != 0:
                print(f"ERROR: {script.name} failed", file=sys.stderr)
                sys.exit(result.returncode)
            if output.read_text(encoding='utf-8') != previous:
                changed.append(generator['output'])
    return changed


def cmd_list(_args):
    """Print every board, where it comes from and what it would be built without."""
    manifests = load_manifests(*component_dirs())
    for name, path in sorted(board_files().items()):
        with open(path, 'r', encoding='utf-8') as f:
            board_config, left_out = drop_unprovided_parts(yaml.safe_load(f), manifests)
        missing = missing_drivers(board_config, manifests)
        if missing:
            state = f"cannot be built, no driver for: {', '.join(missing)}"
        elif left_out:
            state = f"builds without: {', '.join(left_out)}"
        else:
            state = 'builds'
        print(f"{name:<20} {path.parent.parent.name:<16} {state}")


def cmd_generate(args):
    """Run code generation (default subcommand)."""
    board_path = resolve_board_yaml(args.board)
    output_dir = Path(args.output)

    errors = []

    with open(board_path, 'r') as f:
        board_config = yaml.safe_load(f)

    manifests = load_manifests(*component_dirs())
    set_active_driver_specs(manifests)
    if not manifests:
        print(f"WARNING: No manifest.yaml files found under {component_dirs()}", file=sys.stderr)

    board_config, left_out = drop_unprovided_parts(board_config, manifests)

    for name, m in manifests.items():
        errors += validate_manifest(m, m.get('_path', name))

    errors += validate_board_config(board_config, manifests)

    errors += validate_gpio_conflicts(board_config)
    errors += validate_i2c_conflicts(board_config, manifests)
    errors += validate_uart_bus_references(board_config)
    errors += validate_asic_defaults_vs_manifest(board_config, manifests)
    errors += validate_vr_config_vs_manifest(board_config, manifests)
    errors += validate_voltage_default_source(board_config)
    errors += validate_driver_availability(board_config, manifests)
    errors += validate_build_config(board_config)

    init_phases, cycle_err = topological_sort(manifests)
    if cycle_err:
        errors.append(cycle_err)

    if errors:
        print("Build pipeline validation errors:", file=sys.stderr)
        for err in errors:
            print(f"  ERROR: {err}", file=sys.stderr)
        sys.exit(1)

    if getattr(args, 'burn_in', False):
        board_config = apply_burn_in_params(board_config)

    changed = []

    if write_if_changed(output_dir / 'board_capacity.h', generate_board_capacity_constants(board_config)):
        changed.append('board_capacity.h')

    if write_if_changed(output_dir / 'board_config.h', generate_board_header(board_config)):
        changed.append('board_config.h')

    if write_if_changed(output_dir / 'board_config.cpp', generate_board_source(board_config, manifests)):
        changed.append('board_config.cpp')

    if write_if_changed(output_dir / 'driver_params.h',
                        generate_driver_params_header(board_config, manifests)):
        changed.append('driver_params.h')

    if write_if_changed(output_dir / 'board_identity.cmake',
                        generate_board_identity_cmake(board_config)):
        changed.append('board_identity.cmake')

    if write_if_changed(output_dir / 'component_manifest.h', generate_component_manifest(manifests)):
        changed.append('component_manifest.h')

    if write_if_changed(output_dir / 'init_order.h', generate_init_order(init_phases)):
        changed.append('init_order.h')

    if write_if_changed(output_dir / 'active_drivers.cmake',
                        generate_active_drivers_cmake(board_config, manifests)):
        changed.append('active_drivers.cmake')
    # A stale active_drivers.h from an older build directory; the .cmake file carries the driver
    # list.
    stale_active_drivers_header = output_dir / 'active_drivers.h'
    if stale_active_drivers_header.exists():
        stale_active_drivers_header.unlink()

    if write_if_changed(output_dir / 'nvs_defaults.csv', generate_nvs_defaults_csv(board_config)):
        changed.append('nvs_defaults.csv')

    if write_if_changed(output_dir / 'nvs_defaults_apply.h', generate_nvs_defaults_apply_h()):
        changed.append('nvs_defaults_apply.h')

    if write_if_changed(output_dir / 'nvs_defaults_apply.cpp',
                        generate_nvs_defaults_apply_cpp(board_config)):
        changed.append('nvs_defaults_apply.cpp')

    production_test = bool(getattr(args, 'production_test', False))
    if write_if_changed(output_dir / 'sdkconfig.generated.defaults',
                        generate_board_sdkconfig_defaults(board_config, production_test)):
        changed.append('sdkconfig.generated.defaults')

    changed += run_generators(manifests, output_dir)

    board_name = board_config.get('board', {}).get('name', 'unknown')
    print(f"Build pipeline: {board_name} ({board_path.name})")
    print(f"  Manifests: {len(manifests)} components")
    print(f"  Init order: {' -> '.join(init_phases)}")
    print(f"  Active drivers: {', '.join(sorted(collect_active_platforms(board_config)))}")
    if left_out:
        print(f"  Left out, no source root provides it: {', '.join(left_out)}")
    if changed:
        print(f"  Updated: {', '.join(changed)}")
    else:
        print("  All files up to date")


def cmd_merge(args):
    """Merge bootloader + partition table + app into a single flashable binary."""
    with open(resolve_board_yaml(args.board), 'r') as f:
        board_config = yaml.safe_load(f)

    board_name = board_config.get('board', {}).get('name', 'unknown')
    build_config = get_board_build_config(board_config)

    output_file = args.output_file
    include_nvs = not args.without_nvs
    if output_file is None:
        suffix = '.bin' if include_nvs else '_no_nvs.hex'
        output_file = os.path.join(args.build_dir, f'{board_name}{suffix}')

    merge_bin(
        build_dir=args.build_dir,
        output_file=output_file,
        board_name=board_name,
        chip=build_config['target'],
        flash_mode=build_config['flash_mode'],
        flash_size=build_config['flash_size'],
        flash_freq=build_config['flash_freq'],
        include_nvs=include_nvs,
        output_format='hex' if not include_nvs else 'raw',
        partition_table_csv=build_config['partition_table'],
    )


def toolchain_prefix(target):
    """The GCC binutils prefix ESP-IDF uses for a chip target."""
    if target in ('esp32', 'esp32s2', 'esp32s3'):
        return f'xtensa-{target}-elf-'
    return 'riscv32-esp-elf-'


def check_ext_ram_bss(build_path, target):
    """Fail the build when initial data was placed in PSRAM .bss (lost at boot)."""
    result = subprocess.run(
        [sys.executable, str(PROJECT_ROOT / 'tools' / 'check_ext_ram_bss.py'), str(build_path),
         '--tool-prefix', toolchain_prefix(target)],
        check=False,
    )
    if result.returncode != 0:
        print("ERROR: PSRAM .bss check failed (tools/check_ext_ram_bss.py)", file=sys.stderr)
        sys.exit(1)


ESPRESSIF_LIBRARIES_NOTICE = """\
NOTICE: this image contains Espressif's Wi-Fi, PHY, coexistence and Bluetooth controller
libraries. ESP-IDF fetches them from Espressif as binaries under the Apache License 2.0, without
source code. They are not part of this project or its GPL-3.0 licence. If you pass this image on,
check the licence terms yourself (BUILD.md section 1)."""


def cmd_build(args):
    """Run end-to-end firmware build and emit merged images (with and without NVS)."""
    board_name = args.board
    board_path = resolve_board_yaml(board_name)

    with open(board_path, 'r') as f:
        board_config = yaml.safe_load(f)
    build_config = get_board_build_config(board_config)

    debug_inject = bool(getattr(args, 'debug_inject', False))
    production_test = bool(getattr(args, 'production_test', False))
    burn_in = bool(getattr(args, 'burn_in', False))
    if production_test and 'production_test' not in provided_types(load_manifests(*component_dirs())):
        raise SystemExit("ERROR: --production-test needs a source root with a production_test component")
    if burn_in and burn_in_cert() is None:
        raise SystemExit(f"ERROR: --burn-in needs a source root with {BURN_IN_CERT}")
    build_dir = args.build_dir
    if build_dir is None:
        # A test image gets its own directory so the release one is never rebuilt
        # with the injection endpoint or the QC link in it.
        if debug_inject:
            build_dir = f'build_{board_name}_inject'
        elif production_test:
            build_dir = f'build_{board_name}_qc'
        elif burn_in:
            build_dir = f'build_{board_name}_burnin'
        else:
            build_dir = f'build_{board_name}'
    build_path = resolve_build_dir(build_dir)
    output_with_nvs = build_path / f'{board_name}.bin'
    output_without_nvs = build_path / f'{board_name}_no_nvs.hex'

    # Always regenerate board-derived artefacts for the selected board before idf.py.
    # This prevents cross-board contamination when switching boards in one workspace.
    generated_dir = PROJECT_ROOT / 'components' / 'core' / 'generated'
    cmd_generate(
        argparse.Namespace(
            board=str(board_path),
            output=str(generated_dir),
            production_test=production_test,
            burn_in=burn_in,
        )
    )

    remove_stale_picolibc_build_dir_if_needed(build_path, project_root=source_roots()[-1])

    run_idf_build(board_name, build_path, board_config, debug_inject=debug_inject,
                  production_test=production_test, burn_in=burn_in,
                  mark_dirty=bool(getattr(args, 'mark_dirty', False)))
    check_ext_ram_bss(build_path, build_config['target'])

    merge_bin(
        build_dir=str(build_path),
        output_file=str(output_with_nvs),
        board_name=board_name,
        chip=build_config['target'],
        flash_mode=build_config['flash_mode'],
        flash_size=build_config['flash_size'],
        flash_freq=build_config['flash_freq'],
        include_nvs=True,
        output_format='raw',
        partition_table_csv=build_config['partition_table'],
    )

    merge_bin(
        build_dir=str(build_path),
        output_file=str(output_without_nvs),
        board_name=board_name,
        chip=build_config['target'],
        flash_mode=build_config['flash_mode'],
        flash_size=build_config['flash_size'],
        flash_freq=build_config['flash_freq'],
        include_nvs=False,
        output_format='hex',
        partition_table_csv=build_config['partition_table'],
    )

    print("Build complete:")
    print(f"  With NVS defaults: {output_with_nvs}")
    print(f"  Preserve device NVS: {output_without_nvs} (sparse Intel HEX)")
    print(ESPRESSIF_LIBRARIES_NOTICE)


def main():
    known_commands = ("generate", "merge_bin", "build", "list", "-h", "--help")
    if len(sys.argv) > 1 and sys.argv[1] not in known_commands:
        # Backward-compatible CLI:
        # - Legacy generate syntax: build_pipeline.py --board ... --output ...
        # - New shorthand build syntax: build_pipeline.py <board_name>
        if sys.argv[1].startswith('-') or any(flag in sys.argv[2:] for flag in GENERATE_ONLY_FLAGS):
            sys.argv.insert(1, "generate")
        else:
            sys.argv.insert(1, "build")

    parser = argparse.ArgumentParser(description='PM-Miner Build Pipeline')
    roots = argparse.ArgumentParser(add_help=False)
    roots.add_argument(
        '--extra-root',
        action='append',
        default=[],
        metavar='DIR',
        help='Source root laid over this repo: its boards/, components/ and product.yaml join the '
             'build. Repeatable; build directories and the firmware version belong to the last one.'
    )
    roots.add_argument(
        '--mark-dirty',
        action='store_true',
        help="build: end the firmware version in -dirty whatever git says, for a caller whose build "
             "holds changes that git does not see"
    )
    subparsers = parser.add_subparsers(dest='command', required=True)

    build_parser = subparsers.add_parser(
        'build',
        parents=[roots],
        help='Build firmware for a board and emit merged binaries (with and without NVS)'
    )
    build_parser.add_argument('board', help='Board name (matches boards/<name>.yaml)')
    build_parser.add_argument(
        '--build-dir',
        default=None,
        help='Build output directory (default: build_<board_name>)'
    )
    image_kind = build_parser.add_mutually_exclusive_group()
    image_kind.add_argument(
        '--debug-inject',
        action='store_true',
        help='Test image with POST /api/debug/inject (CONFIG_PM_DEBUG_FAULT_INJECTION); '
             'builds into build_<board_name>_inject unless --build-dir is given. Never ship it.'
    )
    image_kind.add_argument(
        '--production-test',
        action='store_true',
        help='Production-test (QC) image: the host-driven JSON link replaces mining '
             '(CONFIG_PM_PRODUCTION_TEST, console on native USB, version <ota_id>@qc-...); '
             'builds into build_<board_name>_qc unless --build-dir is given. Never ship it.'
    )
    image_kind.add_argument(
        '--burn-in',
        action='store_true',
        help='Burn-in image: the release firmware that also trusts the burn-in station\'s certificate '
             f'({BURN_IN_CERT}) for its simulated services, version <ota_id>@burnin-...; '
             'builds into build_<board_name>_burnin unless --build-dir is given. Never ship it.'
    )

    subparsers.add_parser('list', parents=[roots],
                          help='List the boards of every source root and what each is built without')

    gen_parser = subparsers.add_parser('generate', parents=[roots],
                                       help='Generate board config and manifests')
    gen_parser.add_argument('--board', required=True, help='Board name, or path to a board YAML file')
    gen_parser.add_argument('--output', required=True,
                            help='Output directory for generated files')
    gen_parser.add_argument('--production-test', action='store_true',
                            help='Generate the sdkconfig defaults of a production-test (QC) image')
    gen_parser.add_argument('--burn-in', action='store_true',
                            help="Generate for a burn-in image: each ASIC entry's burn_in block applies")

    merge_parser = subparsers.add_parser('merge_bin', parents=[roots],
                                         help='Merge binaries into single flashable image')
    merge_parser.add_argument('--board', required=True, help='Board name, or path to a board YAML file')
    merge_parser.add_argument('--build-dir', default=DEFAULT_BUILD_DIR,
                              help=f'ESP-IDF build directory (default: {DEFAULT_BUILD_DIR})')
    merge_parser.add_argument('--output-file', default=None,
                              help='Output image path (default: build/<board_name>.bin or <board_name>_no_nvs.hex)')
    merge_parser.add_argument('--without-nvs', action='store_true',
                              help='Exclude nvs.bin to preserve existing device NVS settings')

    args = parser.parse_args()
    set_extra_roots(args.extra_root)

    if args.command == 'build':
        cmd_build(args)
    elif args.command == 'list':
        cmd_list(args)
    elif args.command == 'merge_bin':
        cmd_merge(args)
    else:
        cmd_generate(args)


if __name__ == "__main__":
    main()
