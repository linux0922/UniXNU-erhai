#!/usr/bin/env python3
"""Set N_EXT on a named Mach-O symbol (llvm-objcopy cannot on Mach-O)."""
import struct
import sys
from pathlib import Path


def globalize(path: Path, name: str) -> bool:
    data = bytearray(path.read_bytes())
    magic, cpu, sub, filetype, ncmds, sizeofcmds, flags, reserved = struct.unpack_from("<8I", data)
    assert magic == 0xfeedfacf, "not a thin arm64 Mach-O object"
    off = 32
    symtab = None
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<2I", data, off)
        if cmd == 2:  # LC_SYMTAB
            symoff, nsyms, stroff, strsize = struct.unpack_from("<4I", data, off + 8)
            symtab = (symoff, nsyms, stroff, strsize)
        off += size
    assert symtab, "no symtab"
    symoff, nsyms, stroff, strsize = symtab
    table = bytearray(data)
    for i in range(nsyms):
        at = symoff + i * 16
        strx, ntype, nsect, ndesc, nvalue = struct.unpack_from("<IBBHQ", table, at)
        end = data.index(b"\0", stroff + strx)
        if data[stroff + strx:end].decode() == name:
            if ntype & 1:
                return False
            table[at + 4] = ntype | 1
            path.write_bytes(table)
            return True
    raise SystemExit(f"symbol not found: {name}")


if __name__ == "__main__":
    changed = globalize(Path(sys.argv[1]), sys.argv[2])
    print("globalized" if changed else "already global")
