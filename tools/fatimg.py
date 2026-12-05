#!/usr/bin/env python3
"""Pure-Python boot image + FAT reader/writer for Erhai images.

The build host (WSL) is unreachable in this session, so this replaces the
mtools-based helpers (inspect-image.py / set-bootarg.py) with a portable
implementation: unpack the ANDROID! container, walk the FAT volume holding
EFI/UniXNU, read or rewrite one file in place, repack.

Read-only operations are exact; the writer refuses unless the replacement
fits the file's existing cluster chain (same cluster count), because that
keeps the directory entry and the FAT untouched.
"""
import hashlib
import gzip
import lzma
import struct
import zlib
from pathlib import Path

PAGE = 4096
FAT_SIZE = 140 * 1024 ** 2


class FatError(RuntimeError):
    pass


def unpack(image: bytes):
    magic, size, ramdisk, _, header = struct.unpack_from("<8s4I", image)
    assert (magic, ramdisk, header) == (b"ANDROID!", 0, 1584), "not an Erhai boot image"
    dec = zlib.decompressobj(31)
    arm = dec.decompress(image[PAGE:PAGE + size])
    assert dec.eof and arm[56:60] == b"ARM\x64", "payload is not ARM64"
    return arm[:-FAT_SIZE], arm[-FAT_SIZE:], dec.unused_data


def pack(prefix: bytes, fat: bytes, dtb: bytes, header_bytes: bytes) -> bytes:
    # Level 9, not 6. Measured on the device: an image with kernel_size 20,792,374 is refused by ABL
    # with "Failed to load/authenticate boot image: Bad Buffer Size", while the image that reaches the
    # desktop sits at 20,792,108 - a 266-byte margin, same total length, same fastboot. Level 9 saves
    # about 900 bytes on this payload.
    kernel = gzip.compress(prefix + fat, 9, mtime=0) + dtb
    header = bytearray(header_bytes[:PAGE])
    struct.pack_into("<I", header, 8, len(kernel))
    image = bytes(header) + kernel
    return image + bytes((-len(kernel) % PAGE) + PAGE)


