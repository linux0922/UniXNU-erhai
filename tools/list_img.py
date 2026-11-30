#!/usr/bin/env python3
"""Recursive listing of Erhai image FAT volumes with per-file SHA-256 (first 16 hex)."""
import hashlib
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from fatimg import unpack, Fat

OUT = Path("F:/erhai-gpu/out")


def walk(vol, path):
    for e in vol.listdir(path):
        if e["name"] in (".", ".."):
            continue
        sub = path.rstrip("/") + "/" + e["name"]
        if e["attr"] & 0x10:
            print("   d", sub)
            walk(vol, sub)
        else:
            print("   f", sub, e["size"], hashlib.sha256(vol.read(sub)).hexdigest()[:16])


for name in sys.argv[1:]:
    p = OUT / name
    prefix, fat, dtb = unpack(p.read_bytes())
    vol = Fat(fat)
    print("==", name)
    walk(vol, "/")
