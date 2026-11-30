#!/usr/bin/env python3
"""Link the Erhai USB objects with an existing source-kernel build and companion archive."""

import argparse
import json
from pathlib import Path
import runpy
import shlex
import shutil
import subprocess
import sys
import tempfile


XNU_OBJECTS = Path("build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837")
ARCHIVE = "libErhaiUsbArmCpu.a"
REPLACEMENTS = ("GeniSpi.o", "ArmSmmu4K.o", "ErhaiVolatileData.o", "erhai-policy-index.o")
ROOT_WAIT = "waiting for verified USB root volumes"


def rebuild(original, filelist, stage, transform=None, *, defines=()):
    record_path = original.with_name(original.name + ".json")
    record = json.loads(record_path.read_text().strip().rstrip(","))
    old = Path(record["file"])
    source = stage / old.name
    obj = stage / original.name
    content = old.read_text()
    source.write_text(transform(content) if transform else content)
    command = []
    args = iter(record["arguments"])
    for arg in args:
        if arg == record["file"]:
            command.append(str(source))
        elif arg == "-o":
            next(args)
            command += ["-o", str(obj)]
        elif arg in ("-MJ", "-MF", "-MT", "-MQ"):
            next(args)
        elif arg not in ("-MD", "-MMD", "-MP"):
            command.append(arg)
    command += ["-I", str(old.parent)]
    command += [f"-D{define}" for define in defines]
    result = subprocess.run(command, cwd=record["directory"], capture_output=True, text=True)
    if result.returncode:
        raise ValueError(f"{source.name} compilation failed\n" + result.stderr[-4000:])
    if filelist.count(str(original)) != 1:
        raise ValueError(f"Expected one {original.name} in the XNU link input list")
    filelist[filelist.index(str(original))] = str(obj)


def add_smp(args, objects, filelist, archive, stage):
    fixes = runpy.run_path(str(Path(__file__).with_name("erhai-smp-sources.py")))
    defaults = stage / "smp"
    defaults.mkdir()
    for relative, transform in (
        ("osfmk/DEVELOPMENT/start.o", "reset"),
        ("osfmk/DEVELOPMENT/machine_routines.o", "topology"),
        ("pexpert/DEVELOPMENT/pe_fiq.o", "fiq"),
    ):
        rebuild(objects / relative, filelist, defaults, fixes[transform])
    # Match the early vectors installed by start.o with the handoff after arm_vm_init.
    rebuild(objects / "osfmk/DEVELOPMENT/arm_init.o", filelist, defaults,
            defines=("XNU_EARLY_BOOT_PROGRESS=1",))
    source = defaults / "ArmCpu.cpp"
    source.write_text(fixes["cpu_driver"](args.smp_armcpu.read_text()))
    platform = runpy.run_path(str(args.tree / "scripts/build-arm-platform.py"))
    record_path = objects / "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
    record = json.loads(record_path.read_text().strip().rstrip(","))
    obj = defaults / "ArmCpu.o"
    command = platform["compile_command"](record, source, obj)
    result = subprocess.run(command + ["-I", str(args.smp_armcpu.parent)],
                            cwd=record["directory"], capture_output=True, text=True)
    if result.returncode:
        raise ValueError("ArmCpu SMP compilation failed\n" + result.stderr[-4000:])
    subprocess.run(["llvm-ar", "--format=darwin", "r", archive, obj], check=True)


