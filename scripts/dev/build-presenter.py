#!/usr/bin/env python3
"""Rebuild NativeGOPPresenter.late.o with the BAND case and replace it in the display archive."""
import json
import shutil
import subprocess
import sys
from pathlib import Path

WORK = Path("/mnt/f/erhai-gpu/work")
SRC = Path("/mnt/f/erhai-gpu/display-src/NativeGOPPresenter.cpp")
RECORD = Path("/root/unixnu-pinned/out/erhai/tree/build/native-gop-presenter/compile-command.json")
OUT = WORK / "presenter"
OUT.mkdir(parents=True, exist_ok=True)

command = json.loads(RECORD.read_text())
original_source = next(a for a in command if a.endswith("NativeGOPPresenter.cpp"))
command = [str(SRC) if a == original_source else a for a in command]
command += ["-I", "/root/unixnu-pinned/out/erhai/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT"]
out_index = command.index("-o")
command[out_index + 1] = str(OUT / "NativeGOPPresenter.o")
print("compile:", " ".join(command[:6]), "...")
subprocess.run(command, check=True)

late = OUT / "NativeGOPPresenter.late.o"
subprocess.run(["llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
                str(OUT / "NativeGOPPresenter.o"), str(late)], check=True)
# The display probe references this initializer as an external symbol; a static initializer is local in
# the object, so flip N_EXT in the symbol table (llvm-objcopy has no Mach-O --globalize-symbol).
subprocess.run([sys.executable, str(WORK / "globalize-symbol.py"), str(late),
                "__GLOBAL__sub_I_NativeGOPPresenter.cpp"], check=True)

archive_src = Path("/root/erhai-a830-s0/libErhaiPresentDisplay.late.a")
archive = WORK / "display" / "libErhaiPresentDisplay.late.a"
archive.parent.mkdir(parents=True, exist_ok=True)
shutil.copyfile(archive_src, archive)
subprocess.run(["llvm-ar", "--format=darwin", "r", str(archive), str(late)], check=True)

symbols = subprocess.check_output(["llvm-nm", "--defined-only", str(archive)], text=True)
assert "_native_gop_handoff_call" in symbols and "_native_gop_handoff_memory" in symbols
members = subprocess.check_output(["llvm-ar", "t", str(archive)], text=True)
print("archive members:", members.split())
print("presenter.o", (OUT / "NativeGOPPresenter.o").stat().st_size,
      "late.o", late.stat().st_size, "archive", archive.stat().st_size)
print(archive)
