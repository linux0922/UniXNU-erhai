#!/usr/bin/env python3
"""Replace only the compressed kernel inside an Erhai boot image.

The base image must already carry the signed GPU addon and the owner trust
bundle; this tool copies the prelinked kernel.compressed produced by the
build workspace into ::/EFI/UniXNU/Payloads/kernel.macho and verifies that
every other FAT entry, the payload prefix and the DTB are unchanged.
"""
import argparse
import gzip
import hashlib
import struct
import subprocess
import tempfile
import zlib
from pathlib import Path

PAGE = 4096
FAT_SIZE = 140 * 1024 ** 2
KERNEL_ENTRY = "::/EFI/UniXNU/Payloads/kernel.macho"


def unpack(image: bytes):
    magic, size, ramdisk, _, header = struct.unpack_from("<8s4I", image)
    assert (magic, ramdisk, header) == (b"ANDROID!", 0, 1584), "not an Erhai boot image"
    dec = zlib.decompressobj(31)
    arm = dec.decompress(image[PAGE:PAGE + size])
    assert dec.eof and arm[56:60] == b"ARM\x64"
    return arm[:-FAT_SIZE], arm[-FAT_SIZE:], dec.unused_data


def inventory(payload: Path):
    entries = subprocess.check_output(["mdir", "-i", str(payload), "-b", "-s", "::/"], text=True)
    return {name: hashlib.sha256(subprocess.check_output(["mtype", "-i", str(payload), name])).hexdigest()
            for name in entries.splitlines() if name.startswith("::/") and not name.endswith("/")}


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--base", required=True, type=Path)
    ap.add_argument("--kernel", required=True, type=Path, help="candidate kernel.compressed")
    ap.add_argument("--output", required=True, type=Path)
    ap.add_argument("--expect-old", help="sha256 of the base kernel entry")
    args = ap.parse_args()

    raw = args.base.read_bytes()
    kernel = args.kernel.read_bytes()
    assert kernel.startswith(b"ERHLZMA1"), "candidate kernel is not ERHLZMA1"
    prefix, fat, dtb = unpack(raw)
    with tempfile.TemporaryDirectory(prefix="pack-kernel-") as tmp:
        payload = Path(tmp) / "payload.img"
        payload.write_bytes(fat)
        before = inventory(payload)
        if args.expect_old:
            assert before[KERNEL_ENTRY] == args.expect_old, "base kernel differs from the expected one"
        subprocess.run(["mcopy", "-o", "-i", str(payload), str(args.kernel), KERNEL_ENTRY], check=True)
        expected = dict(before)
        expected[KERNEL_ENTRY] = hashlib.sha256(kernel).hexdigest()
        assert inventory(payload) == expected, "FAT readback differs"
        fat = payload.read_bytes()
    new_kernel = gzip.compress(prefix + fat, compresslevel=6, mtime=0) + dtb
    header = bytearray(raw[:PAGE])
    struct.pack_into("<I", header, 8, len(new_kernel))
    image = header + new_kernel + bytes((-len(new_kernel) % PAGE) + PAGE)
    assert unpack(image) == (prefix, fat, dtb)
    with args.output.open("xb") as stream:
        stream.write(image)
    assert args.output.read_bytes() == image
    print(f"Replaced {KERNEL_ENTRY} ({len(before)} FAT entries kept)")
    print(f"{args.output} SHA-256 {hashlib.sha256(image).hexdigest()}")


if __name__ == "__main__":
    main()