def stage_smp_progress(tree, objects, archives, stage, *, boot_handoff=False, desktop_banner=None):
    fixes = runpy.run_path(str(Path(__file__).with_name("erhai-smp-sources.py")))
    index, = (i for i, value in enumerate(archives) if value.endswith("/libBootProgress.a"))
    original = Path(archives[index].split(",", 2)[-1])
    archive = stage / original.name
    shutil.copyfile(original, archive)
    directory = tree / "drivers/BootProgress"
    source = stage / "BootProgress.c"
    obj = stage / "BootProgress.o"
    content = fixes["boot_progress"]((directory / source.name).read_text())
    if boot_handoff:
        content += """
/* Keep only explicit handoff markers visible after the runtime console is quiet. */
void erhai_boot_handoff_screen(const char *stage)
{
    uint64_t flags = irq_save();
    if (!busy && !panic_state) {
        busy = 1;
        record_stage(stage);
        if (column) putc_raw('\\n');
        text_raw(stage);
        putc_raw('\\n');
        barrier();
        busy = 0;
    }
    irq_restore(flags);
}

/* One record per trap category keeps demand paging from flooding the screen. */
void erhai_pid1_user_trap(unsigned int kind, unsigned int esr, uint64_t pc, uint64_t detail)
{
    static unsigned int seen;
    static const char *const labels[] = {
        "PID 1: first SVC", "PID 1: first page fault", "PID 1: first other EL0 exception",
        "PID 1: exit",
    };
    uint64_t flags = irq_save();
    if (!busy && !panic_state && kind < 4 &&
        !(__atomic_fetch_or(&seen, 1U << kind, __ATOMIC_RELAXED) & (1U << kind))) {
        busy = 1;
        record_stage(labels[kind]);
        if (column) putc_raw('\\n');
        text_raw(labels[kind]); text_raw(kind == 3 ? " namespace=" : " ESR="); hex_raw(esr);
        text_raw(kind == 3 ? " status=" : " PC="); hex_raw(pc); putc_raw('\\n');
        value_raw(kind == 0 ? "PID 1 syscall" : kind == 3 ? "PID 1 exit code" : "PID 1 FAR", detail);
        barrier();
        busy = 0;
    }
    irq_restore(flags);
}
"""
        before = 'void boot_progress_process_stage(int pid, const char *name, const char *stage) { (void)pid; (void)name; boot_progress_stage(stage); }'
        if content.count(before) != 1:
            raise ValueError("Unexpected process diagnostics entry")
        content = content.replace(before, """void erhai_boot_handoff_screen(const char *);
void boot_progress_process_stage(int pid, const char *name, const char *stage)
{
    (void)name;
    if (pid == 1) erhai_boot_handoff_screen(stage);
    else boot_progress_stage(stage);
}""")
        before_exit = 'void boot_progress_exit(int pid, const char *name, int status, unsigned ns, uint64_t code) { (void)pid; (void)name; (void)status; (void)ns; (void)code; }'
        if content.count(before_exit) != 1:
            raise ValueError("Unexpected process exit diagnostics entry")
        content = content.replace(before_exit, """void erhai_pid1_user_trap(unsigned int, unsigned int, uint64_t, uint64_t);
void boot_progress_exit(int pid, const char *name, int status, unsigned ns, uint64_t code)
{
    (void)name;
    if (pid == 1) erhai_pid1_user_trap(3, ns, (uint32_t)status, code);
}""")
    if desktop_banner:
        original_anchor = """int boot_progress_pulse_anchor(uintptr_t base, uint64_t bytes, unsigned w, unsigned h, unsigned pitch)
{
    (void)base; (void)bytes; (void)w; (void)h; (void)pitch;
    return 0;
}"""
        if content.count(original_anchor) != 1:
            raise ValueError("Unexpected scanout diagnostic anchor")
        content = content.replace(original_anchor, "")
        content += "\n" + desktop_banner.read_text() + """
int boot_progress_pulse_anchor(uintptr_t base, uint64_t bytes, unsigned w, unsigned h, unsigned pitch)
{
    if (!geometry(base, w, h, pitch, 32) || bytes < (uint64_t)pitch * h ||
        w < S9_W + 24 || h < S9_PANEL_ROWS * S9_H + 90 ||
        __atomic_load_n(&s9_scanout, __ATOMIC_ACQUIRE)) return 0;
    s9_stride = pitch / sizeof(uint32_t);
    __atomic_store_n(&s9_scanout, base, __ATOMIC_RELEASE);
    return 1;
}
"""
    source.write_text(content)
    record = json.loads((objects / "osfmk/DEVELOPMENT/startup.o.json").read_text().strip().rstrip(","))
    platform = runpy.run_path(str(tree / "scripts/build-arm-platform.py"))
    command = [value for value in platform["compile_command"](record, source, obj)
               if not value.startswith(("-DXNU_BOOT_PROGRESS=", "-DXNU_EARLY_BOOT_PROGRESS="))]
    command += ["-DXNU_BOOT_PROGRESS=1", "-DXNU_EARLY_BOOT_PROGRESS=1",
                "-ffreestanding", "-fno-builtin", "-fno-stack-protector",
                "-mgeneral-regs-only", "-fno-jump-tables", "-I", str(directory),
                "-I", str(tree / "drivers/DarwinBoot/DarwinBootPkg/Driver")]
    result = subprocess.run(command, cwd=record["directory"], capture_output=True, text=True)
    if result.returncode:
        raise ValueError("Early console compilation failed\n" + result.stderr[-4000:])
    entry_source = stage / "Entry.S"
    entry = stage / "Entry.o"
    entry_source.write_text(fixes["exception_entry"]((directory / entry_source.name).read_text()))
    subprocess.run([command[0], "-target", "arm64-apple-ios17.0", "-c",
                    entry_source, "-o", entry], check=True)
    subprocess.run(["llvm-ar", "--format=darwin", "r", archive, obj, entry], check=True)
    archives[index] = f"-Wl,-force_load,{archive}"


