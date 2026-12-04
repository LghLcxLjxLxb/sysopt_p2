import struct
import unittest

from scripts.workloads.bolt_eh_skip import (
    parse_bolted_map,
    parse_nm_symbols,
    parse_unwind_fdes,
    render_skip_file,
    select_exception_symbols,
    select_fde_symbols,
)


class BoltEhSkipTest(unittest.TestCase):
    def test_selects_only_bolted_functions_with_personality_cies(self):
        unwind = """
  [0x10] CIE length=20
    augmentation: zR
  [0x20] FDE length=20 cie=[0x10]
    initial_location: 0x1000
    address_range: 0x40
  [0x30] CIE length=20
    augmentation: zPLR
  [0x40] FDE length=20 cie=[0x30]
    initial_location: 0x2000
    address_range: 0x60
  [0x50] CIE length=20
    augmentation: zPR
  [0x60] FDE length=20 cie=[0x50]
    initial_location: 0x3000
    address_range: 0x20
"""
        nm = """
0000000000001000 0000000000000040 T _Z4safev
0000000000002000 0000000000000060 T _Z8with_tryv
0000000000003000 0000000000000020 t _Z10personalityv
"""
        map_bytes = struct.pack(
            "<Q" + "QQ" * 3,
            3,
            0x1000, 0xA000,
            0x2000, 0xB000,
            0x3000, 0xC000,
        )

        selected = select_exception_symbols(
            parse_unwind_fdes(unwind.splitlines()),
            parse_nm_symbols(nm.splitlines()),
            parse_bolted_map(map_bytes),
        )

        self.assertEqual(selected, ["_Z10personalityv", "_Z8with_tryv"])

    def test_rejects_truncated_bolted_map(self):
        with self.assertRaisesRegex(ValueError, "truncated"):
            parse_bolted_map(struct.pack("<Q", 1))

    def test_can_select_all_bolted_functions_with_unwind_fdes(self):
        fdes = [
            # This FDE has no personality, but still carries unwind state.
            type("Fde", (), {"start": 0x1000, "size": 0x40, "augmentation": "zR"})(),
            type("Fde", (), {"start": 0x2000, "size": 0x40, "augmentation": "zPLR"})(),
        ]
        symbols = parse_nm_symbols("""
0000000000001000 0000000000000040 T no_personality
0000000000002000 0000000000000040 T with_personality
0000000000003000 0000000000000040 T no_fde
""".splitlines())
        self.assertEqual(
            select_fde_symbols(fdes, symbols, [0x1000, 0x2000, 0x3000]),
            ["no_personality", "with_personality"],
        )

    def test_render_preserves_base_rules_and_escapes_exact_symbols(self):
        rendered = render_skip_file(
            ".*WiredTiger.*\n",
            ["foo.bar()", "_Z8with_tryv"],
            source_binary="/tmp/mongod",
            map_entries=4618,
        )

        self.assertTrue(rendered.startswith(".*WiredTiger.*\n"))
        self.assertIn("# Automatically generated BOLT EH-risk exclusions", rendered)
        self.assertIn("# source_binary=/tmp/mongod map_entries=4618 selected=2", rendered)
        self.assertIn(r"^foo\.bar\(\)$", rendered)
        self.assertIn(r"^_Z8with_tryv$", rendered)


if __name__ == "__main__":
    unittest.main()
