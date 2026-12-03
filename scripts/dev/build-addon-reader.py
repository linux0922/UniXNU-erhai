#!/usr/bin/env python3
"""Compile the GPU addon reader from `drivers/Adreno830/GpuAddonReader.cpp`.

This is the object that reads `chosen/memory-map/GpuAddon` and hands the addon's physical range to
the driver. It used to be a prebuilt object with no source in the repository; the source is 20 lines
and the only reason it looked missing is that it is compiled against the Kernel framework's C++
headers rather than the kernel's own C headers, which is a different include set from every other
object in this tree.

The include list is taken from a prepared tree, so `./unixnu --prepare` must have run:

    $TREE/.cache/fakeroot/System/Library/Frameworks/Kernel.framework/Versions/A/{Headers,PrivateHeaders}
    $TREE/build/storage-abi/include          IOKit/storage/IOBlockStorageDevice.h
    $TREE/build/corecrypto-2023/include      libkern/crypto/sha2.h -> corecrypto/ccsha2.h

    scripts/dev/build-addon-reader.py --tree <prepared tree> --out work/GpuAddonReader.o

The result is checked for the one symbol the link needs, because an object that compiles but exports
nothing useful fails much later, inside the kernel link.
"""
import argparse
import os
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
DEFAULT_CLANG = "/opt/unixnu-linux/llvm/bin/clang-24"
SYMBOL = "_native_ram_block_gpu_addon"

# The same defines `-mkernel` implies for a kext built against this SDK. Only what this file actually
# needs: it includes IOKit, libkern/c++ and pexpert, and calls gPhysBase/ml_static_ptovirt.
DEFINES = ("KERNEL=1", "KERNEL_PRIVATE=1", "XNU_TARGET_OS_IOS=1", "PRIVATE=1",
           "__APPLE__=1", "__arm64__=1", "__LP64__=1", "ARM64=1")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--tree", type=Path, required=True, help="prepared UniXNU tree")
    parser.add_argument("--out", type=Path, default=REPO / "work/GpuAddonReader.o")
    parser.add_argument("--source", type=Path, default=REPO / "drivers/Adreno830/GpuAddonReader.cpp")
    parser.add_argument("--clang", default=os.environ.get("ERHAI_CLANG", DEFAULT_CLANG))
    args = parser.parse_args()

    framework = args.tree / ".cache/fakeroot/System/Library/Frameworks/Kernel.framework/Versions/A"
    includes = [framework / "PrivateHeaders", framework / "Headers",
                args.tree / "build/storage-abi/include",
                args.tree / "build/corecrypto-2023/include",
                args.tree / ".cache/fakeroot/usr/include",
                args.tree / ".cache/fakeroot/usr/local/include"]
    missing = [str(path) for path in includes if not path.is_dir()]
    if missing:
        raise SystemExit("prepared tree is incomplete, run ./unixnu --prepare first; missing:\n  "
                         + "\n  ".join(missing))

    args.out.parent.mkdir(parents=True, exist_ok=True)
    command = [args.clang, "-O2", "-target", "arm64-apple-ios17.0", "-fapple-kext",
               "-x", "c++", "-c", "-nostdlibinc"]
    for path in includes:
        command += ["-I", str(path)]
    for define in DEFINES:
        command += ["-D", define]
    command += [str(args.source), "-o", str(args.out)]
    subprocess.run(command, check=True)

    header = args.out.read_bytes()[:4]
    if header != b"\xcf\xfa\xed\xfe":
        raise SystemExit(f"{args.out}: expected an arm64 Mach-O object")
    nm = shutil_which("llvm-nm")
    if nm:
        defined = subprocess.check_output([nm, str(args.out)], text=True)
        if SYMBOL not in defined:
            raise SystemExit(f"{args.out}: {SYMBOL} is missing")
    print(f"{args.out}  {args.out.stat().st_size} bytes")


def shutil_which(name):
    from shutil import which
    return which(name)


if __name__ == "__main__":
    sys.exit(main())
