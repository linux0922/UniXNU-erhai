#!/usr/bin/env python3
"""Extract the GPU addon from an Erhai boot image and report its Turnip/plugin markers."""
import argparse
import hashlib
import struct
import subprocess
import tempfile
import zlib
from pathlib import Path

PAGE = 4096
FAT_SIZE = 140 * 1024 ** 2


def unpack(image: bytes):
    magic, size, ramdisk, _, header = struct.unpack_from("<8s4I", image)
    assert (magic, ramdisk, header) == (b"ANDROID!", 0, 1584)
    dec = zlib.decompressobj(31)
    arm = dec.decompress(image[PAGE:PAGE + size])
    assert dec.eof
    return arm[:-FAT_SIZE], arm[-FAT_SIZE:]


def addon_entries(addon: bytes):
    magic, count, reserved, length = struct.unpack_from("<8sIIQ", addon)
    assert magic == b"NGPUADD2" and length == len(addon)
    offset = 24
    out = []
    for _ in range(count):
        name_size, mode, size, packed = struct.unpack_from("<IIQQ", addon, offset)
        offset += 24
        name = addon[offset:offset + name_size]
        offset += (name_size + 7) & ~7
        content = zlib.decompress(addon[offset:offset + packed])
        offset += (packed + 7) & ~7
        out.append((name[:-1].decode(), mode, content))
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("images", nargs="+", type=Path)
    ap.add_argument("--out", type=Path, default=Path("/tmp/erhai-gpu-addons"))
    args = ap.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    markers = [b"iokit_open_not_permitted", b"iokit_open_not_privileged", b"iokit_open_unsupported",
               b"TU_DARWIN_OPEN_TYPE", b"TU_DARWIN_SERVICE", b"IOAcceleratorES",
               b"_erhai_turnip_take_open_report", b"BB open D=%s T=%s rc=%08x",
               b"BB r=%08x D=%s T=%s", b"BB create %.43s", b"iokit_device_info"]
    for path in args.images:
        data = path.read_bytes()
        prefix, fat = unpack(data)
        with tempfile.TemporaryDirectory() as tmp:
            payload = Path(tmp) / "payload.img"
            payload.write_bytes(fat)
            raw = Path(tmp) / "addon"
            subprocess.run(["mcopy", "-i", str(payload), "::/EFI/UniXNU/Payloads/kernel.macho.gpuaddon",
                            str(raw)], check=True)
            addon = raw.read_bytes()
        print(f"== {path.name}")
        print(f"   image sha256 {hashlib.sha256(data).hexdigest()}  addon {len(addon)} bytes")
        for name, mode, content in addon_entries(addon):
            print(f"   {mode:04o} {len(content):>9} {hashlib.sha256(content).hexdigest()[:16]} {name}")
            if name.endswith(("NativeAdrenoMetal", "libvulkan_freedreno.dylib")):
                hit = [m.decode() for m in markers if m in content]
                print(f"        markers: {hit}")
        (args.out / (path.stem + ".gpuaddon")).write_bytes(addon)


if __name__ == "__main__":
    main()
