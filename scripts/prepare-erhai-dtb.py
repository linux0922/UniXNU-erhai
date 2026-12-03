#!/usr/bin/env python3
"""Extract the tested OPD2413 DTB from the public v0.6.0 Linux setup image.

Two artefacts come out of the same extraction:

- the plain DTB (`9201ea6c…`), which is what the UEFI build expects as input;
- with `--splash`, the same DTB plus the `/reserved-memory/splash_region` node that the images carry
  (`3e9a29d8…`), reserving the GOP framebuffer at 0xfc800000 for 0x2b00000 bytes. This is the DTB that
  belongs in the image, outside the FAT: without the reservation the OS is free to allocate over the
  splash framebuffer.

The node goes in as first child of `/reserved-memory`: the fragment carries the node's name, its `reg`
and `label` properties, the node's END and a fresh BEGIN, so the sibling that followed keeps its own
name. Both properties reference strings that already exist in the strings block, which is why the
insertion only shifts three header fields and reproduces the shipped DTB byte for byte.
"""

import argparse
import hashlib
from pathlib import Path
import struct


BOOT_SHA256 = "78bd6c5596e8d2a6740d6593830457233c35355ffc14965760ffea5dc6056a45"
DTB_SHA256 = "9201ea6c07983a8c9fc74d3414bf7fcea46aa200f32b20f942bb4fc64a99133c"
RAMOOPS = (b"", b"reserved-memory", b"ramoops@bfff00000")
SPLASH_SHA256 = "3e9a29d879668c8736eee5b27e9c9123f04cdd9106c0886e5a78c38338df4d5c"
# name (16) + reg (28) + label (32) + END (4) + BEGIN (4)
SPLASH_FRAGMENT = bytes.fromhex(
    "73706c6173685f726567696f6e000000"            # "splash_region" (13) + NUL, padded to 16
    "00000003" "00000010" "0000008d"
    "00000000" "fc800000" "00000000" "02b00000"   # reg = <0 fc800000 0 2b00000>
    "00000003" "00000013" "000007b0"
    # label = "cont_splash_region" (18 + NUL = 19) plus one alignment byte. The shipped blob has
    # 0x03 there rather than 0x00; parsers ignore padding, and matching it keeps the hash identical.
    "636f6e745f73706c6173685f726567696f6e00" "03"
    "00000002" "00000001"                          # END_NODE, BEGIN_NODE
)


