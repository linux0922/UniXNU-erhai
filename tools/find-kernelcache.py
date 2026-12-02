"""Find a prelinked kernel Mach-O inside a raw APFS volume image.

The system volume is not encrypted (only the data volume is), so the kernelcache can be located by
scanning for its segment names rather than by walking the file system: a prelinked kernel contains a
`__PRELINK_INFO` segment, and the Mach-O header sits a bounded distance before it.

    python3 find-kernelcache.py SystemOS.img out/kernelcache
"""

import mmap
import struct
import sys
from pathlib import Path

MACHO64 = b"\xcf\xfa\xed\xfe"
MACHO64_BE = b"\xfe\xed\xfa\xcf"
MH_FILESET = 0xB
MH_EXECUTE = 0x2
CPU_ARM64 = 0x0100000C


def parse_header(data, offset):
    """Return (filetype, total_size, segments) or None when this is not a plausible Mach-O."""
    try:
        magic, cputype, _sub, filetype, ncmds, sizeofcmds, _flags, _res = struct.unpack_from(
            "<IiiIIIII", data, offset)
    except struct.error:
        return None
    if magic != 0xFEEDFACF:
        return None
    if cputype != CPU_ARM64 or filetype not in (MH_EXECUTE, MH_FILESET):
        return None
    if not (0 < ncmds < 4096) or not (0 < sizeofcmds < 16 << 20):
        return None
    cursor = offset + 32
    end = cursor + sizeofcmds
    if end > len(data):
        return None
    segments, total = [], 0
    for _ in range(ncmds):
        if cursor + 8 > end:
            return None
        cmd, size = struct.unpack_from("<II", data, cursor)
        if size < 8 or cursor + size > end:
            return None
        if cmd == 0x19:  # LC_SEGMENT_64
            name = bytes(data[cursor + 8:cursor + 24]).rstrip(b"\0").decode("latin1")
            fileoff, filesize = struct.unpack_from("<QQ", data, cursor + 40)
            segments.append((name, fileoff, filesize))
            total = max(total, fileoff + filesize)
        cursor += size
    return filetype, total, segments


def main():
    image = Path(sys.argv[1])
    out = Path(sys.argv[2])
    out.parent.mkdir(parents=True, exist_ok=True)
    with image.open("rb") as handle, mmap.mmap(handle.fileno(), 0, access=mmap.ACCESS_READ) as data:
        print(f"{image} {len(data):,} bytes")
        position = 0
        candidates = 0
        while True:
            hit = data.find(b"__PRELINK_INFO", position)
            if hit < 0:
                break
            position = hit + 1
            # The header is before the segment name; look back within a bounded window.
            start = max(0, hit - (32 << 20))
            best = None
            probe = hit
            while True:
                header = data.rfind(MACHO64, start, probe)
                if header < 0:
                    break
                parsed = parse_header(data, header)
                if parsed and any(name == "__PRELINK_INFO" for name, _, _ in parsed[2]):
                    best = (header, parsed)
                    break
                probe = header
            if not best:
                continue
            header, (filetype, total, segments) = best
            candidates += 1
            names = [name for name, _, _ in segments]
            print(f"\ncandidate at 0x{header:x}  type={filetype:#x}  size={total:,}")
            print(f"  segments: {', '.join(names[:8])}{' …' if len(names) > 8 else ''}")
            if total and header + total <= len(data):
                out.write_bytes(data[header:header + total])
                print(f"  written {out} ({total:,} bytes)")
                return 0
            print("  size does not fit the image; ignoring")
        print(f"no complete prelinked kernel found ({candidates} candidate(s) rejected)")
        return 1


if __name__ == "__main__":
    sys.exit(main())
