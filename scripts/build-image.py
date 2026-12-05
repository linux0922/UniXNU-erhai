#!/usr/bin/env python3
"""Build a bootable Erhai image from this repository's sources.

Ties the developer-lane pieces together: compile and link the A830 driver and
the display archive into a kernel, prelink it, then replace only the kernel in
a base image that already carries the GPU addon and its owner trust bundle.

Every input is named and hashed before the build starts, so a failure names the
missing piece instead of producing a half-good image.

    python3 scripts/build-image.py \
        --base ~/images/ngp-buttons.img \
        --out out/erhai-repro.img \
        --tree ~/unixnu-pinned/out/erhai/tree \
        --a830-home ~/erhai-a830-s0 \
        --reference work/pagani-a830-reference \
        --display-archive work/display/libErhaiPresentDisplay.late.a
"""
import argparse
import hashlib
import os
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
BUILDER = REPO / "scripts/dev/build-erhai-smp8-s9.sh"
PACKER = REPO / "scripts/dev/pack-kernel.py"


def sha256(path, limit=None):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        remaining = limit or -1
        while True:
            chunk = handle.read(1 << 20 if remaining < 0 else min(1 << 20, remaining))
            if not chunk:
                break
            digest.update(chunk)
            if remaining > 0:
                remaining -= len(chunk)
                if remaining == 0:
                    break
    return digest.hexdigest()



def tree_digest(paths, extra=()):
    """Stable digest of the sources and inputs a build consumed."""
    digest = hashlib.sha256()
    for root in paths:
        root = Path(root)
        for path in sorted(root.rglob("*")):
            if path.is_file():
                digest.update(path.relative_to(root).as_posix().encode())
                digest.update(b"\0")
                digest.update(hashlib.sha256(path.read_bytes()).digest())
    for item in extra:
        digest.update(str(item).encode())
        digest.update(b"\0")
    return digest.hexdigest()