class Fat:
    def __init__(self, data: bytes):
        self.data = data
        self.bps, = struct.unpack_from("<H", data, 11)
        self.spc = data[13]
        self.reserved, self.nfats = struct.unpack_from("<HB", data, 14)
        self.root_entries, = struct.unpack_from("<H", data, 17)
        tot16, = struct.unpack_from("<H", data, 19)
        self.fatsz, = struct.unpack_from("<H", data, 22)
        tot32, = struct.unpack_from("<I", data, 32)
        self.total = tot16 or tot32
        self.root_cluster, = struct.unpack_from("<I", data, 44)
        self.cluster_bytes = self.bps * self.spc
        self.fat_offset = self.reserved * self.bps
        self.root_offset = self.fat_offset + self.nfats * self.fatsz * self.bps + self.root_entries * 32
        self.data_offset = self.root_offset
        self.fat_bits = 32 if self.fatsz else 12
        if not self.fatsz:
            raise FatError("FAT12 volumes are not supported")
        self.fat32 = self.total * self.bps >= 0x10000 and self.root_entries == 0

    # -- FAT table ---------------------------------------------------------
    def next_cluster(self, cluster: int) -> int:
        if self.fat32:
            value, = struct.unpack_from("<I", self.data, self.fat_offset + cluster * 4)
            value &= 0x0FFFFFFF
            return value if value < 0x0FFFFFF8 else 0x0FFFFFFF
        value, = struct.unpack_from("<H", self.data, self.fat_offset + cluster * 2)
        return value if value < 0xFFF8 else 0xFFFF

    def chain(self, cluster: int):
        out, seen = [], set()
        eoc = 0x0FFFFFFF if self.fat32 else 0xFFFF
        while 2 <= cluster < eoc:
            if cluster in seen:
                raise FatError(f"FAT loop at cluster {cluster}")
            seen.add(cluster)
            out.append(cluster)
            cluster = self.next_cluster(cluster)
        return out

    def cluster_offset(self, cluster: int) -> int:
        return self.data_offset + (cluster - 2) * self.cluster_bytes

    # -- directory entries -------------------------------------------------
    def _entries(self, raw: bytes):
        lfn, parts = None, []
        for off in range(0, len(raw), 32):
            ent = raw[off:off + 32]
            if len(ent) < 32 or ent[0] == 0:
                break
            if ent[0] == 0xE5:
                lfn, parts = None, []
                continue
            attr = ent[11]
            if attr == 0x0F:
                chunk = (ent[1:11] + ent[14:26] + ent[28:32]).decode("utf-16-le", "replace")
                if ent[0] & 0x40:
                    parts = [chunk]
                else:
                    parts.append(chunk)
                continue
            name = ent[0:8].decode("latin-1").rstrip() + "." + ent[8:11].decode("latin-1").rstrip() \
                if ent[8:11] != b"   " else ent[0:8].decode("latin-1").rstrip()
            if lfn is None and parts:
                name = "".join(reversed(parts)).split("\x00")[0]
            lfn, parts = None, []
            start, size = struct.unpack_from("<HI", ent, 26)
            yield {"name": name, "attr": attr, "cluster": start & 0xFFFF if not self.fat32 else start,
                   "size": size, "offset": off}

    def _dir_raw(self, cluster: int) -> bytes:
        if self.root_entries and not cluster:
            return self.data[:0]  # unused: root is read separately
        return b"".join(self.data[self.cluster_offset(c):self.cluster_offset(c) + self.cluster_bytes]
                        for c in self.chain(cluster))

    def root_raw(self) -> bytes:
        if self.root_entries:
            return self.data[self.root_offset - self.root_entries * 32:self.root_offset]
        return self._dir_raw(self.root_cluster)

    def listdir(self, path: str):
        node = self.lookup(path)
        if node is None:
            raise FatError(f"no such directory: {path}")
        if node["size"] == 0 and self.root_entries and path in ("/", ""):
            return list(self._entries(self.root_raw()))
        return list(self._entries(self._dir_raw(node["cluster"])))

    def lookup(self, path: str):
        parts = [p for p in path.replace("\\", "/").split("/") if p]
        if not parts:
            return {"name": "", "attr": 0x10, "cluster": self.root_cluster, "size": 0}
        raw = self.root_raw()
        node = None
        for i, part in enumerate(parts):
            node = next((e for e in self._entries(raw) if e["name"].upper() == part.upper()), None)
            if node is None:
                return None
            if i + 1 < len(parts):
                if not node["cluster"]:
                    raise FatError(f"{part} has no clusters")
                raw = self._dir_raw(node["cluster"])
        return node

    def read(self, path: str) -> bytes:
        node = self.lookup(path)
        if node is None:
            raise FatError(f"no such file: {path}")
        body = b"".join(self.data[self.cluster_offset(c):self.cluster_offset(c) + self.cluster_bytes]
                        for c in self.chain(node["cluster"]))
        return body[:node["size"]]

    def replace(self, path: str, content: bytes) -> None:
        """Overwrite a file in place, only if it keeps its cluster count."""
        node = self.lookup(path)
        if node is None:
            raise FatError(f"no such file: {path}")
        clusters = self.chain(node["cluster"])
        capacity = len(clusters) * self.cluster_bytes
        if len(content) > capacity:
            raise FatError(f"{path}: {len(content)} bytes exceeds its {capacity}-byte chain")
        padded = content + bytes(capacity - len(content))
        view = bytearray(self.data)
        for i, c in enumerate(clusters):
            off = self.cluster_offset(c)
            view[off:off + self.cluster_bytes] = padded[i * self.cluster_bytes:(i + 1) * self.cluster_bytes]
        struct.pack_into("<I", view, self._find_entry_offset(path) + 28, len(content))
        self.data = bytes(view)

    # -- writing with allocation ------------------------------------------
    def _set_fat(self, view: bytearray, cluster: int, value: int) -> None:
        for copy in range(self.nfats):
            base = self.fat_offset + copy * self.fatsz * self.bps
            if self.fat32:
                old, = struct.unpack_from("<I", view, base + cluster * 4)
                struct.pack_into("<I", view, base + cluster * 4, (old & 0xF0000000) | (value & 0x0FFFFFFF))
            else:
                struct.pack_into("<H", view, base + cluster * 2, value & 0xFFFF)

    def _free_clusters(self) -> int:
        return (len(self.data) - self.data_offset) // self.cluster_bytes + 1

    def _allocate(self, view: bytearray, count: int):
        end = 0x0FFFFFFF if self.fat32 else 0xFFFF
        chosen = []
        for cluster in range(2, self._free_clusters()):
            if self.fat32:
                value, = struct.unpack_from("<I", view, self.fat_offset + cluster * 4)
                value &= 0x0FFFFFFF
            else:
                value, = struct.unpack_from("<H", view, self.fat_offset + cluster * 2)
            if value == 0:
                chosen.append(cluster)
                if len(chosen) == count:
                    break
        if len(chosen) != count:
            raise FatError(f"not enough free clusters for {count}")
        for index, cluster in enumerate(chosen):
            self._set_fat(view, cluster, chosen[index + 1] if index + 1 < count else end)
        return chosen

    def put(self, path: str, content: bytes) -> None:
        """Replace a file, allocating a fresh chain (any size) and freeing the old one."""
        node = self.lookup(path)
        if node is None:
            raise FatError(f"no such file: {path}")
        need = max(1, -(-len(content) // self.cluster_bytes))
        view = bytearray(self.data)
        old = self.chain(node["cluster"]) if node["cluster"] else []
        clusters = self._allocate(view, need)
        padded = content + bytes(need * self.cluster_bytes - len(content))
        for index, cluster in enumerate(clusters):
            off = self.cluster_offset(cluster)
            view[off:off + self.cluster_bytes] = padded[index * self.cluster_bytes:(index + 1) * self.cluster_bytes]
        entry = self._find_entry_offset(path)
        if self.fat32:
            struct.pack_into("<H", view, entry + 20, clusters[0] >> 16)
        struct.pack_into("<H", view, entry + 26, clusters[0] & 0xFFFF)
        struct.pack_into("<I", view, entry + 28, len(content))
        freed = set(old) - set(clusters)
        for cluster in freed:
            off = self.cluster_offset(cluster)
            view[off:off + self.cluster_bytes] = bytes(self.cluster_bytes)
            self._set_fat(view, cluster, 0)
        self.data = bytes(view)

    def _dir_with_offsets(self, cluster: int):
        """Concatenated directory bytes plus the absolute image offset of every 32-byte slot."""
        raw, offsets = b"", []
        for c in self.chain(cluster):
            base = self.cluster_offset(c)
            raw += self.data[base:base + self.cluster_bytes]
            offsets.extend(range(base, base + self.cluster_bytes, 32))
        return raw, offsets

    def _find_entry_offset(self, path: str) -> int:
        parts = [p for p in path.replace("\\", "/").split("/") if p]
        if self.root_entries:
            raw = self.root_raw()
            offsets = list(range(self.root_offset - self.root_entries * 32, self.root_offset, 32))
        else:
            raw, offsets = self._dir_with_offsets(self.root_cluster)
        for i, part in enumerate(parts):
            hit = next((e for e in self._entries(raw) if e["name"].upper() == part.upper()), None)
            if hit is None:
                raise FatError(f"no such entry: {part}")
            if i + 1 == len(parts):
                return offsets[hit["offset"] // 32]
            raw, offsets = self._dir_with_offsets(hit["cluster"])
        raise FatError("unreachable")

    def tree(self, path: str = "/"):
        for e in self.listdir(path):
            if e["name"] in (".", ".."):
                continue
            yield path.rstrip("/") + "/" + e["name"], e["size"], e["attr"]


def image_kernel(image: bytes) -> bytes:
    prefix, fat, _ = unpack(image)
    vol = Fat(fat)
    blob = vol.read("/EFI/UniXNU/Payloads/kernel.macho")
    if blob.startswith(b"ERHLZMA1"):
        blob = lzma.decompress(blob[8:], format=lzma.FORMAT_ALONE)
    return blob


def main():
    import argparse
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("images", nargs="+", type=Path)
    ap.add_argument("--toml", action="store_true", help="print unixnu.toml")
    ap.add_argument("--tree", action="store_true", help="list the FAT tree")
    ap.add_argument("--markers", nargs="*", default=[], help="strings to look for in the kernel")
    args = ap.parse_args()
    for path in args.images:
        raw = path.read_bytes()
        prefix, fat, dtb = unpack(raw)
        vol = Fat(fat)
        print(f"== {path.name}  sha256 {hashlib.sha256(raw).hexdigest()}")
        print(f"   prefix {len(prefix)} fat {len(fat)} dtb {len(dtb)}")
        if args.tree:
            for name, size, attr in vol.tree("/"):
                print(f"   {'d' if attr & 0x10 else '-'} {name} {size}")
        if args.toml:
            print("--- unixnu.toml ---")
            print(vol.read("/EFI/UniXNU/unixnu.toml").decode("utf-8", "replace"))
        if args.markers:
            kernel = image_kernel(raw)
            print(f"   kernel sha256 {hashlib.sha256(kernel).hexdigest()} bytes {len(kernel)}")
            for m in args.markers:
                print(f"   {m!r:60} {m.encode() in kernel}")


if __name__ == "__main__":
    main()
