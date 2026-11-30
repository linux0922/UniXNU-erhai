"""Switch the display gamut the device tree reports from P3 to sRGB.

CoreAnimation picks a ten-bit wide surface when the system says the panel is P3; with sRGB it hands over plain
8-bit BGRA, which is the only format the hand-off GPU client can copy. The property lives in the Apple device
tree as a 32-byte name, a big-endian length and the value padded to four bytes, so P3 (length 3) and sRGB
(length 4) occupy the same slot and nothing else in the file moves.
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from fatimg import unpack, pack, Fat

ADT = "/EFI/UniXNU/Payloads/kernel.macho.adt"
NAME = b"artwork-display-gamut"


def patch(adt: bytes) -> bytes:
    at = adt.find(NAME)
    if at < 0:
        raise SystemExit("artwork-display-gamut not found")
    # The name occupies 32 bytes, then a little-endian length and the value padded to four bytes.
    value_at = adt.find(b"P3\x00\x00", at)
    if value_at < 0:
        raise SystemExit("P3 value not found after the key")
    length_at = value_at - 4
    length = int.from_bytes(adt[length_at:value_at], "little")
    print(f"key at {at:#x}, length at {length_at:#x} = {length}, value {adt[value_at:value_at+4]!r}")
    if length != 3:
        raise SystemExit(f"unexpected length {length}")
    out = bytearray(adt)
    out[length_at:value_at] = (4).to_bytes(4, "little")
    out[value_at:value_at + 4] = b"sRGB"
    return bytes(out)


def main(source, target):
    raw = Path(source).read_bytes()
    prefix, fat, dtb = unpack(raw)
    volume = Fat(fat)
    adt = volume.read(ADT)
    fixed = patch(adt)
    volume.replace(ADT, fixed)
    image = pack(prefix, volume.data, dtb, raw[:4096])
    Path(target).write_bytes(image)
    print(f"wrote {target} ({len(image)} bytes)")


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
