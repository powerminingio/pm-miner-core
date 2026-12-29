#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""
Static compliance audit for production code.

This suite enforces a strict lexical subset of high-impact MISRA C/C++ rules.
"""

from __future__ import annotations

import pathlib
import re
import sys
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from source_text import SOURCE_ROOTS, relative_path, scrub_comments_and_literals  # noqa: E402

# Production firmware code only; test code is excluded.
SOURCE_DIRS = tuple(root / name for root in SOURCE_ROOTS for name in ("components", "main"))

SOURCE_SUFFIXES = {
    ".c",
    ".cc",
    ".cpp",
    ".cxx",
    ".h",
    ".hh",
    ".hpp",
}

# Generated files are pipeline artifacts and should not participate in
# compliance gating. Their directories are gitignored, so excluding them keeps
# the scope the same whether or not a build has run.
EXCLUDED_PATH_PARTS = (
    "/generated/",
    # Third-party code held at an upstream revision; see docs/MISRA_DEVIATIONS.md.
    "components/vendor/",
)

RULE_PATTERNS = (
    ("MISRA C++ 18-4-1", "dynamic heap allocation (`new`)", re.compile(r"\bnew\b")),
    (
        "MISRA C++ 18-4-1",
        "dynamic heap deallocation (`delete`)",
        # Match real delete expressions and ignore '= delete;' special members.
        re.compile(r"\bdelete\b\s*(\[\s*\])?\s*[^;\s][^;]*;"),
    ),
    (
        "MISRA C/C++ 18-4-1",
        "dynamic heap allocation (`malloc`)",
        re.compile(r"\bmalloc\s*\("),
    ),
    (
        "MISRA C/C++ 18-4-1",
        "dynamic heap allocation (`calloc`)",
        re.compile(r"\bcalloc\s*\("),
    ),
    (
        "MISRA C/C++ 18-4-1",
        "dynamic heap allocation (`realloc`)",
        re.compile(r"\brealloc\s*\("),
    ),
    (
        "MISRA C++ 18-4-1",
        "dynamic heap allocation (`std::make_unique`)",
        re.compile(r"\bstd::make_unique\s*<"),
    ),
    (
        "MISRA C++ 18-4-1",
        "dynamic heap allocation (`std::make_shared`)",
        re.compile(r"\bstd::make_shared\s*<"),
    ),
    ("MISRA C++ 5-2-7", "`dynamic_cast` usage", re.compile(r"\bdynamic_cast\s*<")),
    ("MISRA C++ 5-2-8", "`typeid` usage", re.compile(r"\btypeid\s*\(")),
    ("MISRA C++ 15-0-1", "`try` block usage", re.compile(r"\btry\b")),
    ("MISRA C++ 15-0-1", "`catch` block usage", re.compile(r"\bcatch\b")),
    ("MISRA C++ 15-0-1", "`throw` usage", re.compile(r"\bthrow\b")),
    ("MISRA C++ 6-6-1", "`goto` usage", re.compile(r"\bgoto\b")),
    ("MISRA C++ 5-2-4", "`reinterpret_cast` usage", re.compile(r"\breinterpret_cast\s*<")),
)

RUNTIME_ALLOCATION_PATTERNS = (
    ("heap-backed STL container", re.compile(r"\bstd::vector\b|#\s*include\s*<vector>")),
    ("heap-backed STL map", re.compile(r"\bstd::map\b|#\s*include\s*<map>")),
    ("heap-backed STL string", re.compile(r"\bstd::string\b|#\s*include\s*<string>")),
    ("heap-backed callable wrapper", re.compile(r"\bstd::function\b|#\s*include\s*<functional>")),
    ("heap-owning smart pointer", re.compile(r"\bstd::unique_ptr\b|#\s*include\s*<memory>")),
    ("dynamic FreeRTOS mutex", re.compile(r"\bxSemaphoreCreateMutex\s*\(")),
    ("dynamic FreeRTOS queue", re.compile(r"\bxQueueCreate\s*\(")),
    ("dynamic FreeRTOS task", re.compile(r"\bxTaskCreate\s*\(")),
    ("dynamic FreeRTOS event group", re.compile(r"\bxEventGroupCreate\s*\(")),
    ("dynamic ESP timer", re.compile(r"\besp_timer_create\s*\(")),
)


def is_excluded_source(rel_path: str) -> bool:
    """Return True when a source path should be excluded from audit."""
    if any(part in rel_path for part in EXCLUDED_PATH_PARTS):
        return True
    return False


def source_files() -> list[pathlib.Path]:
    """Return production C/C++ source/header files to audit."""
    files: list[pathlib.Path] = []
    for base in SOURCE_DIRS:
        for path in base.rglob("*"):
            if not path.is_file():
                continue
            if path.suffix not in SOURCE_SUFFIXES:
                continue
            rel_path = relative_path(path)
            if is_excluded_source(rel_path):
                continue
            files.append(path)
    return sorted(files)


def collect_violations() -> list[tuple[str, str, str, int, str]]:
    """Collect compliance violations across production C/C++ code."""
    violations: list[tuple[str, str, str, int, str]] = []
    for path in source_files():
        rel_path = relative_path(path)
        source_text = path.read_text(encoding="utf-8")
        scrubbed = scrub_comments_and_literals(source_text)
        source_lines = source_text.splitlines()

        for line_no, line in enumerate(scrubbed.splitlines(), start=1):
            for rule_id, description, pattern in RULE_PATTERNS:
                if pattern.search(line):
                    snippet = source_lines[line_no - 1] if line_no - 1 < len(source_lines) else ""
                    violations.append((rule_id, description, rel_path, line_no, snippet.strip()))
    return violations


class MisraComplianceTests(unittest.TestCase):
    def test_exclusion_policy_skips_vendored_third_party_sources(self) -> None:
        self.assertTrue(is_excluded_source("components/vendor/secp256k1/src/secp256k1.c"))
        self.assertTrue(is_excluded_source("components/vendor/secp256k1/include/secp256k1.h"))
        self.assertFalse(is_excluded_source("components/pool/sv2/sv2_noise.cpp"))

    def test_scrubber_removes_raw_string_tokens(self) -> None:
        text = (
            'static const char PAGE[] = R"rawliteral(\n'
            "try { throw 1; } catch (...) { goto fail; }\n"
            "new delete dynamic_cast<int*>(p); reinterpret_cast<int*>(p);\n"
            ')rawliteral";\n'
            "int x = 1;\n"
        )
        scrubbed = scrub_comments_and_literals(text)
        self.assertIn("int x = 1;", scrubbed)
        for _, _, pattern in RULE_PATTERNS:
            self.assertIsNone(pattern.search(scrubbed))

    def test_misra_forbidden_constructs_absent(self) -> None:
        violations = collect_violations()
        if not violations:
            return

        lines = ["MISRA compliance audit found forbidden constructs:"]
        for rule_id, description, rel_path, line_no, snippet in violations:
            compact = re.sub(r"\s+", " ", snippet).strip()
            lines.append(
                f"- {rule_id}: {description} at {rel_path}:{line_no} :: `{compact}`"
            )
        self.fail("\n".join(lines))

    def test_runtime_allocation_constructs_absent(self) -> None:
        violations: list[tuple[str, int, str, str]] = []
        for path in source_files():
            rel_path = relative_path(path)
            source_text = path.read_text(encoding="utf-8")
            scrubbed = scrub_comments_and_literals(source_text)
            source_lines = source_text.splitlines()
            for line_no, line in enumerate(scrubbed.splitlines(), start=1):
                for description, pattern in RUNTIME_ALLOCATION_PATTERNS:
                    if pattern.search(line):
                        snippet = source_lines[line_no - 1] if line_no - 1 < len(source_lines) else ""
                        violations.append((rel_path, line_no, description, snippet.strip()))

        if not violations:
            return

        lines = ["Runtime allocation audit found forbidden constructs:"]
        for rel_path, line_no, description, snippet in violations:
            compact = re.sub(r"\s+", " ", snippet).strip()
            lines.append(f"- {description} at {rel_path}:{line_no} :: `{compact}`")
        self.fail("\n".join(lines))


if __name__ == "__main__":
    unittest.main(verbosity=2)
