#!/usr/bin/env python3
"""Report what this host can and cannot build. Read-only; changes nothing.

Exit status 0 only when every *required* item is present. Optional items are
reported but do not fail the check, so a kernel-only lane can run on Linux.
"""
import argparse
import os
import shutil
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
HOME = Path.home()

LLVM_CANDIDATES = [
    "/opt/unixnu-linux/llvm/bin",
    "/usr/lib/llvm-24/bin",
    "/usr/lib/llvm-21/bin",
]


def find_llvm():
    for directory in LLVM_CANDIDATES:
        if (Path(directory) / "clang").exists():
            return Path(directory)
    found = shutil.which("clang")
    return Path(found).parent if found else None


def tree_line(name, path, required, note=""):
    path = Path(path)
    ok = path.exists()
    state = "ok" if ok else ("MISSING" if required else "absent")
    detail = note or str(path)
    return (name, state, detail, required and not ok)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--ipsw", type=Path, help="iPadOS 17.7.11 (21H461) IPSW")
    parser.add_argument("--unique-chip-id", default=os.environ.get("UNIXNU_UNIQUE_CHIP_ID", ""))
    args = parser.parse_args()

    llvm = find_llvm()
    tables = []

    tools = [
        ("python", sys.version.split()[0] if sys.version_info >= (3, 10) else "MISSING", sys.executable, sys.version_info < (3, 10)),
        ("git", "ok" if shutil.which("git") else "MISSING", shutil.which("git") or "git", not shutil.which("git")),
        ("llvm", "ok" if llvm else "MISSING", str(llvm) if llvm else "clang not found", llvm is None),
        ("fastboot", "ok" if shutil.which("fastboot") else "absent", shutil.which("fastboot") or "not on PATH", False),
        ("adb", "ok" if shutil.which("adb") else "absent", shutil.which("adb") or "not on PATH", False),
    ]
    tables.append(("toolchain", tools))

    host = [
        tree_line("upstream tree", HOME / "unixnu-pinned/out/erhai/tree", True, "run ./unixnu --prepare"),
        tree_line("base image", HOME / "erhai-ram-recovery-v2", True, "container: UEFI+DTB+ADT+Data+trust"),
        tree_line("A830 archives", HOME / "erhai-a830-s0", True, "libErhaiS9Metal639.a, display archive"),
    ]
    tables.append(("host trees (developer lane)", host))

    inputs = []
    if args.ipsw:
        exists = args.ipsw.exists()
        size = args.ipsw.stat().st_size / 2**30 if exists else 0
        inputs.append(("IPSW", "ok" if exists and size > 4 else "BAD", f"{args.ipsw.name} {size:.1f} GiB", not (exists and size > 4)))
    else:
        inputs.append(("IPSW", "MISSING", "pass --ipsw; Apple does not allow it in git", True))
    inputs.append(("unique-chip-id", "ok" if len(args.unique_chip_id) == 16 else "MISSING",
                   f"{len(args.unique_chip_id)} hex chars" if args.unique_chip_id else "set UNIXNU_UNIQUE_CHIP_ID or --unique-chip-id",
                   len(args.unique_chip_id) != 16))
    macos = sys.platform == "darwin"
    inputs.append(("macOS for the Metal addon", "ok" if macos else "absent",
                   sys.platform, False))
    tables.append(("inputs", inputs))

    failed = False
    for title, rows in tables:
        print(f"\n{title}")
        for name, state, detail, hard_fail in rows:
            print(f"  {state:8} {name:24} {detail}")
            failed = failed or hard_fail

    if failed:
        print("\nRequired items are missing. Report this list and stop; do not substitute inputs.")
        return 1
    print("\nAll required inputs present. Next: docs/BUILD.md, then lane A or B.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
