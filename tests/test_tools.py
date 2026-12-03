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
from fatimg import Fat  # noqa: E402  (sys.path is set above)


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


class ContainerAssembly(unittest.TestCase):
    """The skeleton path end to end, with no image as an input.

    This is the property a first-time builder depends on: given a firmware volume, a device tree and
    the payloads, an image comes out. The firmware here is synthetic - 0x2a8000 zero bytes with the
    volume signature at offset 40 - because the assembler only checks the size and the signature the
    boot stub was linked for, not the contents.
    """

    def test_assembles_from_the_skeleton_without_a_donor(self):
        import subprocess
        import tempfile
        names = {"--kernel": "kernel.macho", "--adt": "kernel.macho.adt",
                 "--trust": "kernel.macho.trustcache", "--data": "data.dbrdisk",
                 "--addon": "kernel.macho.gpuaddon", "--toml": "unixnu.toml"}
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            volume = bytearray(0x2A8000)
            volume[40:44] = b"_FVH"
            (tmp / "fv.fd").write_bytes(volume)
            (tmp / "dtb").write_bytes(b"\xd0\x0d\xfe\xed" + bytes(60))
            expected = {}
            command = [sys.executable, "scripts/dev/assemble-container.py",
                       "--skeleton", str(REPO / "baseline/container/fat16-140m.bin.gz"),
                       "--fd", str(tmp / "fv.fd"), "--dtb", str(tmp / "dtb"),
                       "--out", str(tmp / "out.img")]
            for flag, name in names.items():
                body = (name.encode() * 700)[:4000]
                (tmp / name).write_bytes(body)
                expected[name] = body
                command += [flag, str(tmp / name)]
            result = subprocess.run(command, cwd=REPO, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

            from fatimg import unpack
            prefix, fat, dtb = unpack((tmp / "out.img").read_bytes())
            self.assertEqual(len(prefix), 0x2A8000 + 480)
            self.assertEqual(dtb, (tmp / "dtb").read_bytes())
            volume = Fat(fat)
            for name in ("kernel.macho", "kernel.macho.adt", "kernel.macho.trustcache",
                         "data.dbrdisk", "kernel.macho.gpuaddon"):
                self.assertEqual(volume.read(f"/EFI/UniXNU/Payloads/{name}"), expected[name], name)
            self.assertEqual(volume.read("/EFI/UniXNU/unixnu.toml"), expected["unixnu.toml"])


class ContainerSkeleton(unittest.TestCase):
    """The skeleton is what lets a build start without an image that already boots.

    It is also the one binary in the repository whose *emptiness* is the point: if a file kept a
    size or a cluster, `assemble-container.py` would hand the loader stale bytes in place of a
    payload nobody supplied, and the image would still pass every structural check.
    """

    def test_lists_every_payload_name_with_nothing_in_them(self):
        import gzip
        fat = gzip.decompress((REPO / "baseline/container/fat16-140m.bin.gz").read_bytes())
        self.assertEqual(len(fat), 140 * 1024 ** 2)
        volume = Fat(fat)
        for path in ("/EFI/UniXNU/unixnu.toml",
                     "/EFI/UniXNU/Payloads/kernel.macho",
                     "/EFI/UniXNU/Payloads/kernel.macho.adt",
                     "/EFI/UniXNU/Payloads/kernel.macho.trustcache",
                     "/EFI/UniXNU/Payloads/data.dbrdisk",
                     "/EFI/UniXNU/Payloads/kernel.macho.gpuaddon"):
            node = volume.lookup(path)
            self.assertIsNotNone(node, path)
            self.assertEqual(node["size"], 0, path)
            self.assertEqual(node["cluster"], 0, path)

    def test_boot_stub_records_the_volume_size_it_was_linked_for(self):
        # A stub built for another volume loads, then reads past the firmware: a black screen with
        # nothing on it to explain why. The assembler compares this field with its --fd.
        shim = (REPO / "baseline/container/bootshim-480.bin").read_bytes()
        self.assertEqual(len(shim), 480)
        self.assertEqual(shim[56:60], b"ARMd")
        self.assertEqual(struct.unpack_from("<I", shim, 0x1C0)[0], 0x2A8000)


class GuestADT(unittest.TestCase):
    """The ADT a builder generates cannot be byte-identical to the reference image.

    Its chip serial is per unit and its seed is random, so a hash comparison would fail every
    honest build. verify-build compares the structure instead, and these are the two rules behind
    that: a real difference is reported, the two per-unit fields are not.
    """

    def setUp(self):
        self.adt = load(REPO / "scripts/make-erhai-adt.py", "make_adt")

    def tree(self, cpu_regs, seed=b"\0" * 64):
        return self.adt.make_tree(0x10000000, seed, cpu_regs=cpu_regs, ipad_identity=True,
                                  packed_data_ramdisk=True, trust_cache=True)

    def test_eight_cores_differ_from_one(self):
        one = verify_build.adt_entries(self.tree([0]))
        eight = verify_build.adt_entries(self.tree([0, 0x100, 0x200, 0x300, 0x400, 0x500,
                                                    0x10000, 0x10100]))
        lines = verify_build.adt_difference(eight, one)
        self.assertTrue(any("/cpus/" in line for line in lines), lines)

    def test_a_different_seed_and_chip_id_are_not_a_difference(self):
        first = verify_build.adt_entries(
            self.adt.make_tree(0x10000000, b"\1" * 64, cpu_regs=[0], unique_chip_id=0x11, chip_id=0x207))
        second = verify_build.adt_entries(
            self.adt.make_tree(0x10000000, b"\2" * 64, cpu_regs=[0], unique_chip_id=0x22, chip_id=0x207))
        self.assertEqual(verify_build.adt_difference(first, second), [])

    def test_a_changed_memory_window_is_a_difference(self):
        small = verify_build.adt_entries(self.adt.make_tree(0x10000000, b"\0" * 64, cpu_regs=[0]))
        large = verify_build.adt_entries(self.adt.make_tree(0xC0000000, b"\0" * 64, cpu_regs=[0]))
        lines = verify_build.adt_difference(large, small)
        self.assertTrue(any("darwinboot-memory-size" in line for line in lines), lines)


if __name__ == "__main__":
    unittest.main(verbosity=2)
