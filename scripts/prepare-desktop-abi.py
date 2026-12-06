#!/usr/bin/env python3
"""Materialise the Erhai desktop ABI products in an already compiled XNU tree."""

import argparse
import hashlib
import json
import runpy
import struct
import subprocess
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]
ABI = REPO / "baseline/desktop/abi"
CXX_RECORD = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"


def storage_report(original, contract):
    info = next(seg for seg in original.image["segments"] if seg["name"] == "__PRELINK_INFO")
    metadata = original.prelink["unserialize_xml"](
        original.read(info["va"] - original.slide, info["filesize"]))
    entry, = [item for item in metadata["_PrelinkInfoDictionary"]
              if item["CFBundleIdentifier"] == "com.apple.iokit.IOStorageFamily"]
    offset = original.prelink["backed_offset"](original.image["segments"],
                                                entry["_PrelinkExecutableLoadAddr"], 32, len(original.data))
    text = next(seg for seg in original.prelink["macho"](original.data, offset)["segments"]
                if seg["name"] == "__TEXT_EXEC")
    digest = hashlib.sha256(original.read(text["va"] - original.slide, text["filesize"])).hexdigest()
    if digest != contract["original_executable_sha256"]:
        raise ValueError("Original storage executable differs from the audited 21H461 class")
    table = int(contract["vtable"], 16)
    methods = contract["methods"]
    if len(methods) != 190 or original.read(table, 16) != bytes(16):
        raise ValueError("Unexpected original storage vtable")
    slots = original.pointers(table + 16, len(methods))
    if not all(slots) or any(original.read(slots[i], 4) != struct.pack("<I", 0xd4200020) for i in (0, 1)):
        raise ValueError("Original storage destructor witnesses changed")
    report = {key: value for key, value in contract.items() if key != "methods"}
    report.update({"original_sha256": original.sha256, "slide": -original.slide, "method_slots": len(methods),
                   "live_metadata_observed": False,
                   "methods": [{"slot": index, "reference_name": name, "candidate_target": hex(slots[index])}
                               for index, name in enumerate(methods)]})
    return report


def write_once(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.exists():
        if path.read_bytes() != data:
            raise ValueError(f"Existing ABI product differs: {path}; use a clean output directory")
    else:
        with path.open("xb") as stream:
            stream.write(data)


def stage_bindings(original, contract, folder, header, obj, clang):
    constants = contract["bindings"]
    base = int(constants[contract["vtable"]][0], 16)
    slots = original.pointers(base + 16, contract["slots"])
    lines = []
    for name, witness in constants.items():
        address = int(witness[0], 16)
        if len(witness) == 2 and slots[witness[1]] != address:
            raise ValueError(f"Original ABI slot changed for {name}")
        lines.extend((f".globl {name}", f".set {name}, {address:#x}"))
    asm = folder / "original-bindings.S"
    write_once(folder / header, (ABI / header).read_bytes())
    write_once(asm, ("\n".join(lines) + "\n").encode())
    if not (folder / obj).exists():
        subprocess.run([clang, "-target", "arm64-apple-ios17.0", "-c", asm, "-o", folder / obj], check=True)


def prepare(args):
    parser = runpy.run_path(str(args.tree / "kits/NativePrelink/native_prelink.py"))
    reader = runpy.run_path(str(REPO / "scripts/build-desktop-usb-platform.py"))
    original = reader["OriginalImage"](args.kernelcache, parser)
    contracts = json.loads((ABI / "contracts.json").read_text(encoding="utf-8"))
    report = storage_report(original, contracts["storage"])
    write_once(args.output / "storage-audit.json", (json.dumps(report, indent=2) + "\n").encode())

    for name, header, obj in (
        ("native-hid-input", "OriginalHidDeviceABI.h", "hid-original-bindings.o"),
        ("native-legacy-display", "OriginalLegacyFramebufferABI.h", "original-bindings.o"),
    ):
        stage_bindings(original, contracts[name], args.output / name, header, obj, args.clang)

    record = json.loads((args.tree / CXX_RECORD).read_text().strip().rstrip(","))
    command_for = runpy.run_path(str(args.tree / "scripts/build-arm-platform.py"))["compile_command"]
    for name, source in (
        ("native-hid-input", args.tree / "drivers/NativeHidInput/NativeHidInput.cpp"),
        ("native-legacy-display", REPO / "drivers/NativeMobileDisplay/NativeLegacyDisplay.cpp"),
        ("native-gop-presenter", REPO / "drivers/NativeMobileDisplay/NativeGOPPresenter.cpp"),
        ("native-ram-block", args.tree / "drivers/NativeRamBlock/NativeRamBlock.cpp"),
    ):
        if not source.is_file():
            raise ValueError(f"Missing prepared driver source: {source}")
        folder = args.output / name
        folder.mkdir(parents=True, exist_ok=True)
        output = folder / (source.stem + ".o")
        includes = [folder, (args.tree / CXX_RECORD).parent, args.tree / "build/storage-abi/include"]
        if args.darwinboot:
            includes.append(args.darwinboot)
        command = command_for(record, source, output) + [f"-I{directory}" for directory in includes]
        path = folder / "compile-command.json"
        if not path.exists():
            write_once(path, (json.dumps(command, indent=2) + "\n").encode())
        if name == "native-ram-block" and not output.exists():
            subprocess.run(command, cwd=record["directory"], check=True)
    print(f"Prepared desktop bindings, compile records and storage audit in {args.output}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("tree", "kernelcache", "output"):
        parser.add_argument("--" + name, type=lambda value: Path(value).resolve(), required=True)
    parser.add_argument("--darwinboot", type=lambda value: Path(value).resolve())
    parser.add_argument("--clang", default="clang")
    try:
        prepare(parser.parse_args())
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError, struct.error) as error:
        parser.exit(1, f"prepare-desktop-abi: {error}\n")


if __name__ == "__main__":
    main()
