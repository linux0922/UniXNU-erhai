#!/usr/bin/env python3
"""Verify a repacked Erhai image against its base: exactly one FAT entry may
differ, and (for the overlay8 build) only the three patched words of the kernel."""
import hashlib
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from fatimg import unpack, Fat, image_kernel

base, out = Path(sys.argv[1]), Path(sys.argv[2])


def inventory(path):
    prefix, fat, dtb = unpack(path.read_bytes())
    vol = Fat(fat)
    found = {}

    def walk(directory):
        for entry in vol.listdir(directory):
            if entry["name"] in (".", ".."):
                continue
            child = directory.rstrip("/") + "/" + entry["name"]
            if entry["attr"] & 0x10:
                walk(child)
            else:
                found[child] = hashlib.sha256(vol.read(child)).hexdigest()

    walk("/")
    return prefix, fat, dtb, found, vol


prefix_a, fat_a, dtb_a, files_a, vol_a = inventory(base)
prefix_b, fat_b, dtb_b, files_b, vol_b = inventory(out)
print(f"prefix equal {prefix_a == prefix_b}  dtb equal {dtb_a == dtb_b}  "
      f"files {sorted(files_a) == sorted(files_b)}")
for name in sorted(files_a):
    if files_a[name] != files_b.get(name):
        print(f"changed: {name} {files_a[name][:12]} -> {files_b.get(name, '-')[:12]}")

blob = vol_b.read("/EFI/UniXNU/Payloads/kernel.macho")
print(f"container {len(blob)} props {blob[8]:#x} dict {struct.unpack_from('<I', blob, 9)[0]:#x} "
      f"usize {struct.unpack_from('<Q', blob, 13)[0]}")
kernel_a = image_kernel(base.read_bytes())
kernel_b = image_kernel(out.read_bytes())
print(f"kernel sizes {len(kernel_a)} / {len(kernel_b)}")
diff = [i for i in range(0, min(len(kernel_a), len(kernel_b)), 4)
        if kernel_a[i:i + 4] != kernel_b[i:i + 4]]
print(f"differing words: {len(diff)} at {[hex(i) for i in diff]}")
for at in diff:
    print(f"   {at:#x}: {kernel_a[at:at + 4].hex()} -> {kernel_b[at:at + 4].hex()}")
print(vol_b.read("/EFI/UniXNU/unixnu.toml").decode().split("args = ")[1].split('"')[0][-120:])
