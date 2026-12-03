#!/usr/bin/env python3
"""Turn a boot image's FAT volume into an empty skeleton that carries the structure only.

The container's FAT16 volume is fixed at 140 MiB and holds seven files. Rebuilding that
volume from nothing means re-deriving the BPB, the FAT, the root directory and every long
filename entry; keeping a donor image means the build cannot start without an image that
already boots, which is the one thing a first-time builder does not have.

This takes the middle road: it keeps the volume's own directory entries - names, attributes,
long-filename records, timestamps - and discards the file contents and their cluster chains.
The result is a valid, mountable, empty volume the size of the real one. `assemble-container.py
--skeleton` then writes payloads into it exactly as it writes into a donor.

    scripts/dev/make-container-skeleton.py --donor base.img --out baseline/container/fat16-140m.bin.gz

The skeleton contains no Apple code, no kernel, no addon and no trust cache: only the directory
names and the geometry of a volume this project defines itself, so it can live in the repository.
"""
import argparse
import gzip
import hashlib
import struct
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "tools"))
from fatimg import Fat, unpack  # noqa: E402


def directories(volume, path="/"):
    """Every directory path in the volume, root first."""
    out = [path]
    for name, _, attr in volume.tree(path):
        if attr & 0x10:
            out.append(name)
            out.extend(directories(volume, name)[1:])
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--donor", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    args = ap.parse_args()

    _, fat, _ = unpack(args.donor.read_bytes())
    volume = Fat(fat)
    if volume.fat32:
        raise SystemExit("this skeleton script expects the FAT16 volume Erhai images use")

    # Directory clusters stay; file clusters go. Clearing the data area first and then writing
    # the directories back is what keeps the long-filename records intact, because those live in
    # the parent directory, not next to the file.
    kept = {}
    for path in directories(volume):
        node = volume.lookup(path)
        for cluster in volume.chain(node["cluster"]):
            off = volume.cluster_offset(cluster)
            kept[cluster] = fat[off:off + volume.cluster_bytes]

    view = bytearray(fat)
    view[volume.data_offset:] = bytes(len(fat) - volume.data_offset)

    # FAT: two copies, entry 0/1 reserved, then a chain per directory cluster.
    end = 0xFFFF
    for copy in range(volume.nfats):
        base = volume.fat_offset + copy * volume.fatsz * volume.bps
        view[base:base + volume.fatsz * volume.bps] = bytes(volume.fatsz * volume.bps)
        struct.pack_into("<HH", view, base, 0xFFF8, 0xFFFF)
    for path in directories(volume):
        chain = volume.chain(volume.lookup(path)["cluster"])
        for index, cluster in enumerate(chain):
            off = volume.cluster_offset(cluster)
            view[off:off + volume.cluster_bytes] = kept[cluster]
            value = chain[index + 1] if index + 1 < len(chain) else end
            for copy in range(volume.nfats):
                base = volume.fat_offset + copy * volume.fatsz * volume.bps
                struct.pack_into("<H", view, base + cluster * 2, value)

    # Every file entry becomes 0 bytes with no cluster; the name and its long-filename record stay.
    files = 0
    for path in directories(volume):
        for name, _, attr in volume.tree(path):
            if attr & 0x10:
                continue
            entry = volume._find_entry_offset(name)
            struct.pack_into("<H", view, entry + 26, 0)
            struct.pack_into("<I", view, entry + 28, 0)
            files += 1

    skeleton = bytes(view)
    check = Fat(skeleton)
    for path in directories(check):
        for name, size, attr in check.tree(path):
            if attr & 0x10:
                continue
            if size or check.lookup(name)["cluster"]:
                raise SystemExit(f"{name} is not empty after the rewrite")

    blob = gzip.compress(skeleton, 9, mtime=0)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(blob)
    print(f"files {files}  directories {len(directories(volume))}")
    print(f"volume {len(skeleton)} bytes -> {args.out} {len(blob)} bytes "
          f"sha256 {hashlib.sha256(blob).hexdigest()}")
    print(f"volume sha256 {hashlib.sha256(skeleton).hexdigest()}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
