#!/usr/bin/env python3
"""Assemble the local-UFS USB companion archive from audited build products."""

import argparse
import json
import shutil
import subprocess
import tempfile
from pathlib import Path


def assemble(args, staging):
    rebuilt, prepared = args.usb_objects, args.tree / "build"
    audited = args.audited or rebuilt
    profile = json.loads((rebuilt / "profile.json").read_text(encoding="utf-8"))
    if profile.get("root") != "local-ufs":
        raise ValueError("build the USB objects with --local-ufs for the desktop archive")

    mux = staging / "ErhaiMuxBlock.o"
    inputs = [
        audited / "PaganiUsb.late.o",
        audited / "usb-bindings.o",
        mux,
        audited / "Sm8750Rpmh.o",
        audited / "ArmCpu.o",
        rebuilt / "GeniSpi.o",
        rebuilt / "ArmSmmu4K.o",
        audited / "NativeHidInput.late.o",
        prepared / "native-hid-input/hid-original-bindings.o",
        audited / "BootWatchdogPolicy.o",
        rebuilt / "ErhaiVolatileData.o",
        audited / "xnu_crypto.o",
        rebuilt / "erhai-policy-index.o",
        prepared / "native-ram-block/NativeRamBlock.o",
        rebuilt / "erhai-storage-bindings.o",
    ]
    required = [rebuilt / "ErhaiMuxProbe.o", audited / "NativeHidInput.cpp",
                *(path for path in inputs if path != mux)]
    for path in required:
        if not path.is_file():
            raise ValueError(f"Missing USB companion input: {path}")
    symbols = subprocess.check_output(
        ["llvm-nm", "-gj", "--defined-only", rebuilt / "ErhaiMuxProbe.o"], text=True).splitlines()
    if "_erhai_start_local_root" not in symbols:
        raise ValueError("the touch object must implement the local-UFS root entry")
    subprocess.run(["llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
                    rebuilt / "ErhaiMuxProbe.o", mux], check=True)

    output = staging / "companion"
    output.mkdir()
    archive = output / "libErhaiUsbArmCpu.a"
    subprocess.run(["llvm-ar", "--format=darwin", "rcs", archive, *inputs], check=True)
    names = subprocess.check_output(["llvm-ar", "t", archive], text=True).splitlines()
    if names != [path.name for path in inputs]:
        raise ValueError("Unexpected USB companion archive members")
    shutil.copyfile(audited / "NativeHidInput.cpp", output / "NativeHidInput.cpp")
    output.rename(args.output)
    print(f"Built {args.output / archive.name} ({len(names)} members)")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("tree", "usb-objects", "output"):
        parser.add_argument(f"--{name}", type=lambda value: Path(value).resolve(), required=True)
    parser.add_argument("--audited", type=lambda value: Path(value).resolve(),
                        help="legacy separate directory for platform objects")
    args = parser.parse_args()
    if args.output.exists():
        parser.error("output directory already exists")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    try:
        with tempfile.TemporaryDirectory(prefix=".erhai-usb-archive-", dir=args.output.parent) as stage:
            assemble(args, Path(stage))
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"assemble-usb-companion: {error}\n")


if __name__ == "__main__":
    main()
