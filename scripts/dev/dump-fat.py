#!/usr/bin/env python3
"""Extract every FAT file of an Erhai image to a directory and print sizes/hashes."""
import hashlib
import struct
import subprocess
import sys
import zlib
from pathlib import Path

FAT_SIZE = 140 * 1024 ** 2


def main():
    image = Path(sys.argv[1])
    out = Path(sys.argv[2])
    out.mkdir(parents=True, exist_ok=True)
    data = image.read_bytes()
    magic, size, ramdisk, _, header = struct.unpack_from("<8s4I", data)
    dec = zlib.decompressobj(31)
    arm = dec.decompress(data[4096:4096 + size])
    payload = out / "payload.img"
    payload.write_bytes(arm[-FAT_SIZE:])
    listing = subprocess.check_output(["mdir", "-i", str(payload), "-b", "-s", "::/"], text=True)
    for name in listing.splitlines():
        if not name.startswith("::/") or name.endswith("/"):
            continue
        target = out / name.strip("/").replace("/", "_")
        subprocess.run(["mcopy", "-i", str(payload), name, str(target)], check=True)
        blob = target.read_bytes()
        print(f"{len(blob):>10} {hashlib.sha256(blob).hexdigest()[:16]} {name}")


if __name__ == "__main__":
    main()
