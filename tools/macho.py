#!/usr/bin/env python3
"""Minimal Mach-O (64-bit little-endian) reader: segments, sections, symbols,
plus a tiny ARM64 decoder for the handful of encodings needed to locate and
verify one instruction in the kernel."""
import struct


class MachO:
    def __init__(self, data: bytes):
        self.data = data
        self.magic, self.cputype, self.cpusub, self.filetype, ncmds, sizeofcmds, self.flags, _ = \
            struct.unpack_from("<8I", data)
        assert self.magic == 0xFEEDFACF, f"not a 64-bit Mach-O: {self.magic:#x}"
        self.segments = []
        self.sections = []
        self.symtab = None
        offset = 32
        for _ in range(ncmds):
            cmd, size = struct.unpack_from("<II", data, offset)
            if cmd == 0x19:                                   # LC_SEGMENT_64
                name = data[offset + 8:offset + 24].rstrip(b"\0").decode()
                vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<4Q", data, offset + 24)
                nsects, = struct.unpack_from("<I", data, offset + 64)
                self.segments.append({"name": name, "vmaddr": vmaddr, "vmsize": vmsize,
                                      "fileoff": fileoff, "filesize": filesize})
                base = offset + 72
                for index in range(nsects):
                    sect = base + index * 80
                    sname = data[sect:sect + 16].rstrip(b"\0").decode()
                    addr, size_ = struct.unpack_from("<2Q", data, sect + 32)
                    soff, = struct.unpack_from("<I", data, sect + 48)
                    self.sections.append({"name": sname, "segname": name, "addr": addr,
                                          "size": size_, "offset": soff})
            elif cmd == 0x2:                                  # LC_SYMTAB
                symoff, nsyms, stroff, strsize = struct.unpack_from("<4I", data, offset + 8)
                self.symtab = {"symoff": symoff, "nsyms": nsyms, "stroff": stroff, "strsize": strsize}
            offset += size
        self.symbols = {}
        if self.symtab:
            for index in range(self.symtab["nsyms"]):
                base = self.symtab["symoff"] + index * 16
                strx, ntype, sect, desc, value = struct.unpack_from("<IBBHQ", data, base)
                if not strx or ntype & 0x0E == 0x0E:            # empty or section-scoped
                    continue
                start = self.symtab["stroff"] + strx
                end = data.index(b"\0", start)
                name = data[start:end].decode("latin-1")
                self.symbols.setdefault(name, value)

    def vm_to_offset(self, address: int) -> int:
        for seg in self.segments:
            if seg["vmaddr"] <= address < seg["vmaddr"] + seg["filesize"]:
                return seg["fileoff"] + (address - seg["vmaddr"])
        raise KeyError(f"address {address:#x} is not backed by a file segment")

    def symbol_at(self, address: int):
        return self.symbols.get(address)


def decode_bl(word: int, pc: int):
    if word >> 26 != 0x25:
        return None
    imm = word & 0x03FFFFFF
    if imm & 0x02000000:
        imm -= 0x04000000
    return pc + imm * 4


def describe(word: int, pc: int, macho: MachO):
    target = decode_bl(word, pc)
    if target is not None:
        return f"bl {macho.symbols.get(target, hex(target))}"
    if word == 0xD503201F:
        return "nop"
    if word & 0xFFFFFC1F == 0xD65F0000:
        return f"ret x{(word >> 5) & 31}"
    if word & 0x7F800000 == 0x52800000:                       # MOVZ 32-bit
        rd, imm = word & 31, (word >> 5) & 0xFFFF
        hw = (word >> 21) & 3
        return f"mov w{rd}, #{imm << (16 * hw)}"
    if word & 0x7F800000 == 0x72800000:                       # MOVK 32-bit
        rd, imm = word & 31, (word >> 5) & 0xFFFF
        hw = (word >> 21) & 3
        return f"movk w{rd}, #{imm:#x}, lsl #{16 * hw}"
    if word & 0xFFC00000 == 0xA9800000:
        return "stp/ldp"
    if word & 0x7F000000 == 0x71000000:                       # SUBS imm32
        rd, rn, imm = word & 31, (word >> 5) & 31, (word >> 10) & 0xFFF
        return f"cmp w{rn}, #{imm}" if rd == 31 else f"subs w{rd}, w{rn}, #{imm}"
    if word & 0x7F000000 == 0x31000000:
        rd, rn, imm = word & 31, (word >> 5) & 31, (word >> 10) & 0xFFF
        return f"adds w{rd}, w{rn}, #{imm}"
    if word & 0x1F000000 == 0x1A000000:
        return "cset/csel"
    return f".word {word:#010x}"


def dump(macho: MachO, address: int, count: int, start_pc=None):
    pc = start_pc if start_pc is not None else address
    out = []
    for index in range(count):
        at = address + index * 4
        word, = struct.unpack_from("<I", macho.data, macho.vm_to_offset(at))
        out.append(f"{at:#014x}  {word:08x}  {describe(word, pc + index * 4, macho)}")
    return out
