#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Fail a firmware build when an object puts initial data into PSRAM .bss.

`EXT_RAM_BSS_ATTR` places a variable in `.ext_ram.bss`, which the linker script marks NOLOAD and the
startup code only zeroes. When the compiler can constant-initialise the variable (default member
initialisers, or a vtable pointer of a polymorphic class) it emits that initial data into the
section anyway, and the data is silently lost: the object starts as all zeroes. A polymorphic object
then crashes on its first virtual call.

The input sections that carry such data are PROGBITS (with non-zero bytes, or
with relocations, which is how a vtable pointer looks before linking) instead
of NOBITS. This tool lists them from the build's object files.

Usage: check_ext_ram_bss.py BUILD_DIR [--tool-prefix xtensa-esp32s3-elf-]
"""

from __future__ import annotations

import argparse
import pathlib
import re
import shutil
import subprocess
import sys
from dataclasses import dataclass

# Symbols whose lost initial data is harmless, with the reason. Keep this short:
# the fix for anything else is std::optional + emplace() (or internal RAM).
ALLOWED_SYMBOLS = {
    "(anonymous namespace)::s_display_status":
        "memset to zero and rebuilt by IDisplayStatusSource::build() before every use",
    "(anonymous namespace)::s_rendered_status":
        "assigned from s_display_status before every use",
    "(anonymous namespace)::s_bitcube_display_status":
        "rebuilt by IDisplayStatusSource::build() before every use",
    "PMPixelLedUI::(anonymous namespace)::s_display_status":
        "memset to zero and rebuilt by IDisplayStatusSource::build() before every use",
}

_FILE_RE = re.compile(r"^File: (.+)$")
_SECTION_RE = re.compile(r"\]\s+(\S+)\s+([A-Z_]+)\s")
_DUMP_LINE_RE = re.compile(r"^ [0-9a-f]{4,} ((?:[0-9a-f]{2,8} ?){1,4})")
_SYMBOL_RE = re.compile(r"\s(\.ext_ram\.bss\S*)\t[0-9a-f]+\s+(.+)$")


@dataclass(frozen=True)
class Finding:
    obj: str
    section: str
    symbols: tuple[str, ...]


def parse_section_tables(readelf_text: str, single_file: str | None = None) -> dict[str, dict[str, str]]:
    """Map object path -> {section name: section type} from `readelf -S -W` output."""
    tables: dict[str, dict[str, str]] = {}
    current = single_file
    if current is not None:
        tables[current] = {}
    for line in readelf_text.splitlines():
        file_match = _FILE_RE.match(line.strip())
        if file_match:
            current = file_match.group(1)
            tables[current] = {}
            continue
        section_match = _SECTION_RE.search(line)
        if section_match and current is not None:
            tables[current][section_match.group(1)] = section_match.group(2)
    return tables


def suspicious_sections(sections: dict[str, str]) -> list[str]:
    """PSRAM .bss input sections that carry data: PROGBITS (NOBITS is the healthy case)."""
    return sorted(name for name, kind in sections.items()
                  if name.startswith(".ext_ram.bss") and kind == "PROGBITS")


def has_relocations(sections: dict[str, str], section: str) -> bool:
    return (".rela" + section) in sections or (".rel" + section) in sections


def dump_has_nonzero_bytes(objdump_text: str) -> bool:
    """True when `objdump -s -j SECTION` shows any non-zero byte."""
    for line in objdump_text.splitlines():
        match = _DUMP_LINE_RE.match(line)
        if match and re.sub(r"[0\s]", "", match.group(1)):
            return True
    return False


def section_symbols(objdump_t_text: str, section: str) -> tuple[str, ...]:
    """Demangled object symbols defined in SECTION, from `objdump -t -C`."""
    names = []
    for line in objdump_t_text.splitlines():
        match = _SYMBOL_RE.search(line)
        if match and match.group(1) == section and " O " in line:
            names.append(match.group(2).strip())
    return tuple(names)


def _run(tool: str, *args: str) -> str:
    return subprocess.run([tool, *args], capture_output=True, text=True, check=False).stdout


def scan(build_dir: pathlib.Path, readelf: str, objdump: str) -> list[Finding]:
    objects = sorted(str(p) for p in build_dir.rglob("*.obj")) + sorted(str(p) for p in build_dir.rglob("*.o"))
    findings: list[Finding] = []
    batch = 150
    for start in range(0, len(objects), batch):
        chunk = objects[start:start + batch]
        text = _run(readelf, "-S", "-W", *chunk)
        tables = parse_section_tables(text, chunk[0] if len(chunk) == 1 else None)
        for obj, sections in tables.items():
            for section in suspicious_sections(sections):
                data = dump_has_nonzero_bytes(_run(objdump, "-s", "-j", section, obj))
                if not (data or has_relocations(sections, section)):
                    continue
                symbols = section_symbols(_run(objdump, "-t", "-C", "-j", section, obj), section)
                findings.append(Finding(pathlib.Path(obj).name, section, symbols))
    return findings


def unexpected(findings: list[Finding]) -> list[Finding]:
    return [f for f in findings if not f.symbols or any(s not in ALLOWED_SYMBOLS for s in f.symbols)]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("build_dir", type=pathlib.Path)
    parser.add_argument("--tool-prefix", default="xtensa-esp32s3-elf-")
    args = parser.parse_args(argv)

    readelf = shutil.which(args.tool_prefix + "readelf")
    objdump = shutil.which(args.tool_prefix + "objdump")
    if readelf is None or objdump is None:
        print(f"ERROR: {args.tool_prefix}readelf/objdump not on PATH (export the ESP-IDF environment)",
              file=sys.stderr)
        return 2

    bad = unexpected(scan(args.build_dir, readelf, objdump))
    if bad:
        print("ERROR: initial data placed in PSRAM .bss (EXT_RAM_BSS_ATTR); it is lost at boot:",
              file=sys.stderr)
        for finding in bad:
            print(f"  {finding.obj} {finding.section}: {', '.join(finding.symbols) or '?'}", file=sys.stderr)
        print("Use std::optional<T> + emplace() for these, or keep them in internal RAM.", file=sys.stderr)
        return 1
    print("PSRAM .bss check: no lost initial data")
    return 0


if __name__ == "__main__":
    sys.exit(main())
