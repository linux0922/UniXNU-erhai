#!/usr/bin/env python3
"""Read-only inspection of an Erhai Android boot image: dump the FAT kernel and
report whether the GPU accelerator's sandbox-grant strings are present.

Does not modify the image or anything under the source checkout.
"""
import argparse
import hashlib
import lzma
import struct
import subprocess
import tempfile
import zlib
from pathlib import Path

PAGE = 4096
FAT_SIZE = 140 * 1024 ** 2


def unpack(image: bytes):
    magic, size, ramdisk, _, header = struct.unpack_from("<8s4I", image)
    assert (magic, ramdisk, header) == (b"ANDROID!", 0, 1584), "not an Erhai boot image"
    assert struct.unpack_from("<I", image, 40) == (4,)
    dec = zlib.decompressobj(31)
    arm = dec.decompress(image[PAGE:PAGE + size])
    assert dec.eof and arm[56:60] == b"ARM\x64"
    return arm[:-FAT_SIZE], arm[-FAT_SIZE:], dec.unused_data


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("images", nargs="+", type=Path)
    ap.add_argument("--out", type=Path, default=Path("/tmp/erhai-gpu-kernels"))
    args = ap.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    for image_path in args.images:
        data = image_path.read_bytes()
        prefix, fat, dtb = unpack(data)
        with tempfile.TemporaryDirectory() as tmp:
            payload = Path(tmp) / "payload.img"
            payload.write_bytes(fat)
            kernel = Path(tmp) / "kernel.macho"
            subprocess.run(["mcopy", "-i", str(payload), "::/EFI/UniXNU/Payloads/kernel.macho", str(kernel)],
                           check=True)
            kb = kernel.read_bytes()
            if kb.startswith(b"ERHLZMA1"):
                kb = lzma.decompress(kb[8:], format=lzma.FORMAT_ALONE)
            out = args.out / (image_path.stem + ".kernel")
            out.write_bytes(kb)
        print(f"== {image_path.name}")
        print(f"   image sha256  {hashlib.sha256(data).hexdigest()}")
        print(f"   kernel sha256 {hashlib.sha256(kb).hexdigest()} bytes={len(kb)}")
        for marker in (b"NativeSandboxGrantProcess", b"NativeSandboxGrantAll",
                       b"NativeSandboxGrant", b"backboardd,iconservicesagent",
                       b"GPU BB open type=%x attach=%u mac=%08x filter=%08x",
                       b"BB r=%08x D=%s T=%s", b"starting read-only local iPadOS volumes"):
            print(f"   {marker.decode(errors='replace')!r:65} {marker in kb}")


if __name__ == "__main__":
    main()