def require(name, path, kind="dir"):
    path = Path(path).expanduser()
    ok = path.exists() and (path.is_dir() if kind == "dir" else path.is_file())
    print(f"  {'ok ' if ok else 'MISS'} {name:22} {path}")
    if not ok:
        raise SystemExit(f"missing {name}: {path}")
    return path


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--base", type=Path,
                        help="image with addon + trust already inside; omit to emit the kernel payload only")
    parser.add_argument("--out", type=Path, required=True,
                        help="image path, or the kernel payload path when --base is omitted")
    parser.add_argument("--tree", type=Path, required=True, help="prepared UniXNU tree (<repo>/unixnu --prepare)")
    parser.add_argument("--a830-home", type=Path, required=True, help="dir with libErhaiS9Metal639.a, inputs/, driver/")
    parser.add_argument("--baseline", type=Path, required=True, help="device tree from scripts/fetch-inputs.py")
    parser.add_argument("--reference", type=Path, required=True, help="pagani-a830-reference checkout")
    parser.add_argument("--display-archive", type=Path, required=True, help="libErhaiPresentDisplay.late.a")
    parser.add_argument("--reader", type=Path, help="GpuAddonReader.o; required by the GPU addon-install profile")
    parser.add_argument("--work", type=Path, default=REPO / "work")
    parser.add_argument("--driver-source", type=Path, default=REPO / "drivers/Adreno830")
    parser.add_argument("--standard-permissions", action="store_true",
                        help="require a kernel without the experimental sandbox grants")
    parser.add_argument("--flags",
                        default="--auto-s9 --s9-readback --gpu-addon-install --early-touch --erhai-buttons "
                             "--s9-register-before-launchd",
                        help="driver-build flags; the default is the desktop profile. "
                             "--auto-s9 --s9-readback is the diagnostic profile and does NOT install the GPU addon")
    args = parser.parse_args()
    if args.standard_permissions and "--standard-gpu-permissions" not in args.flags.split():
        args.flags += " --standard-gpu-permissions"

    print("inputs")
    # The base image is a source of parts, not a source of code: the kernel is compiled here either
    # way. Without it the build stops after the kernel and hands the payload to `tools/build
    # container`, which can assemble a complete image around it from the repository's skeleton.
    base = require("base image", args.base, "file") if args.base else None
    if base is None:
        print("  skip  base image          no --base: emitting the kernel payload only")
    tree = require("unixnu tree", args.tree)
    a830 = require("A830 archive home", args.a830_home)
    baseline = require("baseline device tree", args.baseline)
    reference = require("A830 reference", args.reference)
    if not (baseline / "scripts/link-usb-source-kernel.py").exists():
        raise SystemExit(f"baseline tree has no linker: {baseline}")
    display = require("display archive", args.display_archive, "file")
    reader = None
    if "--gpu-addon-install" in args.flags:
        if args.reader:
            reader = require("addon reader object", args.reader, "file")
        else:
            # The source is in drivers/Adreno830; this object used to be an input because it builds
            # against the Kernel framework's C++ headers instead of the kernel's C headers.
            reader = args.work / "GpuAddonReader.o"
            built = subprocess.run([sys.executable, str(REPO / "scripts/dev/build-addon-reader.py"),
                                    "--tree", str(tree), "--out", str(reader)])
            if built.returncode:
                raise SystemExit("could not build GpuAddonReader.o from drivers/Adreno830")
            print(f"  ok  {'addon reader':22} {reader}")
    driver = require("driver source", args.driver_source)
    archive = a830 / "libErhaiS9Metal639.a"
    require("A830 object archive", archive, "file")
    if not (tree / "scripts").exists():
        raise SystemExit("prepared tree looks incomplete: run ./unixnu --prepare first")
    print(f"  base    sha256 {sha256(base)}" if base else "  base    none (payload only)")
    source_digest = tree_digest([driver, REPO / "scripts/dev", REPO / "baseline"],
                                extra=[sha256(base) if base else "no-base", sha256(display), args.flags])
    print(f"  sources sha256 {source_digest}")
    print(f"  display sha256 {sha256(display)}")

    args.work.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ)
    env.update({
        # Python randomises string hashing per process; set/dict iteration order then changes
        # generated file order (alias lists, file lists) and the linked bytes with it.
        "PYTHONHASHSEED": "0",
        "ERHAI_WORK": str(args.work),
        "ERHAI_TREE": str(tree),
        "ERHAI_BASELINE": str(baseline),
        "ERHAI_A830_HOME": str(a830),
        "ERHAI_A830_SOURCE": str(driver),
        "ERHAI_A830_REFERENCE": str(reference),
        "ERHAI_DISPLAY_ARCHIVE": str(display),
    })

    print("\nbuild")
    command = ["bash", str(BUILDER), *args.flags.split()]
    if reader is not None:
        command += ["--gpu-addon-reader", str(reader)]
    log = subprocess.run(command, env=env,
                         text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    tail = "\n".join(log.stdout.strip().splitlines()[-6:])
    print(tail)
    if log.returncode:
        print(log.stdout[-4000:])
        raise SystemExit("driver build failed")

    candidate = log.stdout.strip().splitlines()[0].strip()
    if not Path(candidate).is_dir():
        raise SystemExit(f"cannot find the build directory in the driver output: {candidate!r}")
    compressed = Path(candidate) / "kernel.compressed"
    if not compressed.exists():
        raise SystemExit(f"no kernel.compressed in {candidate}")

    args.out.parent.mkdir(parents=True, exist_ok=True)
    if base is None:
        payload = args.out
        payload.write_bytes(compressed.read_bytes())
        print("\nresult")
        print(f"  payload  {payload}  {payload.stat().st_size} bytes")
        print(f"  sha256   {sha256(payload)}")
        print(f"  kernel   {sha256(compressed)}")
        print(f"  inputs   {source_digest}")
        print("\nNext: tools/build container --skeleton baseline/container/fat16-140m.bin.gz \\")
        print("          --kernel <payload> --adt <adt> --trust <trust> --data <data> \\")
        print("          --addon <addon> --toml <unixnu.toml> --fd <firmware volume> --dtb <erhai-splash.dtb>")
        return 0

    print("\npackage")
    pack = subprocess.run([sys.executable, str(PACKER), "--base", str(base),
                           "--kernel", str(compressed), "--output", str(args.out)],
                          text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    print(pack.stdout.strip()[-600:])
    if pack.returncode:
        raise SystemExit("packaging failed")

    print("\nresult")
    print(f"  image    {args.out}  {args.out.stat().st_size} bytes")
    print(f"  sha256   {sha256(args.out)}")
    print(f"  kernel   {sha256(compressed)}")
    print(f"  inputs   {source_digest}")
    print("\nNext: fastboot getvar product must print erhai, then fastboot boot the image.")
    print("Check the lines listed in docs/STATUS.md before calling the session a success.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
