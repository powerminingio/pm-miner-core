#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Load tools/build_pipeline.py for the suites that unit-test it.

Each call executes a fresh module, so a suite that seeds module state (for
example set_active_driver_specs) cannot leak it into another suite running in
the same process.
"""

from __future__ import annotations

import importlib.util
import pathlib

from source_text import EXTRA_ROOTS

PIPELINE_PATH = pathlib.Path(__file__).resolve().parents[1] / "tools" / "build_pipeline.py"


def load_build_pipeline():
    """Return a freshly executed build_pipeline module, with the run's extra roots laid over it."""
    spec = importlib.util.spec_from_file_location("build_pipeline", PIPELINE_PATH)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"Unable to load {PIPELINE_PATH}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    module.set_extra_roots(EXTRA_ROOTS)
    return module


def grouped_vrs(hash_engine=None, auxiliary=None):
    """A board's voltage regulators grouped by role, as the pipeline returns them."""
    return {
        "hash_engine": list(hash_engine or []),
        "auxiliary": list(auxiliary or []),
    }
