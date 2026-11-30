#!/usr/bin/env python3
"""Dump the FAT directory of an Erhai image and fsck it."""
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

FAT_SIZE = 140 * 1024 ** 2


def main():
    image = Path(sys.argv[1])
    data = image.read_bytes()
    magic, size, ramdisk, _, header = struct.unpack_from("<8s4I", data)
    dec = zlib.decompressobj(31)
    arm = dec.decompress(data[4096:4096 + size])
    fat = arm[-FAT_SIZE:]
    with tempfile.TemporaryDirectory() as tmp:
        payload = Path(tmp) / "payload.img"
        payload.write_bytes(fat)
        print(subprocess.run(["mdir", "-i", str(payload), "-b", "-s", "::/"], text=True,
                             capture_output=True).stdout)
        for tool in (["fsck.fat", "-n", "-v"], ["dosfsck", "-n", "-v"]):
            try:
                out = subprocess.run(tool + [str(payload)], text=True, capture_output=True)
            except FileNotFoundError:
                continue
            print(tool[0], "rc=", out.returncode)
            print(out.stdout[-1500:])
            print(out.stderr[-500:])
            break


if __name__ == "__main__":
    main()
