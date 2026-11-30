"""Print nodes of a flattened device tree, optionally only those whose path matches a filter.

    python dtb_dump.py <fdt-blob> [substring]

The blob is the FDT the stock firmware hands over (magic 0xd00dfeed). Properties print as hex words
plus, where the bytes are printable, the string form - the backlight node's compatible/reg and the
bus it hangs from are what matter for the brightness work.
"""
import struct
import sys


def u32(blob, at):
    return struct.unpack_from(">I", blob, at)[0]


def strings(blob, off, end):
    out = {}
    at = off
    while at < end:
        stop = blob.index(b"\0", at)
        out[at - off] = blob[at:stop].decode("latin-1")
        at = stop + 1
    return out


def parse(blob):
    total, off_struct, off_strings = u32(blob, 4), u32(blob, 8), u32(blob, 12)
    table = strings(blob, off_strings, total)
    at = off_struct
    path = []
    nodes = []
    while True:
        tag = u32(blob, at)
        at += 4
        if tag == 1:  # BEGIN_NODE
            stop = blob.index(b"\0", at)
            name = blob[at:stop].decode("latin-1")
            at = (stop + 4) & ~3
            path.append(name)
            nodes.append(("/" + "/".join(p for p in path if p), {}))
        elif tag == 2:  # END_NODE
            path.pop()
        elif tag == 3:  # PROP
            length, nameoff = u32(blob, at), u32(blob, at + 4)
            at += 8
            value = blob[at:at + length]
            at = (at + length + 3) & ~3
            nodes[-1][1][table.get(nameoff, f"?{nameoff}")] = value
        elif tag == 4:  # NOP
            continue
        elif tag == 9:  # END
            break
        else:
            raise SystemExit(f"bad tag {tag} at {at:#x}")
    return nodes


def show(node, props, indent):
    print(f"{'  ' * indent}{node}")
    for name, value in props.items():
        words = " ".join(f"{u32(value, i):08x}" for i in range(0, len(value) - 3, 4))
        try:
            text = value.rstrip(b"\0").decode("ascii")
            text = f' "{text}"' if all(32 <= ord(c) < 127 for c in text) else ""
        except UnicodeDecodeError:
            text = ""
        print(f"{'  ' * (indent + 1)}{name} [{len(value)}] {words}{text}")


def main(path, needle=""):
    blob = open(path, "rb").read()
    nodes = parse(blob)
    for node, props in nodes:
        if needle and needle not in node:
            continue
        show(node, props, node.count("/") - 1)


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2] if len(sys.argv) > 2 else "")
