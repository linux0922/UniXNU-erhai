#!/usr/bin/env python3
"""Set a value in the boot configuration inside an Erhai image."""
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
CONFIG = "::/EFI/UniXNU/unixnu.toml"


def unpack(image: bytes):
    magic, size, ramdisk, _, header = struct.unpack_from("<8s4I", image)
    assert (magic, ramdisk, header) == (b"ANDROID!", 0, 1584)
    dec = zlib.decompressobj(31)
    arm = dec.decompress(image[PAGE:PAGE + size])
    assert dec.eof
    return arm[:-FAT_SIZE], arm[-FAT_SIZE:], dec.unused_data


def inventory(payload: Path):
    entries = subprocess.check_output(["mdir", "-i", str(payload), "-b", "-s", "::/"], text=True)
    return {name: hashlib.sha256(subprocess.check_output(["mtype", "-i", str(payload), name])).hexdigest()
            for name in entries.splitlines() if name.startswith("::/") and not name.endswith("/")}


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--base", required=True, type=Path)
    ap.add_argument("--output", required=True, type=Path)
    ap.add_argument("--set", action="append", default=[], metavar="KEY=VALUE")
    ap.add_argument("--add-arg", action="append", default=[], metavar="KEY=VALUE",
                    help="append a boot argument to the entry's args string")
    args = ap.parse_args()
    raw = args.base.read_bytes()
    prefix, fat, dtb = unpack(raw)
    with tempfile.TemporaryDirectory(prefix="bootarg-") as tmp:
        payload = Path(tmp) / "payload.img"
        payload.write_bytes(fat)
        before = inventory(payload)
        cfg = Path(tmp) / "unixnu.toml"
        subprocess.run(["mcopy", "-i", str(payload), CONFIG, str(cfg)], check=True)
        text = cfg.read_text()
        for pair in args.set:
            key, value = pair.split("=", 1)
            old = f" {key}=1 "
            new = f" {key}={value} "
            if old not in text:
                raise SystemExit(f"{key}=1 not found in the boot args")
            text = text.replace(old, new)
        for pair in args.add_arg:
            anchor = 'args = "'
            start = text.index(anchor) + len(anchor)
            end = text.index('"', start)
            text = text[:end] + " " + pair + text[end:]
        cfg.write_text(text)
        subprocess.run(["mcopy", "-o", "-i", str(payload), str(cfg), CONFIG], check=True)
        expected = dict(before)
        expected[CONFIG] = hashlib.sha256(cfg.read_bytes()).hexdigest()
        assert inventory(payload) == expected, "FAT readback differs"
        fat = payload.read_bytes()
    kernel = gzip.compress(prefix + fat, compresslevel=6, mtime=0) + dtb
    header = bytearray(raw[:PAGE])
    struct.pack_into("<I", header, 8, len(kernel))
    image = header + kernel + bytes((-len(kernel) % PAGE) + PAGE)
    assert unpack(image) == (prefix, fat, dtb)
    with args.output.open("xb") as stream:
        stream.write(image)
    print(f"{args.output} SHA-256 {hashlib.sha256(image).hexdigest()}")


if __name__ == "__main__":
    main()
