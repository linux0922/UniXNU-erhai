#!/usr/bin/env python3
"""Self-contained checks for the two parsers that read binary formats.

Both take a device tree and both have logic that is easy to break without noticing: the reserved
memory walk in tools/verify-build and the splash insertion in scripts/prepare-erhai-dtb.py. Neither
needs an image, a device or a checkout of anything, so CI runs them.

    python3 tests/test_tools.py
"""

import importlib.machinery
import importlib.util
import struct
import sys
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "tools"))


def load(path: Path, name: str):
    """Import a script without a .py suffix (tools/verify-build is one)."""
    loader = importlib.machinery.SourceFileLoader(name, str(path))
    spec = importlib.util.spec_from_loader(name, loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


verify_build = load(REPO / "tools/verify-build", "verify_build")
prepare_dtb = load(REPO / "scripts/prepare-erhai-dtb.py", "prepare_erhai_dtb")
compare_archive = load(REPO / "tools/compare-archive", "compare_archive")


def fdt(structure: bytes, strings: bytes) -> bytes:
    """Wrap a structure block and a strings block in an FDT header."""
    off_rsv = 40
    off_struct = off_rsv + 16
    off_strings = off_struct + len(structure)
    total = off_strings + len(strings)
    header = struct.pack(">10I", 0xD00DFEED, total, off_struct, off_strings, off_rsv,
                         17, 16, 0, len(strings), len(structure))
    return header + b"\0" * 16 + structure + strings


def token(value: int) -> bytes:
    return struct.pack(">I", value)


def begin(name: str) -> bytes:
    raw = name.encode() + b"\0"
    return token(1) + raw + b"\0" * (-len(raw) % 4)


def prop(name_offset: int, value: bytes) -> bytes:
    raw = token(3) + struct.pack(">II", len(value), name_offset) + value
    return raw + b"\0" * (-len(value) % 4)


END = token(2)
END_ALL = token(9)


class ReservedRegions(unittest.TestCase):
    def test_reads_a_child_with_reg(self):
        structure = (begin("") + begin("reserved-memory") + begin("child@1000")
                     + prop(0, struct.pack(">IIII", 0, 0x1000, 0, 0x2000))
                     + END + END + END + END_ALL)
        regions = verify_build.reserved_regions(fdt(structure, b"reg\0"))
        self.assertEqual(regions, {"child@1000": ((0x1000, 0x2000),)})

    def test_keeps_high_addresses(self):
        base, size = 0xFC800000, 0x2B00000
        structure = (begin("") + begin("reserved-memory") + begin("splash_region")
                     + prop(0, struct.pack(">IIII", 0, base, 0, size))
                     + END + END + END + END_ALL)
        regions = verify_build.reserved_regions(fdt(structure, b"reg\0"))
        self.assertEqual(regions, {"splash_region": ((base, size),)})

    def test_rejects_a_non_dtb(self):
        self.assertIsNone(verify_build.reserved_regions(b"not a device tree"))

    def test_describe_formats_addresses(self):
        self.assertEqual(verify_build.describe(((0xFC800000, 0x2B00000),)),
                         "0xfc800000 +0x2b00000")


class SplashInsertion(unittest.TestCase):
    def test_refuses_a_tree_without_the_expected_strings(self):
        # The fragment hardcodes the offsets of "reg" and "label" in the pinned tree's strings block.
        # Handing it any other tree must fail loudly instead of writing properties that point at
        # unrelated bytes.
        structure = (begin("") + begin("reserved-memory") + begin("child")
                     + END + END + END + END_ALL)
        with self.assertRaises(ValueError) as caught:
            prepare_dtb.add_splash(fdt(structure, b"reg\0"))
        self.assertIn("does not carry", str(caught.exception))


class IsolationPrefix(unittest.TestCase):
    def test_prefix_is_stripped_before_comparing(self):
        # The archive build renames duplicate definitions to _ErhaiA830<name minus its underscore>;
        # comparing archives would otherwise read every isolated copy as one symbol gained and lost.
        names = {"_ErhaiA830Sm8750BcmCommand", "_erhai_gpu_present"}
        stripped, count = compare_archive.normalise(names)
        self.assertEqual(stripped, {"_Sm8750BcmCommand", "_erhai_gpu_present"})
        self.assertEqual(count, 1)


if __name__ == "__main__":
    unittest.main(verbosity=2)
