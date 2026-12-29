#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Tests for tools/check_ext_ram_bss.py (initial data lost in PSRAM .bss)."""

import importlib.util
import pathlib
import sys
import unittest


ROOT_DIR = pathlib.Path(__file__).resolve().parents[1]
TOOL = ROOT_DIR / "tools" / "check_ext_ram_bss.py"
_spec = importlib.util.spec_from_file_location("check_ext_ram_bss", TOOL)
check = importlib.util.module_from_spec(_spec)
sys.modules["check_ext_ram_bss"] = check  # dataclasses resolve annotations through it
_spec.loader.exec_module(check)

# readelf -S -W over two objects: a polymorphic object (PROGBITS + relocations), a plain zeroed one
# (NOBITS) and one with a non-zero default.
READELF_TWO_FILES = """
File: build/esp-idf/main/CMakeFiles/__idf_main.dir/system_init.cpp.obj
Section Headers:
  [Nr] Name              Type            Address  Off    Size   ES Flg Lk Inf Al
  [ 0]                   NULL            00000000 000000 000000 00      0   0  0
  [ 1] .text             PROGBITS        00000000 000034 000000 00  AX  0   0  4
  [438] .ext_ram.bss.2   NOBITS          00000000 014fbc 000004 00  WA  0   0  4
  [440] .ext_ram.bss.1   PROGBITS        00000000 014fc0 000008 00  WA  0   0  4
  [441] .rela.ext_ram.bss.1 RELA         00000000 0a0530 00000c 0c   I 648 440  4
  [442] .ext_ram.bss.11  PROGBITS        00000000 013018 000164 00  WA  0   0  4

File: build/esp-idf/foo/CMakeFiles/__idf_foo.dir/foo.cpp.obj
Section Headers:
  [ 5] .ext_ram.bss.0    NOBITS          00000000 000100 000040 00  WA  0   0  4
"""

OBJDUMP_ZERO = """
Contents of section .ext_ram.bss.1:
 0000 00000000 00000000                    ........
"""

OBJDUMP_NONZERO = """
Contents of section .ext_ram.bss.11:
 0000 00000000 01000000 00000000 00000000  ................
 0010 00000000                             ....
"""

OBJDUMP_SYMBOLS = (
    "00000000 l     O .ext_ram.bss.1\t00000008 s_input_sink\n"
    "00000000 l     O .ext_ram.bss.0\t00000928 (anonymous namespace)::s_display_status\n"
    "00000000 l    d  .ext_ram.bss.1\t00000000 .ext_ram.bss.1\n"
)


class CheckExtRamBssTests(unittest.TestCase):
    def test_multi_file_readelf_output_maps_sections_to_each_object(self):
        tables = check.parse_section_tables(READELF_TWO_FILES)
        self.assertEqual(len(tables), 2)
        sinit = next(v for k, v in tables.items() if k.endswith("system_init.cpp.obj"))
        self.assertEqual(sinit[".ext_ram.bss.1"], "PROGBITS")
        self.assertEqual(sinit[".ext_ram.bss.2"], "NOBITS")

    def test_only_progbits_psram_bss_sections_are_suspicious(self):
        tables = check.parse_section_tables(READELF_TWO_FILES)
        sinit = next(v for k, v in tables.items() if k.endswith("system_init.cpp.obj"))
        foo = next(v for k, v in tables.items() if k.endswith("foo.cpp.obj"))
        self.assertEqual(check.suspicious_sections(sinit), [".ext_ram.bss.1", ".ext_ram.bss.11"])
        self.assertEqual(check.suspicious_sections(foo), [])

    def test_a_vtable_pointer_shows_as_relocations_not_bytes(self):
        tables = check.parse_section_tables(READELF_TWO_FILES)
        sinit = next(v for k, v in tables.items() if k.endswith("system_init.cpp.obj"))
        self.assertFalse(check.dump_has_nonzero_bytes(OBJDUMP_ZERO))
        self.assertTrue(check.has_relocations(sinit, ".ext_ram.bss.1"))
        self.assertFalse(check.has_relocations(sinit, ".ext_ram.bss.11"))

    def test_a_non_zero_member_default_shows_as_bytes(self):
        self.assertTrue(check.dump_has_nonzero_bytes(OBJDUMP_NONZERO))

    def test_symbols_are_demangled_names_in_that_section_only(self):
        self.assertEqual(check.section_symbols(OBJDUMP_SYMBOLS, ".ext_ram.bss.1"), ("s_input_sink",))
        self.assertEqual(check.section_symbols(OBJDUMP_SYMBOLS, ".ext_ram.bss.0"),
                         ("(anonymous namespace)::s_display_status",))

    def test_allowed_symbols_pass_and_anything_else_fails(self):
        allowed = check.Finding("physical_ui_controller.cpp.obj", ".ext_ram.bss.1",
                                ("(anonymous namespace)::s_display_status",))
        sink = check.Finding("system_init.cpp.obj", ".ext_ram.bss.1", ("s_input_sink",))
        unnamed = check.Finding("x.obj", ".ext_ram.bss.3", ())
        self.assertEqual(check.unexpected([allowed, sink, unnamed]), [sink, unnamed])

    def test_every_allowed_symbol_states_a_reason(self):
        for name, reason in check.ALLOWED_SYMBOLS.items():
            self.assertTrue(reason.strip(), name)
        self.assertNotIn("s_ota_manager", check.ALLOWED_SYMBOLS)

    def test_ota_manager_keeps_its_initial_data(self):
        system_init = (ROOT_DIR / "main" / "system_init.cpp").read_text(encoding="utf-8")
        self.assertIn("EXT_RAM_BSS_ATTR static std::optional<PMOta::OtaManager> s_ota_manager;",
                      system_init)
        self.assertNotIn("&s_ota_manager", system_init)
        self.assertNotIn("s_ota_manager.", system_init.replace("s_ota_manager.has_value()", "")
                         .replace("s_ota_manager.emplace()", "").replace("s_ota_manager.value()", ""))

    def test_button_pool_keeps_its_vtables_in_internal_ram(self):
        # The GpioButtonInputDevice pool sits in the shared driver bring-up with its rule.
        bringup = (ROOT_DIR / "components" / "boot" / "driver_bringup.cpp").read_text(encoding="utf-8")
        self.assertIn("\nstatic PMDisplayUI::GpioButtonInputDevice s_button_inputs[", bringup)
        self.assertNotIn("EXT_RAM_BSS_ATTR static PMDisplayUI::GpioButtonInputDevice", bringup)
        # The driver lists are pointers and counts only, so PSRAM .bss may hold them.
        system_init = (ROOT_DIR / "main" / "system_init.cpp").read_text(encoding="utf-8")
        self.assertIn("EXT_RAM_BSS_ATTR static PMMain::DriverBringup::Lists s_drivers;", system_init)

    def test_build_runs_the_check_right_after_the_idf_build(self):
        source = (ROOT_DIR / "tools" / "build_pipeline.py").read_text(encoding="utf-8")
        start = source.index("def cmd_build(args):")
        body = source[start:source.index("\ndef ", start + 1)]
        idf = body.index("run_idf_build(board_name, build_path, board_config, debug_inject=debug_inject,")
        checked = body.index("check_ext_ram_bss(build_path, build_config['target'])")
        self.assertLess(idf, checked)
        self.assertLess(checked, body.index("merge_bin("))


if __name__ == "__main__":
    unittest.main()
