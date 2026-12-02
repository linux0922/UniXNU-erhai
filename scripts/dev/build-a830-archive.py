#!/usr/bin/env python3
"""Compile the A830 archive from this repository's sources.

The kernel links against `libErhaiS9Metal639.a`, which until now was built outside this
repository. Everything it contains is source here except the UniXNU `kits/` units, so the
archive can be rebuilt: this walks the object list recorded in `baseline/a830-archive.json`,
compiles each unit with the same XNU record the kernel build uses, and archives the result.

    scripts/dev/build-a830-archive.py --tree ~/erhai-a830-s0/tree \
        --inputs ~/erhai-a830-s0/inputs --out work/a830/libErhaiS9Metal639.a --only A830Fence

`--only` exists so one unit can be checked before compiling fifty. Objects are compared with
`tools/check-a830` afterwards; byte equality with the old archive is not expected (different
clang build), symbol equality is.
"""
import argparse
import json
import os
import shlex
import subprocess
import sys
from pathlib import Path
import runpy
import shutil

REPO = Path(__file__).resolve().parents[2]
MANIFEST = REPO / "baseline" / "a830-archive.json"


def source_for(member, source, kits):
    stem = member.removesuffix(".o").removesuffix(".platform").removesuffix(".kit")
    for candidate in (
        source / (stem + ".cpp"),
        source / (stem + ".c"),
        source / "platform/sm8750" / (stem + ".cpp"),
        source / "platform/sm8750" / (stem + ".c"),
    ):
        if candidate.exists():
            return candidate
    for root in kits:
        for candidate in (root / stem / (stem + ".c"), root / stem / (stem + ".cpp"),
                          root / (stem + ".c"), root / (stem + ".cpp")):
            if candidate.exists():
                return candidate
        found = next(iter(sorted(root.rglob(stem + ".c"))), None) if root.exists() else None
        if found:
            return found
    return None


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--tree", type=Path, required=True, help="tree that carries the XNU build records")
    parser.add_argument("--source", type=Path, default=REPO / "drivers/Adreno830")
    parser.add_argument("--kits", type=Path, action="append", default=[],
                        help="kits/ directory, repeatable (default: <tree>/kits)")
    parser.add_argument("--inputs", type=Path, help="A830 inputs directory (firmware headers)")
    parser.add_argument("--out", type=Path, default=REPO / "work/a830/libErhaiS9Metal639.a")
    parser.add_argument("--only", action="append", default=[], help="compile only these members, for a quick check")
    parser.add_argument("--adreno-metal", type=Path, help="drivers/AdrenoMetal from the tree (default: <tree>/drivers/AdrenoMetal)")
    parser.add_argument("--accelerator-object", type=Path,
                        help="fallback NativeAdrenoAccelerator.late.o when llvm-objcopy cannot stage it")
    parser.add_argument("--no-isolate-rpmh", action="store_true",
                        help="keep the archive's RPMh symbols unprefixed (they then collide with a second RPMh unit)")
    parser.add_argument("--no-compose", dest="compose", action="store_false",
                        help="compile Adreno830Start/NativeAdrenoMemory exactly as they are on disk")
    parser.add_argument("--prebuilt-dir", type=Path, default=REPO / "baseline/prebuilt",
                        help="directory of prebuilt members to prefer (e.g. a unit whose source is missing)")
    parser.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 4)
    args = parser.parse_args()

    # The compile recipe runs with its own working directory, so a relative --out would send
    # object files to the wrong place; make every path absolute before compiling.
    args.out = args.out.resolve()
    args.source = args.source.resolve()
    args.tree = args.tree.resolve()
    args.kits = [kit.resolve() for kit in args.kits]
    if args.inputs:
        args.inputs = args.inputs.resolve()
    if args.prebuilt_dir:
        args.prebuilt_dir = args.prebuilt_dir.resolve()
    kits = args.kits or [args.tree / "kits"]
    manifest = json.loads(MANIFEST.read_text())
    members = args.only or manifest["objects"]

    recipe = runpy.run_path(str(args.source / "scripts/build-adreno830.py"))
    record = recipe["load_record"](args.tree, recipe["CXX_RECORD"])
    c_record = recipe["load_record"](args.tree, recipe["C_RECORD"])

    includes = ["-I", str(args.source), "-I", str(args.source / "platform/sm8750"),
                "-I", str(args.tree / ".cache/xnu-work/osfmk")]
    for root in kits:
        if not root.exists():
            continue
        for kit in sorted(path for path in root.iterdir() if path.is_dir()):
            includes += ["-I", str(kit)]
    if args.inputs:
        includes += ["-I", str(args.inputs)]
    repro = shlex.split(os.environ.get("ERHAI_REPRO_FLAGS", ""))
    flags = [*repro, *includes, *recipe["WARNINGS"], "-Wno-self-assign",
             "-Wno-parentheses-equality", "-Wno-missing-designated-field-initializers"]

    # Two units are not compiled as they sit on disk. The driver build prepends an include of the
    # (patched) memory header to Adreno830Start.cpp and appends erhai-a830-frame.inc,
    # erhai-a830-scanout.inc and erhai-a830-present.inc; it appends erhai-a830-import.inc to
    # NativeAdrenoMemory.cpp, and importSurface exists only in that fragment. Compiling the plain
    # files yields a member without the presenter and without the surface import — a different
    # translation unit from the one the kernel links, which is not what this archive should mean.
    composed = args.out.parent / "composed"
    staged = {}
    if args.compose:
        composed.mkdir(parents=True, exist_ok=True)
        fragments = Path(__file__).parent

        header = (args.source / "NativeAdrenoMemory.h").read_text()
        declaration = "    IOReturn importSurface(IOMemoryDescriptor *, size_t, unsigned);\n"
        if declaration not in header:
            marker = "    IOReturn importDevice("
            if header.count(marker) != 1:
                raise SystemExit("NativeAdrenoMemory.h: importDevice anchor not found once")
            header = header.replace(marker, declaration + marker)
        (composed / "NativeAdrenoMemory.h").write_text(header)

        start = (args.source / "Adreno830Start.cpp").read_text()
        start += "\n" + (fragments / "erhai-a830-frame.inc").read_text()
        start += "\n" + (fragments / "erhai-a830-scanout.inc").read_text()
        start = ('#include "NativeAdrenoMemory.h"\n' + start + "\n" +
                 (fragments / "erhai-a830-present.inc").read_text())
        (composed / "Adreno830Start.cpp").write_text(start)
        staged["Adreno830Start.o"] = composed / "Adreno830Start.cpp"

        memory = (args.source / "NativeAdrenoMemory.cpp").read_text()
        memory += "\n" + (fragments / "erhai-a830-import.inc").read_text()
        (composed / "NativeAdrenoMemory.cpp").write_text(memory)
        staged["NativeAdrenoMemory.o"] = composed / "NativeAdrenoMemory.cpp"
        print(f"  composed {', '.join(sorted(staged))} from source plus the driver build's fragments")

    objects, missing = [], []
    args.out.parent.mkdir(parents=True, exist_ok=True)
    for member in members:
        unit = source_for(member, args.source, kits)
        if unit is None:
            missing.append(member)
            continue
        obj = args.out.parent / member
        chosen = c_record if unit.suffix == ".c" else record
        unit_flags = list(flags)
        if member in staged:
            unit = staged[member]
            unit_flags += ["-I", str(composed)]
        if unit.suffix == ".c":
            unit_flags += ["-I", str(args.source / "platform/sm8750")]
        recipe["compile_one"]((chosen, unit, obj, unit_flags))
        objects.append(obj)
        print(f"  {member:<34} <- {unit.relative_to(args.source) if args.source in unit.parents else unit}")

    if missing:
        print(f"\n{len(missing)} members have no source here: {', '.join(missing)}")
    if not objects:
        print("nothing compiled", file=sys.stderr)
        return 1

    if args.only:
        print(f"\n{len(objects)} object(s) in {args.out.parent}; archive not written for --only runs")
        return 0

    # The accelerator unit and its ABI bindings are generated, not compiled from a plain
    # source file: stage_accelerator() emits the shim, the bound unit and original-bindings.o.
    # NativeAdrenoAccelerator.cpp includes "../AdrenoMetal/OriginalAcceleratorABI.h": a path
    # relative to drivers/, not an -I entry, so the sibling directory has to exist.
    metal = args.adreno_metal or (args.tree / "drivers/AdrenoMetal")
    sibling = args.source.parent / "AdrenoMetal"
    if metal.is_dir() and not sibling.exists():
        sibling.symlink_to(metal, target_is_directory=True)
        print(f"  linked {sibling} -> {metal}")

    if "stage_accelerator" in recipe:
        try:
            staged, bindings, plan = recipe["stage_accelerator"](args.tree, args.source, args.out.parent, record, flags)
            objects += staged
            print(f"  staged {len(staged)} generated object(s); bindings {len(bindings)}; plan {plan}")
        except Exception as error:  # objcopy refusal surfaces as CalledProcessError
            # llvm-objcopy without Mach-O --globalize-symbol cannot stage the accelerator unit.
            # The unit is ABI-bound but address-free; its .late form is a build product we can reuse.
            fallback = args.accelerator_object or (args.prebuilt_dir / "NativeAdrenoAccelerator.late.o"
                                                   if args.prebuilt_dir else None)
            if not fallback or not Path(fallback).is_file():
                raise
            shutil.copy2(fallback, args.out.parent / Path(fallback).name)
            objects.append(args.out.parent / Path(fallback).name)
            bindings_object = args.out.parent / "obj" / "original-bindings.o"
            if bindings_object.exists():
                objects.append(bindings_object)
            print(f"  accelerator staging unavailable ({error.cmd[0]}); reused {fallback}")
            print("  original-bindings.o is still generated here; only the .late unit is reused")

    # Members the kernel link needs but the manifest does not list: the probe generates them
    # per configuration, and the reference archive carries them alongside the driver.
    for extra in ("ErhaiGpuInputsProbe.o", "ErhaiGpuFirmware.o"):
        candidate = (args.prebuilt_dir or Path()) / extra
        if candidate.is_file() and not any(obj.name == extra for obj in objects):
            shutil.copy2(candidate, args.out.parent / extra)
            objects.append(args.out.parent / extra)
            print(f"  added {extra} from {candidate}")

    # These three symbols are also supplied by objects that are linked next to the archive
    # (libErhaiUsbArmCpu.a carries ArmSmmu4K.o, and NativeAdrenoSha256.o is linked on its own),
    # so the archive's copies must be renamed or the link reports duplicates. The probe build
    # does the same for its support symbols.
    renames = {
        "ArmSmmu4K.kit.o": [("_ArmSmmu4KBuild", "_ErhaiA830ArmSmmu4KBuild"),
                            ("_ArmSmmu4KBuildUpper", "_ErhaiA830ArmSmmu4KBuildUpper")],
        # Same rule as every other isolation rename: prefix, then the original name minus its
        # leading underscore. The vendor archive uses this form, so the names line up.
        "NativeAdrenoSha256.o": [("__ZN18NativeAdrenoSha2564hashEPKhmPh",
                                  "_ErhaiA830_ZN18NativeAdrenoSha2564hashEPKhmPh")],
    }
    objcopy = os.environ.get("ERHAI_LLVM_BIN_OBJCOPY") or "llvm-objcopy"
    for obj in list(objects):
        if obj.name not in renames:
            continue
        flags = [flag for old, new in renames[obj.name] for flag in ("--redefine-sym", f"{old}={new}")]
        # Rewrite in place: the member keeps its name, only the symbols move. The vendor archive does
        # the same, so a member list stays comparable between the two.
        temporary = obj.with_name(obj.name + ".tmp")
        subprocess.run([objcopy, *flags, str(obj), str(temporary)], check=True)
        os.replace(temporary, obj)
        print(f"  isolated {', '.join(old for old, _ in renames[obj.name])} in {obj.name}")

    # The vendor archive keeps its own RPMh copy under an ErhaiA830 prefix, and the kernel image that
    # booted to the desktop carries both that copy (22 symbols) and the tree's plain one. Doing the
    # same here makes this archive self-contained: nothing in it can collide with an RPMh unit linked
    # beside it, and every member that calls RPMh resolves inside the archive. Renaming only the
    # definitions would leave the callers pointing at names that no longer exist, so every member
    # that mentions one of these symbols is rewritten, references included.
    rpmh_member = args.out.parent / "Sm8750Rpmh.platform.o"
    if rpmh_member.is_file() and not args.no_isolate_rpmh:
        nm_tool = objcopy.replace("objcopy", "nm")
        defined = subprocess.run([nm_tool, "--defined-only", str(rpmh_member)],
                                 capture_output=True, text=True)
        if defined.returncode:
            raise SystemExit(f"cannot read {rpmh_member}: {defined.stderr.strip()}")
        rpmh = {}
        for line in defined.stdout.splitlines():
            parts = line.split()
            if len(parts) >= 3 and parts[2].startswith("_Sm8750"):
                rpmh[parts[2]] = "_ErhaiA830" + parts[2][1:]
        if rpmh:
            touched = 0
            for obj in list(objects):
                listing = subprocess.run([nm_tool, str(obj)], capture_output=True, text=True)
                if listing.returncode:
                    continue
                present = {line.split()[-1] for line in listing.stdout.splitlines() if line.split()}
                pairs = [(old, new) for old, new in rpmh.items() if old in present]
                if not pairs:
                    continue
                flags = [flag for old, new in pairs for flag in ("--redefine-sym", f"{old}={new}")]
                temporary = obj.with_name(obj.name + ".tmp")
                subprocess.run([objcopy, *flags, str(obj), str(temporary)], check=True)
                os.replace(temporary, obj)
                touched += 1
            print(f"  isolated {len(rpmh)} RPMh symbol(s) across {touched} member(s)")

    if args.prebuilt_dir:
        replaced = []
        for index, obj in enumerate(objects):
            candidate = args.prebuilt_dir / obj.name
            if candidate.is_file():
                shutil.copy2(candidate, obj)
                replaced.append(obj.name)
        if replaced:
            print(f"  replaced with prebuilt members: {', '.join(sorted(replaced))}")

    ar = ["llvm-ar"] if subprocess.run(["which", "llvm-ar"], capture_output=True).returncode == 0 else ["xcrun", "ar"]
    subprocess.run([*ar, "rcs", str(args.out), *map(str, objects)], check=True)
    print(f"\narchive {args.out}  {args.out.stat().st_size} bytes  {len(objects)} members")
    return 0


if __name__ == "__main__":
    sys.exit(main())
