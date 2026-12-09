#!/usr/bin/env python3
"""Decode the PCI config space the tablet's Android side dumps, so the port reads real values.

The MSI capability is the part that matters here: the port has only ever seen Message Control
(word at cap+2) and guessed at the rest, while the working driver also programs the message
address and data and the per-vector masks.
"""
import pathlib
import sys

CAP_ID = {0x01: "PM", 0x05: "MSI", 0x10: "PCIe", 0x11: "MSI-X"}


def words(blob):
    return [int.from_bytes(blob[i:i + 4], "little") for i in range(0, len(blob) - 3, 4)]


def main(path):
    blob = pathlib.Path(path).read_bytes()
    if len(blob) < 64:
        raise SystemExit(f"{path}: only {len(blob)} bytes")
    vendor = int.from_bytes(blob[0:2], "little")
    device = int.from_bytes(blob[2:4], "little")
    command = int.from_bytes(blob[4:6], "little")
    status = int.from_bytes(blob[6:8], "little")
    class_code = int.from_bytes(blob[9:12], "little")
    header = blob[0x0E]
    print(f"{path}")
    print(f"  id          {vendor:#06x}:{device:#06x}")
    print(f"  command     {command:#06x}  (bus master {'on' if command & 4 else 'off'},"
          f" memory {'on' if command & 2 else 'off'}, intx {'on' if command & 0x400 else 'off'})")
    print(f"  status      {status:#06x}  (cap list {'present' if status & 0x10 else 'absent'})")
    print(f"  class       {class_code:#08x}  header {header:#04x}")

    bars = []
    for i in range(6):
        off = 0x10 + i * 4
        value = int.from_bytes(blob[off:off + 4], "little")
        bars.append(value)
    print("  bars        " + "  ".join(f"BAR{i}={v:#010x}" for i, v in enumerate(bars) if v))

    if not (status & 0x10) or header != 0:
        print("  no capability list")
        return
    cap = blob[0x34] & 0xFC
    seen = set()
    while cap and cap not in seen and cap + 2 <= len(blob):
        seen.add(cap)
        ident = blob[cap]
        nxt = blob[cap + 1] & 0xFC
        name = CAP_ID.get(ident, f"id {ident:#04x}")
        print(f"  cap {cap:#04x}  {name}")
        if ident == 0x05:
            control = int.from_bytes(blob[cap + 2:cap + 4], "little")
            addr = int.from_bytes(blob[cap + 4:cap + 8], "little")
            # bits 6:4 are the log2 of the vector count the function asks for, not the count.
            mm = (control >> 4) & 7
            print(f"      message control {control:#06x}"
                  f"  enable {'on' if control & 1 else 'off'}"
                  f"  requests {1 << mm} vector(s)  64-bit {'yes' if control & 0x80 else 'no'}"
                  f"  per-vector mask {'yes' if control & 0x100 else 'no'}")
            print(f"      message address {addr:#010x}")
            pos = cap + 8
            if control & 0x80:
                print(f"      message upper   {int.from_bytes(blob[pos:pos + 4], 'little'):#010x}")
                pos += 4
            print(f"      message data    {int.from_bytes(blob[pos:pos + 2], 'little'):#06x}")
        elif ident == 0x11:
            control = int.from_bytes(blob[cap + 2:cap + 4], "little")
            table = int.from_bytes(blob[cap + 4:cap + 8], "little")
            pba = int.from_bytes(blob[cap + 8:cap + 12], "little")
            print(f"      table size {control & 0x7ff}  enable {'on' if control & 0x8000 else 'off'}"
                  f"  table {table:#010x}  pba {pba:#010x}")
        cap = nxt


if __name__ == "__main__":
    if len(sys.argv) < 2:
        raise SystemExit("usage: wifi-dump-parse.py <config.hex> [...]")
    for name in sys.argv[1:]:
        main(name)