def extract(boot):
    if hashlib.sha256(boot).hexdigest() != BOOT_SHA256:
        raise ValueError("Expected the pinned v0.6.0 Linux setup boot image")
    if boot[:8] != b"ANDROID!" or struct.unpack_from("<I", boot, 40)[0] != 2:
        raise ValueError("Expected an Android v2 boot header")
    page, = struct.unpack_from("<I", boot, 36)
    sizes = [struct.unpack_from("<I", boot, offset)[0] for offset in (8, 16, 24, 1632, 1648)]
    start = page + sum((size + page - 1) // page * page for size in sizes[:-1])
    dtb = bytearray(boot[start:start + sizes[-1]])
    magic, size, cursor, _, _, _, _, _, _, length = struct.unpack_from(">10I", dtb)
    if magic != 0xd00dfeed or size != len(dtb) or not 40 <= cursor < cursor + length <= size:
        raise ValueError("Invalid setup DTB")

    # Use FDT_NOP so the original offsets and all other platform data remain intact.
    structure_end = cursor + length
    stack = []
    node_start = None
    matches = 0
    while cursor + 4 <= structure_end:
        token_start = cursor
        token, = struct.unpack_from(">I", dtb, cursor)
        cursor += 4
        if token == 1:
            end = dtb.index(0, cursor, structure_end)
            stack.append(bytes(dtb[cursor:end]))
            cursor = (end + 4) & ~3
            if tuple(stack) == RAMOOPS:
                node_start = token_start
        elif token == 2:
            if tuple(stack) == RAMOOPS:
                dtb[node_start:cursor] = struct.pack(">I", 4) * ((cursor - node_start) // 4)
                matches += 1
            stack.pop()
        elif token == 3:
            prop_len, = struct.unpack_from(">I", dtb, cursor)
            cursor += 8 + ((prop_len + 3) & ~3)
        elif token == 9:
            break
        elif token != 4:
            raise ValueError(f"Unexpected FDT token {token}")
    if matches != 1 or hashlib.sha256(dtb).hexdigest() != DTB_SHA256:
        raise ValueError("The extracted DTB differs from the USB desktop reference")
    return dtb


def add_splash(dtb: bytes) -> bytes:
    """Insert the splash reservation as the first child of /reserved-memory."""
    magic, total, off_struct, off_strings, off_rsv, version, last, cpuid, size_strings, size_struct = \
        struct.unpack_from(">10I", dtb)
    if magic != 0xd00dfeed or total != len(dtb):
        raise ValueError("Not a flattened device tree")
    # The fragment references the existing strings by offset, so those offsets have to be the ones
    # the pinned DTB uses. A different DTB would otherwise get two properties pointing at whatever
    # happens to sit there.
    _, _, _, off_strings, _, _, _, _, size_strings, _ = struct.unpack_from(">10I", dtb)
    for name, offset in (("reg", 141), ("label", 0x7B0)):
        start = off_strings + offset
        if dtb[start:start + len(name) + 1] != name.encode() + b"\0" or offset >= size_strings:
            raise ValueError(f"the DTB does not carry {name!r} at strings offset {offset}: "
                             "this insertion only applies to the pinned device tree")
    body = bytearray(dtb)
    cursor, end = off_struct, off_struct + size_struct
    stack, insert_at = [], None
    while cursor < end:
        token, = struct.unpack_from(">I", body, cursor)
        if token == 1:
            name_end = body.index(0, cursor + 4, end)
            name = bytes(body[cursor + 4:name_end])
            stack.append(name)
            # Depth: the root node is "", so /reserved-memory is stack[1] and its children are
            # stack[2]. Insert after the first child's BEGIN token, before its name.
            if len(stack) == 3 and stack[0] == b"" and stack[1] == b"reserved-memory":
                insert_at = cursor + 4
                break
            cursor = (name_end + 4) & ~3
        elif token == 2:
            stack.pop()
            cursor += 4
        elif token == 3:
            length, _ = struct.unpack_from(">II", body, cursor + 4)
            cursor += 12 + ((length + 3) & ~3)
        elif token == 4:
            cursor += 4
        elif token == 9:
            break
        else:
            raise ValueError(f"Unexpected FDT token {token:#x}")
    if insert_at is None:
        raise ValueError("/reserved-memory has no children to insert before")

    out = bytearray(body[:insert_at]) + SPLASH_FRAGMENT + bytearray(body[insert_at:])
    struct.pack_into(">I", out, 4, total + len(SPLASH_FRAGMENT))                  # totalsize
    struct.pack_into(">I", out, 12, off_strings + len(SPLASH_FRAGMENT))           # off_dt_strings
    struct.pack_into(">I", out, 36, size_struct + len(SPLASH_FRAGMENT))           # size_dt_struct
    return bytes(out)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--setup-boot", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--splash", action="store_true",
                        help="add the /reserved-memory/splash_region node the image carries")
    args = parser.parse_args()
    try:
        dtb = extract(args.setup_boot.read_bytes())
        if args.splash:
            dtb = add_splash(dtb)
            if hashlib.sha256(dtb).hexdigest() != SPLASH_SHA256:
                raise ValueError("The DTB with the splash reservation differs from the shipped one")
        args.output.parent.mkdir(parents=True, exist_ok=True)
        with args.output.open("xb") as output:
            output.write(dtb)
    except (OSError, ValueError, struct.error) as error:
        parser.exit(1, f"prepare-erhai-dtb: {error}\n")
    print(f"{args.output} SHA-256 {hashlib.sha256(dtb).hexdigest()}")


if __name__ == "__main__":
    main()
