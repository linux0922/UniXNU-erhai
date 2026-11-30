#!/usr/bin/env python3
"""Unpack the GPU addon (NGPUADD2) from an image and report the boot args its
driver consults plus the plugin identity, so two builds can be compared."""
import hashlib
import struct
import sys
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from fatimg import unpack, Fat

ARGS = [b"sheng-gpu-handoff", b"sheng-gpu-desktop-metal", b"sheng-fb-gpu",
        b"handoff", b"NGP", b"0x4148"]

for arg in sys.argv[1:]:
    raw = Path(arg).read_bytes()
    prefix, fat, _ = unpack(raw)
    vol = Fat(fat)
    addon = vol.read("/EFI/UniXNU/Payloads/kernel.macho.gpuaddon")
    trust = vol.read("/EFI/UniXNU/Payloads/kernel.macho.trustcache")
    magic, count, _, length = struct.unpack_from("<8sIIQ", addon)
    print(f"== {Path(arg).name} addon={len(addon)} magic={magic} entries={count} "
          f"sha={hashlib.sha256(addon).hexdigest()[:16]} trust={len(trust)}")
    offset = 24
    for _ in range(count):
        name_size, mode, size, packed = struct.unpack_from("<IIQQ", addon, offset)
        offset += 24
        name = addon[offset:offset + name_size].rstrip(b"\0").decode()
        offset += (name_size + 7) & ~7
        content = zlib.decompress(addon[offset:offset + packed])
        offset += (packed + 7) & ~7
        print(f"   {name:52} {size:>9} mode={mode:o} sha={hashlib.sha256(content).hexdigest()[:12]}")
        if name.endswith(("NativeAdrenoMetal", ".dylib")):
            present = [m.decode() for m in ARGS if m in content]
            print(f"      markers: {present}")
    modules, = struct.unpack_from("<I", trust)
    print(f"   trust modules={modules}")
