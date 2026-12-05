#!/usr/bin/env python3
"""Rebuild libErhaiPresentDisplay.late.a from this repository's display sources.

The archive has four members; three are compiled from source here, one is assembled from the ABI
bindings the prepared tree carries:

    NativeLegacyDisplay.late.o   drivers/NativeMobileDisplay/NativeLegacyDisplay.cpp
    LegacyDisplayProbe.o         baseline/kits/erhai/LegacyDisplayProbe.cpp
    NativeGOPPresenter.late.o    drivers/NativeMobileDisplay/NativeGOPPresenter.cpp
    original-bindings.o          <tree>/build/native-legacy-display/original-bindings.S

The `.late` form exists because the kernel's prelinker owns `__DATA,__mod_init_func`: the section is
dropped and the file's own initializer is exported so the display probe can call it.

What this cannot do is re-derive the bindings: those come from an ABI audit of the original 21H461
kernelcache (`scripts/audit-mobile-graphics-legacy.py`), which needs that kernelcache and the
recorded runtime observation. The prepared tree stores the audit's output, so a rebuild works from
there; a rebuild *of the audit* still needs the original kernel.

    python3 scripts/dev/build-display-archive.py --tree <prepared tree> --out work/display/libErhaiPresentDisplay.late.a
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]


def record(tree: Path, name: str) -> Path:
    return tree / "build" / name / "compile-command.json"


def rewrite(command: list[str], source: Path, output: Path, extra: list[str]) -> list[str]:
    """Swap the recorded source and object paths, keep the flags.

    The record also forces headers in with `-include`; one of them was recorded at a path in the
    maintainer's home directory. Anything that now lives beside the sources is redirected here, so a
    clone does not inherit a path that only existed on one machine.
    """
    original = next((arg for arg in command if arg.endswith(".cpp")), None)
    if original is None:
        raise SystemExit("compile record has no source file")
    out = []
    index = 0
    while index < len(command):
        arg = command[index]
        if arg == original:
            out.append(str(source))
        elif arg == "-o":
            out += ["-o", str(output)]
            index += 1
        elif arg == "-include" and command[index + 1].endswith("ErhaiFullGop.h"):
            local = REPO / "drivers/NativeMobileDisplay/ErhaiFullGop.h"
            out += ["-include", str(local)]
            index += 1
        else:
            out.append(arg)
        index += 1
    return out + extra


def run(command, cwd=None):
    result = subprocess.run(command, cwd=cwd, capture_output=True, text=True)
    if result.returncode:
        print(" ".join(map(str, command[:4])), "…", file=sys.stderr)
        print(result.stderr[-2000:], file=sys.stderr)
        raise SystemExit(f"command failed with {result.returncode}")
    return result


def stage_late(objcopy: str, obj: Path, late: Path, initializer: str):
    """Drop the owned initializer section, then export the initializer itself.

    llvm-objcopy has no Mach-O `--globalize-symbol`, so the second half is done by editing the
    symbol table directly (scripts/dev/globalize-symbol.py).
    """
    run([objcopy, "--remove-section=__DATA,__mod_init_func", str(obj), str(late)])
    run([sys.executable, str(REPO / "scripts/dev/globalize-symbol.py"), str(late), initializer])


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--tree", type=Path, required=True, help="prepared UniXNU tree")
    parser.add_argument("--source", type=Path, default=REPO / "drivers/NativeMobileDisplay")
    parser.add_argument("--kits", type=Path, default=REPO / "baseline/kits")
    parser.add_argument("--out", type=Path, default=REPO / "work/display/libErhaiPresentDisplay.late.a")
    parser.add_argument("--darwinboot", type=Path,
                        help="DarwinBootPkg/Driver directory, for DiagFont.h (a diagnostic font table "
                             "vendored from the Android bootloader)")
    parser.add_argument("--keep", action="store_true", help="keep the intermediate objects")
    parser.add_argument("--standard-permissions", action="store_true",
                        help="compile the display driver without the experimental sandbox grant")
    args = parser.parse_args()

    tree = args.tree.resolve()
    args.source = args.source.resolve()
    args.out = args.out.resolve()
    stage = args.out.parent
    stage.mkdir(parents=True, exist_ok=True)

    build = tree / "build/native-legacy-display"
    header = build / "OriginalLegacyFramebufferABI.h"
    bindings_asm = build / "original-bindings.S"
    missing = [str(path) for path in (header, bindings_asm) if not path.is_file()]
    if missing:
        raise SystemExit(
            "the prepared tree has no ABI products: " + ", ".join(missing) + "\n"
            "those come from the audit of the original kernelcache; run it once on a tree that has "
            "the 21H461 kernelcache, or point --tree at a tree that already carries them")

    # The display unit includes the generated header by name; put it where the compiler looks.
    shutil.copy2(header, stage / header.name)
    # meta_features.h is a build product of the kernel tree, next to the iokit development headers.
    meta = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT"
    include = ["-I", str(stage)]
    if args.standard_permissions:
        include.append("-DERHAI_STANDARD_DISPLAY_PERMISSIONS")
    if (meta / "meta_features.h").is_file():
        include += ["-I", str(meta)]
    if args.darwinboot:
        font = args.darwinboot.resolve() / "DiagFont.h"
        if not font.is_file():
            raise SystemExit(f"--darwinboot has no DiagFont.h: {font}")
        include += ["-I", str(font.parent)]

    obj = stage / "NativeLegacyDisplay.o"
    late = stage / "NativeLegacyDisplay.late.o"
    command = json.loads(record(tree, "native-legacy-display").read_text())
    # The record's include paths start with ".", which means its own build directory, so compile
    # from there rather than from wherever this script was started.
    run(rewrite(command, args.source / "NativeLegacyDisplay.cpp", obj, include), cwd=build)
    stage_late("llvm-objcopy", obj, late, "__GLOBAL__sub_I_NativeLegacyDisplay.cpp")
    print(f"  {late.name:<28} {late.stat().st_size:,} bytes")

    probe = stage / "LegacyDisplayProbe.o"
    probe_record = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
    if not probe_record.is_file():
        raise SystemExit(f"missing probe compile record: {probe_record}")
    entry = json.loads(probe_record.read_text().strip().rstrip(","))
    source = args.kits / "erhai/LegacyDisplayProbe.cpp"
    cmd, index = [], 0
    arguments = entry["arguments"]
    while index < len(arguments):
        value = arguments[index]
        if value == entry["file"]:
            cmd.append(str(source))
        elif value == "-o":
            cmd += ["-o", str(probe)]
            index += 1
        elif value == "-Xclang" and arguments[index + 1].startswith("-W"):
            index += 1
        elif not value.startswith("-W"):
            cmd.append(value)
        index += 1
    cmd += ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Wno-unnecessary-virtual-specifier",
            "-Wno-c99-designator", "-Wno-reorder-init-list", "-Wno-deprecated-enum-enum-conversion",
            "-Wno-unused-but-set-global", "-Wno-missing-designated-field-initializers",
            "-I", str(tree / ".cache/xnu-work/osfmk"), *include]
    run(cmd, cwd=entry["directory"])
    print(f"  {probe.name:<28} {probe.stat().st_size:,} bytes")

    presenter_obj = stage / "NativeGOPPresenter.o"
    presenter_late = stage / "NativeGOPPresenter.late.o"
    presenter_build = tree / "build/native-gop-presenter"
    command = json.loads(record(tree, "native-gop-presenter").read_text())
    run(rewrite(command, args.source / "NativeGOPPresenter.cpp", presenter_obj, include),
        cwd=presenter_build)
    stage_late("llvm-objcopy", presenter_obj, presenter_late, "__GLOBAL__sub_I_NativeGOPPresenter.cpp")
    print(f"  {presenter_late.name:<28} {presenter_late.stat().st_size:,} bytes")

    bindings = stage / "original-bindings.o"
    # Pure .set aliases: no SDK, no headers, so this assembles on Linux as it does on macOS.
    run(["clang", "-target", "arm64-apple-ios17.0", "-c", str(bindings_asm), "-o", str(bindings)])
    print(f"  {bindings.name:<28} {bindings.stat().st_size:,} bytes")

    if args.out.exists():
        args.out.unlink()
    run(["llvm-ar", "rcs", str(args.out), str(late), str(bindings), str(probe), str(presenter_late)])
    members = run(["llvm-ar", "t", str(args.out)]).stdout.split()
    print(f"\narchive {args.out}  {args.out.stat().st_size:,} bytes  {len(members)} members")
    if not args.keep:
        for path in (obj, presenter_obj):
            path.unlink(missing_ok=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