def link(args, stage):
    objects = args.tree / XNU_OBJECTS
    bsd = objects / "bsd/DEVELOPMENT/bsd_init.o"
    record = json.loads(bsd.with_suffix(".o.json").read_text().strip().rstrip(","))
    source = Path(record["file"]).read_text()
    if (source.count(ROOT_WAIT) != 1 or
            source.count("if (!erhai_wait_for_usb_root())") != 1):
        raise ValueError("Expected the verified USB-root BSD init path")
    linked_bsd = stage / "bsd_init.o"
    compile_args = record["arguments"]
    compile_args[compile_args.index(record["file"])] = str(stage / "bsd_init.c")
    compile_args[compile_args.index("-o") + 1] = str(linked_bsd)
    (stage / "bsd_init.c").write_text(source)
    compile_result = subprocess.run(compile_args, cwd=record["directory"], capture_output=True, text=True)
    if compile_result.returncode:
        raise ValueError("BSD init compilation failed\n" + compile_result.stderr[-4000:])

    archive = stage / ARCHIVE
    shutil.copyfile(args.components, archive)
    block = stage / "ErhaiMuxBlock.o"
    subprocess.run(["llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
                    args.usb_objects / "ErhaiMuxProbe.o", block], check=True)
    original_members = subprocess.check_output(["llvm-ar", "t", archive], text=True).splitlines()
    if any(original_members.count(name) != 1 for name in (block.name, *REPLACEMENTS)):
        raise ValueError("The companion archive does not match the expected USB profile")
    subprocess.run(["llvm-ar", "--format=darwin", "r", archive, block,
                    *(args.usb_objects / name for name in REPLACEMENTS)], check=True)

    filelist = (objects / "link.filelist").read_text().splitlines()
    if filelist.count(str(bsd)) != 1:
        raise ValueError("Expected one BSD init object in the XNU link input list")
    filelist[filelist.index(str(bsd))] = str(linked_bsd)
    if args.smp_armcpu:
        add_smp(args, objects, filelist, archive, stage)
    inputs = stage / "link.filelist"
    inputs.write_text("\n".join(filelist) + "\n")
    recipe = objects / "mach.development.bcm2837.link/mach.development.bcm2837"
    link_args = shlex.split(recipe.with_suffix(".bcm2837.linkarguments").read_text())
    archives = shlex.split(recipe.with_suffix(".bcm2837.linkarchives").read_text())
    original = [i for i, value in enumerate(archives) if value.endswith(f"/{ARCHIVE}")]
    if len(original) != 1:
        raise ValueError("Expected one Erhai companion archive in the XNU link recipe")
    archives[original[0]] = f"-Wl,-force_load,{archive}"
    if args.smp_armcpu:
        stage_smp_progress(args.tree, objects, archives, stage)
    if args.display_archive:
        index, = (i for i, value in enumerate(archives)
                  if value.endswith("/libNativeLegacyDisplay.late.a"))
        archives[index] = f"-Wl,-force_load,{args.display_archive}"
    if args.gpu_archive:
        archives.append(f"-Wl,-force_load,{args.gpu_archive}")
    kernel = stage / "source-kernel.macho"
    subprocess.run([compile_args[0], "--target=arm64-apple-ios17.0", f"--ld-path={args.linker}",
                    *link_args, "-Wl,-alias_list,all-alias.exp", "-filelist", inputs,
                    "version.o", "lastkerneldataconst.o", "lastkernelconstructor.o",
                    "-o", kernel, *archives], cwd=objects, check=True)
    subprocess.run([sys.executable, args.tree / "scripts/seal-source-crypto-kernel.py", kernel],
                   cwd=args.tree, check=True)
    symbols = set(subprocess.check_output(["llvm-nm", "--defined-only", "-j", kernel],
                                          text=True).splitlines())
    required = {"_erhai_wait_for_usb_root", "_erhai_os_policy_index", "_erhai_systemos_policy_index"}
    if (not required <= symbols or "_erhai_linux_data_probe" in symbols
            or any("hostWrite4k" in symbol for symbol in symbols)
            or ROOT_WAIT.encode() not in kernel.read_bytes()):
        raise ValueError("Linked kernel does not match the USB-only profile")
    args.output.hardlink_to(kernel)
    print(f"Linked and checked USB-only root: {args.output}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("tree", "usb-objects", "components", "linker", "output"):
        parser.add_argument(f"--{name}", type=lambda value: Path(value).resolve(), required=True)
    parser.add_argument("--smp-armcpu", type=lambda value: Path(value).resolve(),
                        help="prepared Erhai ArmCpu.cpp with ArmCpuSpiGate.h beside it")
    parser.add_argument("--display-archive", type=lambda value: Path(value).resolve(),
                        help="locally audited replacement for the late display archive")
    parser.add_argument("--gpu-archive", type=lambda value: Path(value).resolve(),
                        help="local GPU diagnostic archive")
    args = parser.parse_args()
    if args.output.exists():
        parser.error("output already exists")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    try:
        with tempfile.TemporaryDirectory(prefix=".erhai-link-", dir=args.output.parent) as folder:
            link(args, Path(folder))
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"link-usb-source-kernel: {error}\n")


if __name__ == "__main__":
    main()
