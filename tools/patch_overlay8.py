#!/usr/bin/env python3
"""Give the BAND-era presenter the 8-byte NGPOverlay answer the shipped plugin expects.

The newest presenter source answers NGP_METHOD_OVERLAY(4) with "no input, 8-byte
NGPOverlay{first,rows}" (display-src/NativeGOPWire.h). The kernel on the device
that reports f=e00002c2 op=4 (metal-band2.img) answers the same selector with the
older 16-byte NGPBand, so its size check rejects the plugin's 8-byte request with
kIOReturnBadArgument and the hand-off never starts.

This tool rewrites exactly two instructions of NativeGOPPresenter::handoffCall()
in an existing, device-booted kernel:

    ccmp x5, #16, #0, ne     -> ccmp x5, #8, #0, ne     (accept outSize 8)
    stp  xzr, xzr, [x4]      -> str  xzr, [x4]          (write 8 zero bytes)

which is what the fixed presenter compiles to (verified against the abi8 kernel).
Nothing is relinked: the kernel grows/shrinks only by recompression, every other
FAT entry keeps its bytes.
"""
import hashlib
import lzma
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from fatimg import Fat, pack, unpack
from macho import MachO

KERNEL = "/EFI/UniXNU/Payloads/kernel.macho"
HANDOFF = "__ZN18NativeGOPPresenter11handoffCallEjP4taskPKvmPvm"
CONTEXT = [0xF100009F, 0xFA5018A0, 0xFA400860, 0x52805840, 0x72BC0000, 0x540002E1, 0x52800000, 0xA9007C9F]
PATCH = {1: (0xFA5018A0, 0xFA4818A0), 7: (0xA9007C9F, 0xF900009F)}

# COMPLETE_SWAP in the same build accepts only the 16-byte NGPComplete, while the
# plugin sends the 40-byte NGPCompleteTimed first. The fixed presenter takes both
# and reads the common prefix; here the size compare becomes a NOP, which leaves
# the preceding "in != NULL && outSize == 0" flags in place.
COMPLETE_CONTEXT = [0xF100005F, 0xFA4018A0, 0xFA500860, 0x52805840, 0x72BC0000, 0x54000040]
COMPLETE_PATCH = {2: (0xFA500860, 0xD503201F)}   # ccmp x3,#16 -> nop


def compress(kernel: bytes) -> bytes:
    """Recreate the ERHLZMA1 container the boot loader reads (props 0x5d, 8 MiB dictionary).

    lzma writes the "unknown size" marker in the alone header; the boot loader
    gets the real uncompressed length, exactly like the build's containers.
    """
    stream = bytearray(lzma.compress(
        kernel, format=lzma.FORMAT_ALONE,
        filters=[{"id": lzma.FILTER_LZMA1, "preset": 6, "dict_size": 0x800000}]))
    struct.pack_into("<Q", stream, 5, len(kernel))
    return b"ERHLZMA1" + bytes(stream)


def patch_kernel(kernel: bytes) -> bytes:
    m = MachO(kernel)
    address = m.symbols.get(HANDOFF)
    if not address:
        raise SystemExit(f"{HANDOFF} is not in this kernel")
    base = m.vm_to_offset(address)
    found = None
    for delta in range(0x40, 0x200, 4):
        if list(struct.unpack_from("<8I", kernel, base + delta)) == CONTEXT:
            if found is not None:
                raise SystemExit("two op-4 blocks match; refusing to patch")
            found = base + delta
    if found is None:
        raise SystemExit("hand-off op-4 block not found; refusing to patch")
    view = bytearray(kernel)
    for index, (old, new) in PATCH.items():
        at = found + index * 4
        word, = struct.unpack_from("<I", view, at)
        if word != old:
            raise SystemExit(f"{at:#x}: expected {old:#010x}, found {word:#010x}")
        struct.pack_into("<I", view, at, new)
    print(f"handoffCall {address:#x} file {base:#x}; op-4 block {found:#x}; "
          f"patched {[hex(found + i * 4) for i in PATCH]}")

    complete = None
    for delta in range(0x40, 0x200, 4):
        if list(struct.unpack_from(f"<{len(COMPLETE_CONTEXT)}I", kernel, base + delta)) == COMPLETE_CONTEXT:
            if complete is not None:
                raise SystemExit("two COMPLETE_SWAP blocks match; refusing to patch")
            complete = base + delta
    if complete is None:
        raise SystemExit("COMPLETE_SWAP block not found; refusing to patch")
    for index, (old, new) in COMPLETE_PATCH.items():
        at = complete + index * 4
        word, = struct.unpack_from("<I", view, at)
        if word != old:
            raise SystemExit(f"{at:#x}: expected {old:#010x}, found {word:#010x}")
        struct.pack_into("<I", view, at, new)
    print(f"COMPLETE_SWAP block {complete:#x}; patched {[hex(complete + i * 4) for i in COMPLETE_PATCH]}")
    return bytes(view)


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    base_path, out_path = Path(sys.argv[1]), Path(sys.argv[2])
    if out_path.exists():
        raise SystemExit(f"refuse to overwrite {out_path}")
    raw = base_path.read_bytes()
    prefix, fat, dtb = unpack(raw)
    vol = Fat(fat)
    blob = vol.read(KERNEL)
    if not blob.startswith(b"ERHLZMA1"):
        raise SystemExit("kernel entry is not an ERHLZMA1 container")
    kernel = lzma.decompress(blob[8:], format=lzma.FORMAT_ALONE)
    patched = patch_kernel(kernel)
    packed = compress(patched)
    if lzma.decompress(packed[8:], format=lzma.FORMAT_ALONE) != patched:
        raise SystemExit("recompressed kernel does not round-trip")
    before = {}

    def walk(path: str):
        for entry in vol.listdir(path):
            if entry["name"] in (".", ".."):
                continue
            child = path.rstrip("/") + "/" + entry["name"]
            if entry["attr"] & 0x10:
                walk(child)
            else:
                before[child] = hashlib.sha256(vol.read(child)).hexdigest()

    walk("/")
    vol.put(KERNEL, packed)
    after = {path: hashlib.sha256(vol.read(path)).hexdigest() for path in before}
    changed = [path for path in before if before[path] != after[path]]
    if changed != [KERNEL]:
        raise SystemExit(f"unexpected FAT change: {changed}")
    image = pack(prefix, vol.data, dtb, raw[:4096])
    if unpack(image) != (prefix, vol.data, dtb):
        raise SystemExit("Android wrapper readback differs")
    out_path.write_bytes(image)
    written = out_path.read_bytes()
    check = Fat(unpack(written)[1])
    if lzma.decompress(check.read(KERNEL)[8:], format=lzma.FORMAT_ALONE) != patched:
        raise SystemExit("readback kernel differs")
    print(f"{len(before)} FAT entries kept; kernel {len(blob)} -> {len(packed)} bytes")
    print(f"kernel sha256 {hashlib.sha256(patched).hexdigest()}")
    print(f"{out_path} SHA-256 {hashlib.sha256(written).hexdigest()}")


if __name__ == "__main__":
    main()
