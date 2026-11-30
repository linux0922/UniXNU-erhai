#!/usr/bin/env python3
"""Inspect the presenter object inside a display archive: does it carry the
8-byte NGPOverlay answer, the 40-byte completion, the close hook and the NGP seq
line? Also check that the initializer symbol is external (the display probe
references it, so a local one fails the link)."""
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from macho import MachO


def members(data: bytes):
    assert data.startswith(b"!<arch>\n"), "not an ar archive"
    offset = 8
    while offset + 60 <= len(data):
        header = data[offset:offset + 60]
        name = header[:16].decode("latin-1").rstrip()
        size = int(header[48:58].decode().strip() or 0)
        body = data[offset + 60:offset + 60 + size]
        if name.startswith("#1/"):
            length = int(name[3:])
            name = body[:length].rstrip(b"\0").decode("latin-1")
            body = body[length:]
        yield name, body
        offset += 60 + size + (size & 1)


for arg in sys.argv[1:]:
    archive = Path(arg)
    data = archive.read_bytes()
    print(f"== {archive.name} {len(data)} bytes")
    for name, body in members(data):
        print(f"   {name:34} {len(body)}")
        if "NativeGOPPresenter" not in name:
            continue
        marks = {
            "8-byte overlay": b"\xfa\x48\x18\xa0",        # ccmp x5,#8
            "8-byte store": b"\x9f\x00\x00\xf9",          # str xzr,[x4]
            "16-byte band store": b"\x9f\x7c\x00\xa9",    # stp xzr,xzr,[x4]
            "sequence line": b"NGP seq %x/%x/%x",
            "handoff off line": b"NGP handoff off",
            "close hook ref": b"native_gop_handoff_closed",
            "overlay struct": b"NGPOverlay",
        }
        for label, mark in marks.items():
            print(f"      {label:22} {mark in body}")
        try:
            m = MachO(body)
        except AssertionError:
            continue
        for symbol in ("__GLOBAL__sub_I_NativeGOPPresenter.cpp", "_native_gop_handoff_call",
                       "_native_gop_handoff_memory", "_native_gop_handoff_closed"):
            print(f"      {symbol:45} {m.symbols.get(symbol, 0):#x}")
        # N_EXT bit of the initializer (0x01 = external)
        base = m.symtab["symoff"]
        for index in range(m.symtab["nsyms"]):
            strx, ntype, sect, desc, value = struct.unpack_from("<IBBHQ", body, base + index * 16)
            start = m.symtab["stroff"] + strx
            if not strx:
                continue
            name_ = body[start:body.index(b"\0", start)].decode("latin-1")
            if "sub_I_NativeGOPresenter" in name_:
                print(f"      initializer symbol {name_} ntype={ntype:#x} external={bool(ntype & 1)}")
