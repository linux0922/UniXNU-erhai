"""Relink the validated read-only local root profile with the SMP GPU probe."""

import argparse
import contextlib
import ast
import json
import os
from pathlib import Path
import runpy
import shlex
import shutil
import subprocess
import sys
import tempfile


def build_early_touch(baseline, original, stage):
    tree = baseline / "storage-build"
    driver = tree / "drivers/PaganiUsb"
    touch = stage / "early-touch"
    touch.mkdir()
    header = driver / "ErhaiTouchDma.inc"
    source = header.read_text()
    gate = "&native_legacy_frame_count && native_legacy_frame_count >= 12 &&\n            "
    if source.count(gate) != 1:
        raise ValueError("Expected one touch frame gate")
    (touch / header.name).write_text(source.replace(gate, ""))
    cpp = touch / "ErhaiMuxProbe.cpp"
    shutil.copyfile(driver / cpp.name, cpp)
    recipe = (driver / "scripts/build-pagani-usb.py").read_text()
    prefix = "'-I', str(tree / 'build/storage-abi/include')] + "
    define_line, = (line for line in recipe.splitlines() if prefix in line)
    defines = ast.literal_eval(define_line.split(prefix, 1)[1])
    build = runpy.run_path(str(tree / "drivers/PaganiBattery/scripts/build-pagani-battery.py"))
    record = build["load_record"](tree, build["CXX_RECORD"])
    include = (driver, original.parent, tree / ".cache/xnu-work/osfmk",
               tree / "kits/Sm8750Platform", tree / "drivers/Adreno830/platform/sm8750",
               tree / ".cache/xnu-work/bsd", tree / "build/storage-abi/include")
    flags = [*shlex.split(os.environ.get("ERHAI_REPRO_FLAGS", ""))]
    flags += [flag for path in include for flag in ("-I", str(path))]
    flags += ["-mgeneral-regs-only", *build["WARNINGS"], "-Wno-missing-field-initializers", *defines]
    return build["compile_one"](record, cpp, touch / "ErhaiMuxProbe.o", flags)


def build_button_hid(tree, original_archive, stage):
    recipe = tree / "build/native-hid-input"
    command = json.loads((recipe / "compile-command.json").read_text())
    baseline = original_archive.parent / "NativeHidInput.cpp"
    source = baseline.read_text()
    project = Path(__file__).resolve().parent
    out = stage / "buttons"
    out.mkdir()
    edits = (
        ('#include "OriginalHidDeviceABI.h"', '#include "OriginalHidDeviceABI.h"\n#include "ErhaiButtons.inc"'),
        ('0x85,0x02,0x05,0x0c,0x09,0x40,0x15,0x00,0x25,0x01,\n'
         '    0x75,0x01,0x95,0x01,0x81,0x02,\n    0x75,0x07,0x95,0x01,0x81,0x03,0xc0',
         '0x85,0x02,0x05,0x0c,0x09,0x40,0x09,0x30,0x09,0xe9,0x09,0xea,0x15,0x00,0x25,0x01,\n'
         '    0x75,0x01,0x95,0x04,0x81,0x02,\n    0x75,0x04,0x95,0x01,0x81,0x03,0xc0'),
        ('    static void tick(OSObject *owner,IOTimerEventSource *source) {',
         '#include "ErhaiButtonDevice.inc"\n    static void tick(OSObject *owner,IOTimerEventSource *source) {'),
        ('        unsigned char report[]={2,static_cast<unsigned char>(self->down?0:1)};\n'
         '        IOBufferMemoryDescriptor *buffer=IOBufferMemoryDescriptor::withBytes(report,sizeof(report),kIODirectionNone);\n'
         '        IOReturn result=buffer?self->handleReport(buffer,0,0):kIOReturnNoMemory;\n'
         '        OSSafeReleaseNULL(buffer);',
         '        IOReturn result=self->sendConsumerReport(self->buttonMask,!self->down);'),
        ('void enableCombinedTouch() {touchEnabled=true;}',
         'void enableCombinedTouch() {touchEnabled=true;buttonOwner=true;}'),
        ('        timer->setTimeoutMS(1000);return true;',
         '        startButtons();\n        timer->setTimeoutMS(1000);return true;'),
        ('    void stop(IOService *provider) override {',
         '    void stop(IOService *provider) override {\n        stopButtons();'),
    )
    for old, new in edits:
        if source.count(old) != 1:
            raise ValueError(f"Unexpected baseline HID source for {old!r}")
        source = source.replace(old, new, 1)
    cpp = out / baseline.name
    cpp.write_text(source)
    obj = out / "NativeHidInput.late.o"
    command[next(i for i, item in enumerate(command) if item.endswith("/NativeHidInput.cpp"))] = str(cpp)
    command[command.index("-o") + 1] = str(obj)
    command.extend(("-I", str(project), "-I",
                    str(tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT")))
    subprocess.run(command, check=True)
    subprocess.run(["llvm-objcopy", "--remove-section=__DATA,__mod_init_func", str(obj)], check=True)
    subprocess.run([sys.executable, str(project / "globalize-symbol.py"), str(obj),
                    "__GLOBAL__sub_I_NativeHidInput.cpp"], check=True)
    return obj


def trace_usb_core(baseline, original, archive, stage, reuse_core_id, post_dma):
    tree = baseline / "storage-build"
    driver = tree / "drivers/PaganiUsb"
    usb = stage / "usb-core"
    usb.mkdir()
    source = (driver / "UsbHardware.h").read_text()
    start = source.index("inline bool core(const Io &io) {")
    end = source.index("\n}", start)
    core = source[start:end]
    marks = (
        ("    const uint32_t id =", "1 read core ID"),
        ("    io.bits(Core, 0x110, 1u << 11, 1u << 11);", "2 assert core reset"),
        ("    io.delay(100000);", "3 settle core reset"),
        ("    io.bits(Core, 0x110, 1u << 11 | 3u << 12, 2u << 12);", "4 release reset and select device"),
        ("    io.bits(Core, 0x704, 1u << 31, 0);", "5 stop device"),
        ("    io.wr(Core, 0x704, io.rd(Core, 0x704) | 1u << 30);", "6 request device reset"),
        ("    if (!io.wait(Core, 0x704, 1u << 30, 0))", "7 wait for device reset"),
        ("    io.bits(Core, 0x200,", "8 set USB2 PHY state"),
        ("    io.bits(Core, 0x2c0,", "9 set USB3 PHY state"),
        ("    vbus(io, false);", "10 clear cable state"),
        ("    return true;", "11 core ready"),
    )
    for anchor, label in marks:
        if core.count(anchor) != 1:
            raise ValueError(f"Unexpected USB controller sequence: {anchor}")
        core = core.replace(anchor, f'    erhai_usb_core_screen("USB core {label}");\n' + anchor)
    if reuse_core_id:
        core = core.replace("core(const Io &io)", "core(const Io &io, uint32_t &core_id)")
        id_read = "    const uint32_t id = io.rd(Core, 0x120) & 0xffff0000u;"
        if core.count(id_read) != 1:
            raise ValueError("Unexpected USB core ID read")
        core = core.replace(id_read, "    core_id = io.rd(Core, 0x120);\n"
                            "    const uint32_t id = core_id & 0xffff0000u;")
    core = 'extern "C" void erhai_usb_core_screen(const char *);\n' + core
    (usb / "UsbHardware.h").write_text(source[:start] + core + source[end:])
    cpp = usb / "PaganiUsb.cpp"
    driver_source = (driver / cpp.name).read_text()
    if reuse_core_id:
        second_read = """    if (!core(io)) { stage(-6); return false; }
    pagani_usb_status[2] = io.rd(Core,0x120);"""
        if driver_source.count(second_read) != 1:
            raise ValueError("Unexpected USB core status read")
        driver_source = driver_source.replace(second_read, """    uint32_t core_id = 0;
    if (!core(io, core_id)) { stage(-6); return false; }
    pagani_usb_status[2] = core_id;
    erhai_usb_core_screen("USB core done; entering DMA setup");""")
        transition = "    stage(8); hold.begin();"
        if driver_source.count(transition) != 1:
            raise ValueError("Unexpected USB DMA transition")
        driver_source = driver_source.replace(transition, """    stage(8);
    erhai_usb_core_screen("USB DMA 1 stage 8 reported");
    hold.begin();
    erhai_usb_core_screen("USB DMA 2 log hold complete");""")
        dma_start = driver_source.index("unsigned dma() {")
        dma_end = driver_source.index("\n}", dma_start)
        dma = driver_source[dma_start:dma_end]
        for anchor, label in (
            ("    if (!smmu.open(", "3 map SMMU window"),
            ("    AppsSmmuLock lock;", "4 acquire SMMU lock"),
            ("    const SmmuPlan p =", "5 read stream routing"),
            ("    tableMemory = IOBufferMemoryDescriptor::withOptions(", "6 allocate DMA table"),
            ("    if (tableMemory->prepare()", "7 prepare DMA table"),
            ("    auto table = ", "8 build and clean DMA table"),
            ("    if (!smmuDetachUsb(", "9 detach prior USB stream"),
            ("    smmu.write(0x1800", "10 configure context bank"),
            ("    unsigned n = 0;", "11 wait for TLB sync"),
            ("    smmu.write(cb + 0x58", "12 enable context and stream"),
            ("    return (smmu.read(cb)", "13 verify DMA routing"),
        ):
            if dma.count(anchor) != 1:
                raise ValueError(f"Unexpected USB DMA operation: {anchor}")
            dma = dma.replace(anchor, f'    erhai_usb_core_screen("USB DMA {label}");\n' + anchor)
        driver_source = driver_source[:dma_start] + dma + driver_source[dma_end:]
        ready = "    stage(9,pagani_usb_status[2]); return true;"
        if driver_source.count(ready) != 1:
            raise ValueError("Unexpected USB DMA completion")
        driver_source = driver_source.replace(ready, """    erhai_usb_core_screen("USB DMA 14 routing ready");
    stage(9,pagani_usb_status[2]); return true;""")
    if post_dma:
        transition = "    stage(10); hold.begin();"
        if driver_source.count(transition) != 1:
            raise ValueError("Unexpected transition to AppleUSBXDCI")
        driver_source = driver_source.replace(transition, """    erhai_usb_core_screen("USB DMA ready; pause 30s");
    IOSleep(30000);
    erhai_usb_core_screen("USB XDCI 1 report stage 10");
    stage(10);
    erhai_usb_core_screen("USB XDCI 2 log hold");
    hold.begin();""")
        for anchor, label in (
            ("    const OSReturn loaded = OSKextLoadKextWithIdentifier(", "3 load driver"),
            ("    void *handle = OSMetaClass::preModLoad(", "4 begin class registration"),
            ("    pagani_usb_static_init();", "5 initialize controller class"),
            ("    if (OSMetaClass::postModLoad(handle))", "6 finish class registration"),
            ("    PaganiUsbXdci *controller = publish();", "7 publish controller"),
            ("    controller->cableConnect();", "8 connect device bus"),
            ("    erhai_mux_probe_start();", "9 start USBMux listener"),
        ):
            if driver_source.count(anchor) != 1:
                raise ValueError(f"Unexpected USB controller transition: {anchor}")
            driver_source = driver_source.replace(
                anchor, f'    erhai_usb_core_screen("USB XDCI {label}");\n' + anchor)
        for anchor, label in (
            ("        const IOReturn result = AppleUSBXDCI::goOnBus(online);", "goOnBus enter"),
            ("        pagani_usb_status[9] = uint32_t(result);", "goOnBus returned"),
            ("        paganiusb::vbus(io,true); pagani_usb_status[5]", "powerOn enter"),
            ("        paganiusb::vbus(io,false); pagani_usb_status[6]", "powerOff enter"),
            ("        const IOReturn result = AppleUSBXDCI::controllerReset();", "controllerReset enter"),
            ("        pagani_usb_status[7] = uint32_t(result);", "controllerReset returned"),
        ):
            if driver_source.count(anchor) != 1:
                raise ValueError(f"Unexpected USB cable callback: {anchor}")
            driver_source = driver_source.replace(
                anchor, f'        erhai_usb_cable_progress("{label}");\n' + anchor)
        cable = "    controller->cableConnect();"
        if driver_source.count(cable) != 1:
            raise ValueError("Unexpected XDCI cable notification")
        driver_source = driver_source.replace(cable, """    usb_cable_trace = true;
    controller->cableConnect();
    usb_cable_trace = false;
    erhai_usb_core_screen("USB XDCI cableConnect returned");""")
        owner = "class PaganiUsbXdci : public AppleUSBXDCI {"
        if driver_source.count(owner) != 1:
            raise ValueError("Unexpected XDCI controller class")
        driver_source = driver_source.replace(owner, """static bool usb_cable_trace;
static void erhai_usb_cable_progress(const char *label) {
    if (usb_cable_trace && !ml_at_interrupt_context()) {
        char line[48];
        snprintf(line, sizeof line, "USB XDCI %s", label);
        paganiusb::erhai_usb_core_screen(line);
    }
}

""" + owner)
    cpp.write_text(driver_source)
    build = runpy.run_path(str(tree / "drivers/PaganiBattery/scripts/build-pagani-battery.py"))
    record = build["load_record"](tree, build["CXX_RECORD"])
    include = (driver, original.parent, tree / ".cache/xnu-work/osfmk",
               tree / "kits/Sm8750Platform", tree / "drivers/Adreno830/platform/sm8750")
    flags = [*shlex.split(os.environ.get("ERHAI_REPRO_FLAGS", ""))]
    flags += [flag for path in include for flag in ("-I", str(path))]
    flags += ["-mgeneral-regs-only", *build["WARNINGS"], "-Wno-missing-field-initializers"]
    obj = build["compile_one"](record, cpp, usb / "PaganiUsb.o", flags)
    late = usb / "PaganiUsb.late.o"
    subprocess.run(["llvm-objcopy", "--remove-section=__DATA,__mod_init_func", obj, late], check=True)
    if build["text"](obj) != build["text"](late):
        raise ValueError("USB late registration changed code")
    subprocess.run(["llvm-ar", "--format=darwin", "r", archive, late], check=True)
    if subprocess.check_output(["llvm-ar", "t", original]) != subprocess.check_output(["llvm-ar", "t", archive]):
        raise ValueError("USB trace changed the archive member list")


def local_root_bsd_init(source):
    usb_root = '''\textern bool erhai_wait_for_usb_root(void);
\tboot_progress_stage("waiting for verified USB root volumes");
\tif (!erhai_wait_for_usb_root()) {
\t\tpanic("verified USB OS/SystemOS media did not become ready");
\t}
'''
    local_root = '''\textern bool erhai_start_local_root(void);
\tboot_progress_stage("starting read-only local iPadOS volumes");
\tif (!erhai_start_local_root()) {
\t\tpanic("verified local OS/SystemOS media did not become ready");
\t}

\t/* The local volumes already own their read-only backend. USB is diagnostics only. */
\textern void erhai_usb_start(void);
\terhai_usb_start();
'''
    if source.count(usb_root) != 1:
        raise ValueError("Expected one verified USB root block in the prepared BSD init source")
    return source.replace(usb_root, local_root)


def prepared_link_command(args, objects, archive_name):
    """Recreate the local-UFS link from the prepared XNU build records."""
    name = "mach.development.bcm2837"
    link_dir = objects / f"{name}.link"
    arguments = shlex.split((link_dir / f"{name}.linkarguments").read_text())
    archives = shlex.split((link_dir / f"{name}.linkarchives").read_text())
    record = objects / "bsd/DEVELOPMENT/bsd_init.o.json"
    compiler = json.loads(record.read_text().strip().rstrip(","))["arguments"][0]
    linker = Path(os.environ.get("ERHAI_XNU_LD",
                                "/opt/unixnu-linux/CommandLineTools/usr/bin/ld"))
    if not linker.is_file():
        raise ValueError(f"Mach-O linker missing: {linker}; set ERHAI_XNU_LD to its path")

    force_load = "-Wl,-force_load,"
    desktop_records = (objects / ".erhai-link-records").is_file()
    prepared_archives = []
    usb_count = 0
    for value in archives:
        if value.endswith("/" + archive_name):
            usb_count += 1
            path = args.usb_companion or args.baseline / "storage-build/build/pagani-usb" / archive_name
            prepared_archives.append(force_load + str(path))
        elif desktop_records and value.endswith("/libArmCpu.a"):
            # The freshly built USB companion supplies the SMP ArmCpu object.
            continue
        elif value.startswith(force_load):
            prepared_archives.append(force_load + str(args.tree / value[len(force_load):]))
        elif value.startswith("-L"):
            prepared_archives.append("-L" + str(args.tree / value[2:]))
        elif value.endswith(".a"):
            prepared_archives.append(str(args.tree / value))
        else:
            prepared_archives.append(value)
    if usb_count == 0 and args.usb_companion and desktop_records:
        prepared_archives.extend((force_load + str(args.usb_companion),
                                  force_load + str(args.display_archive)))
    elif usb_count != 1:
        raise ValueError("Expected one Erhai USB archive in the prepared XNU recipe")

    return [compiler, "--target=arm64-apple-ios17.0", f"--ld-path={linker}", *arguments,
            "-Wl,-alias_list,all-alias.exp", "-filelist", str(objects / "link.filelist"),
            "version.o", "lastkerneldataconst.o", str(args.baseline / "NativeUfs.o"),
            str(args.baseline / "NativeAdrenoSha256.o"), "lastkernelconstructor.o",
            "-o", str(args.baseline / "source-kernel.macho"),
            *prepared_archives, str(args.baseline / "libErhaiExt4.a")]


def supply_storage_libraries(command, objects, baseline, stage):
    """Build local-root helper objects when a reference build does not supply them."""
    compat = Path(__file__).resolve().with_name("ext4-compat")
    repo = compat.parents[2]
    compiler = [command[0], "--target=arm64-apple-ios17.0", "-ffreestanding", "-nostdlibinc",
                "-O2", "-fno-builtin", "-mgeneral-regs-only", "-I", str(compat)]
    for index, value in enumerate(command):
        name = Path(value).name
        if name not in {"NativeAdrenoSha256.o", "libErhaiExt4.a"} or (objects / value).is_file():
            continue
        output = stage / name
        if name == "NativeAdrenoSha256.o":
            source = repo / "drivers/Adreno830/NativeAdrenoSha256.cpp"
            subprocess.run([*compiler, "-fstack-protector-strong", "-c", source, "-o", output],
                           cwd=objects, check=True)
        else:
            lwext4 = Path(os.environ.get("ERHAI_LWEXT4_SOURCE") or baseline.parent / "lwext4").resolve()
            if not (lwext4 / "src/ext4.c").is_file():
                raise ValueError(f"lwext4 sources missing at {lwext4}; run tools/build inputs "
                                 "or set ERHAI_LWEXT4_SOURCE to the pinned checkout")
            flags = ["-I", str(lwext4 / "include"), "-fno-stack-protector",
                     "-Dstrcpy=erhai_ext4_strcpy", "-DCONFIG_USE_DEFAULT_CFG=1",
                     "-DCONFIG_HAVE_OWN_ERRNO=1", "-DCONFIG_DEBUG_PRINTF=0",
                     "-DCONFIG_DEBUG_ASSERT=0", "-DCONFIG_UNALIGNED_ACCESS=1",
                     "-DCONFIG_USE_USER_MALLOC=1", "-DCONFIG_JOURNALING_ENABLE=0"]
            units = ("ext4", "ext4_balloc", "ext4_bcache", "ext4_bitmap", "ext4_block_group",
                     "ext4_blockdev", "ext4_crc32", "ext4_debug", "ext4_dir", "ext4_dir_idx",
                     "ext4_extent", "ext4_fs", "ext4_hash", "ext4_ialloc", "ext4_inode",
                     "ext4_journal", "ext4_super", "ext4_trans", "ext4_xattr")
            members = []
            for unit in units:
                member = stage / f"{unit}.o"
                subprocess.run([*compiler, *flags, "-c", lwext4 / "src" / f"{unit}.c", "-o", member],
                               cwd=objects, check=True)
                members.append(member)
            subprocess.run(["llvm-ar", "--format=darwin", "rcs", output, *members], check=True)
        command[index] = str(output)
        print(f"Built {name} from source")


def link(args, stage):
    baseline = Path(os.environ.get("ERHAI_BASELINE") or (Path(__file__).parent / "erhai-public-baseline"))
    scripts = baseline / "scripts"
    common = runpy.run_path(str(scripts / "link-usb-source-kernel.py"))
    objects = args.tree / common["XNU_OBJECTS"]
    archive_name = common["ARCHIVE"]
    recipe = args.baseline / "link-command.json"
    if recipe.is_file() and not args.usb_companion:
        command = json.loads(recipe.read_text())
    else:
        command = prepared_link_command(args, objects, archive_name)
        print("Using the link arguments and object list from the prepared XNU tree")
    original_list = Path(command[command.index("-filelist") + 1])
    filelist = original_list.read_text().splitlines()
    if args.standard_gpu_permissions:
        def restore_iokit_checks(source):
            begin = source.index("/*\n * The native GPU driver names, by the property NativeSandboxGrantProcess")
            end = source.index("kern_return_t\nis_io_service_open_extended(", begin)
            source = source[:begin] + source[end:]
            source = source.replace("!native_sandbox_grant(service) && mac_iokit_check_open_service",
                                    "mac_iokit_check_open_service", 1)
            source = source.replace(
                "\t\t\t/* The service's grant (native_sandbox_grant) stands in for the sandbox's verdict on the render server's open. */\n", "", 1)
            source = source.replace("else if (!native_sandbox_grant(service)\n\t\t\t    && 0 !=",
                                    "else if (0 !=", 1)
            source = source.replace("\t\t\t    && !native_sandbox_grant(service)\n", "", 1)
            if "native_sandbox_grant" in source or "NativeSandboxGrant" in source:
                raise ValueError("unexpected IOKit permission overrides")
            return source

        permission_stage = stage / "iokit-permissions"
        permission_stage.mkdir()
        common["rebuild"](objects / "iokit/DEVELOPMENT/IOUserClient.cpo", filelist,
                          permission_stage, restore_iokit_checks)
    if args.xnu_grant_source:
        # The Erhai tree carries the single-process form of the native DriverKit grant: it compares the whole
        # NativeSandboxGrantProcess property, which the A830 driver publishes as a comma-separated list, so no
        # process ever matched and every backboardd open fell through to the sandbox (kIOReturnNotPermitted).
        # Replace that one function with the list-and-grant-all form and rebuild the same XNU object.
        grant_stage = stage / "iokit-grant"
        grant_stage.mkdir()
        grant_source = args.xnu_grant_source.read_text()
        if grant_source.count('NativeSandboxGrantProcess') < 2 or 'NativeSandboxGrantAll' not in grant_source:
            raise ValueError("the grant source is not the list-and-grant-all form")
        common["rebuild"](objects / "iokit/DEVELOPMENT/IOUserClient.cpo", filelist,
                          grant_stage, lambda _original: grant_source)
    if args.gpu_addon_install:
        addon_xnu = stage / "addon-xnu"
        addon_xnu.mkdir()
        paths = ("bsd/kern/kern_exec.c", "bsd/miscfs/bindfs/bind_vfsops.c")
        for relative in paths:
            target = addon_xnu / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(args.tree / ".cache/xnu-work" / relative, target)
        subprocess.run(["git", "apply", str(Path(__file__).with_name(
            "erhai-gpu-addon-install.patch").resolve())], cwd=addon_xnu, check=True)
        bindfs_source = (addon_xnu / paths[1]).read_text()
        common["rebuild"](objects / "bsd/DEVELOPMENT/bind_vfsops.o",
                          filelist, addon_xnu, lambda _original: bindfs_source)
    bsd = args.baseline / "bsd_init.o"
    record = objects / "bsd/DEVELOPMENT/bsd_init.o"
    matching_bsd = [index for index, entry in enumerate(filelist) if entry in {str(bsd), str(record)}]
    if len(matching_bsd) != 1:
        raise ValueError("Expected one BSD init entry in the reference link recipe")
    filelist[matching_bsd[0]] = str(record)
    if args.wait_for_smp or args.boot_handoff:
        def wait_before_local_root(source):
            source = local_root_bsd_init(source)
            marker = '\tboot_progress_stage("starting read-only local iPadOS volumes");'
            if source.count(marker) != 1:
                raise ValueError("Unexpected local root entry")
            wait = '''\tunsigned int erhai_cpus = 1;
\textern volatile unsigned int armcpu_smp_running;
\tPE_parse_boot_argn("cpus", &erhai_cpus, sizeof(erhai_cpus));
\tif (erhai_cpus == 8) {
\t\tboot_progress_stage("SMP before UFS: waiting for seven secondary CPUs");
\t\tfor (unsigned int tries = 0; tries < 50; ++tries) {
\t\t\tif (__atomic_load_n(&armcpu_smp_running, __ATOMIC_ACQUIRE) >= 7) {
\t\t\t\tbreak;
\t\t\t}
\t\t\tIOSleep(20);
\t\t}
\t\tif (__atomic_load_n(&armcpu_smp_running, __ATOMIC_ACQUIRE) >= 7) {
\t\t\tboot_progress_stage("SMP before UFS: seven secondary CPUs online");
\t\t} else {
\t\t\tboot_progress_stage("SMP before UFS: timed out");
\t\t}
\t}
'''
            if args.wait_for_smp:
                source = source.replace(marker, wait + marker)
            if args.boot_handoff:
                for anchor, label in (
                    ("\terhai_usb_start();\n", "BSD: enter USB start"),
                    ("\t/* Mount the root file system. */", "BSD: USB start returned"),
                    ('\t\tboot_progress_stage("vfs_mountroot enter");', "BSD: enter vfs_mountroot"),
                    ("\tIOSecureBSDRoot(rootdevice);", "BSD: enter root authentication"),
                    ("\tmountlist.tqh_first->mnt_flag |= MNT_ROOTFS;", "BSD: root authentication returned"),
                    ("\tload_init_program(p);", "BSD: launch PID 1"),
                ):
                    if source.count("\n" + anchor) != 1:
                        raise ValueError(f"Unexpected BSD checkpoint anchor: {anchor}")
                    indent = anchor[:len(anchor) - len(anchor.lstrip())]
                    source = source.replace(
                        "\n" + anchor, "\n" + indent + f'erhai_boot_handoff_screen("{label}");\n' + anchor)
                source = "extern void erhai_boot_handoff_screen(const char *);\n" + source
                source = source.replace("\n\tload_init_program(p);",
                    '\n\tload_init_program(p);\n\terhai_boot_handoff_screen("BSD: load_init_program returned");')
            if args.auto_s9:
                if args.s9_register_before_launchd:
                    anchor = "\n\tload_init_program(p);"
                    if source.count(anchor) != 1:
                        raise ValueError("Expected one PID 1 launch point for S9 registration")
                    source = source.replace(anchor, """
\t/* Register before the render server's first Metal device enumeration. */
\textern void erhai_gpu_inputs_probe(char *, unsigned int);
\textern volatile unsigned int armcpu_smp_running, armcpu_smp_timer_mask, armcpu_smp_ipi_mask;
\tunsigned int s9_cpus = 1;
\tPE_parse_boot_argn("cpus", &s9_cpus, sizeof(s9_cpus));
\tfor (unsigned int tries = 0; s9_cpus == 8 && tries < 50; ++tries) {
\t\tunsigned int secondary = __atomic_load_n(&armcpu_smp_running, __ATOMIC_RELAXED);
\t\tunsigned int timers = __atomic_load_n(&armcpu_smp_timer_mask, __ATOMIC_RELAXED);
\t\tunsigned int ipis = __atomic_load_n(&armcpu_smp_ipi_mask, __ATOMIC_RELAXED);
\t\tif (secondary == 7 && (timers & ipis & 0xff) == 0xff) {
\t\t\tchar gpu_status[384];
\t\t\terhai_boot_handoff_screen("S9: registering GPU before PID 1");
\t\t\terhai_gpu_inputs_probe(gpu_status, sizeof(gpu_status));
\t\t\terhai_boot_handoff_screen(gpu_status);
\t\t\tbreak;
\t\t}
\t\tIOSleep(20);
\t}
""" + anchor)
                if args.defer_usb:
                    usb_call = "\terhai_usb_start();"
                    if source.count(usb_call) != 2:
                        raise ValueError("Expected early and BSD USB start calls")
                    source = source.replace(usb_call, '\terhai_boot_handoff_screen("BSD: USB startup deferred");')
                anchor = '\n\terhai_boot_handoff_screen("BSD: load_init_program returned");'
                if source.count(anchor) != 1:
                    raise ValueError("Unexpected S9 worker launch point")
                source = source.replace(anchor, anchor + """
\tthread_t s9_thread = THREAD_NULL;
\tif (kernel_thread_start(erhai_s9_desktop_worker, NULL, &s9_thread) == KERN_SUCCESS) {
\t\tthread_deallocate(s9_thread);
\t} else {
\t\terhai_boot_handoff_screen("S9: unable to start the desktop worker");
\t}
""")
                source = "#include <kern/thread.h>\nstatic void erhai_s9_desktop_worker(void *, wait_result_t);\n" + source
                source += """
struct erhai_ui_pids {
\tint springboard;
\tint backboard;
};

static int
erhai_s9_find_ui_process(proc_t proc, void *argument)
{
\tstruct erhai_ui_pids *pids = argument;
\tconst char *name = proc_best_name(proc);
\tif (name && strcmp(name, "SpringBoard") == 0) pids->springboard = proc_pid(proc);
\tif (name && strcmp(name, "backboardd") == 0) pids->backboard = proc_pid(proc);
\treturn PROC_RETURNED;
}

static void
erhai_s9_desktop_worker(void *arg, wait_result_t result)
{
\t(void)arg;
\t(void)result;
\textern volatile unsigned int native_legacy_frame_count;
\textern volatile unsigned int native_legacy_swap_accepted_count;
\textern volatile unsigned int native_legacy_retired_frames;
\textern volatile unsigned int armcpu_smp_running, armcpu_smp_timer_mask, armcpu_smp_ipi_mask;
\textern void erhai_gpu_inputs_probe(char *, unsigned int);
\textern void erhai_s9_desktop_banner(const char *);
\tchar report[512] = {0};
\tstruct erhai_ui_pids pids = {0};
\tfor (unsigned int attempt = 0; attempt < 600; ++attempt) {
\t\tunsigned int frames = __atomic_load_n(&native_legacy_frame_count, __ATOMIC_RELAXED);
\t\tunsigned int secondary = __atomic_load_n(&armcpu_smp_running, __ATOMIC_RELAXED);
\t\tunsigned int timers = __atomic_load_n(&armcpu_smp_timer_mask, __ATOMIC_RELAXED);
\t\tunsigned int ipis = __atomic_load_n(&armcpu_smp_ipi_mask, __ATOMIC_RELAXED);
\t\tif (frames >= 12 && secondary == 7 && (timers & ipis & 0xff) == 0xff) {
\t\t\terhai_boot_handoff_screen("S9: eight cores ready, starting accelerator registration");
\t\t\terhai_s9_desktop_banner("S9: eight cores ready, registering accelerator");
\t\t\terhai_gpu_inputs_probe(report, sizeof(report));
\t\t\tbreak;
\t\t}
\t\tif (attempt % 4 == 0) {
\t\t\tpids = (struct erhai_ui_pids){0};
\t\t\tproc_iterate(PROC_ALLPROCLIST | PROC_NOWAITTRANS,
\t\t\t    erhai_s9_find_ui_process, &pids, NULL, NULL);
\t\t}
\t\tunsigned int accepted = __atomic_load_n(&native_legacy_swap_accepted_count, __ATOMIC_RELAXED);
\t\tunsigned int retired = __atomic_load_n(&native_legacy_retired_frames, __ATOMIC_RELAXED);
\t\tsnprintf(report, sizeof(report), "S9 waiting: frame=%u swap=%u done=%u SB=%d BB=%d cpu=%u t=%u",
\t\t    frames, accepted, retired, pids.springboard, pids.backboard, secondary + 1, attempt);
\t\tif (frames >= 3) erhai_s9_desktop_banner(report);
\t\tIOSleep(1000);
\t}
\tif (strncmp(report, "S9 waiting:", 11) == 0) {
\t\tmemcpy(report + 3, "timeout", 7);
\t}
\terhai_boot_handoff_screen(report);
\tfor (unsigned int sample = 0; sample < 1200; ++sample) {
\t\terhai_s9_desktop_banner(report);
\t\tIOSleep(500);
\t}
\terhai_s9_desktop_banner(NULL);
\tthread_terminate(current_thread());
}
"""
                if args.s9_readback or args.s9_triangle or args.desktop_copy_profile:
                    frame_gate = "\t\tif (frames >= 12 && secondary == 7 && (timers & ipis & 0xff) == 0xff) {"
                    if source.count(frame_gate) != 1:
                        raise ValueError("Unexpected S9 readiness check")
                    source = source.replace(frame_gate, """
\t\tunsigned int complete = __atomic_load_n(&native_legacy_retired_frames, __ATOMIC_RELAXED);
\t\tif (complete != 0 && pids.springboard > 0 && pids.backboard > 0 &&
\t\t    secondary == 7 && (timers & ipis & 0xff) == 0xff) {""")
                if args.desktop_copy_profile:
                    start = source.index('\t\t\terhai_boot_handoff_screen("S9: eight cores ready')
                    end = source.index("\t\t\tbreak;", start)
                    source = source[:start] + '\t\t\tstrlcpy(report, "Desktop copy sampling", sizeof(report));\n' + source[end:]
                    redraw = "\t\terhai_s9_desktop_banner(report);"
                    loop = "\tfor (unsigned int sample = 0; sample < 1200; ++sample) {"
                    if source.count(redraw) != 1 or source.count(loop) != 1:
                        raise ValueError("Unexpected desktop display worker")
                    source = source.replace(loop, """
\textern volatile uint64_t native_legacy_copy_n, native_legacy_copy_sum, native_legacy_copy_bytes_sum;
\textern void erhai_s9_desktop_panel(const char *const *, unsigned int);
\tuint64_t frequency, previous_time;
\t__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
\t__asm__ volatile("isb\\n\\tmrs %0, cntpct_el0" : "=r"(previous_time));
\tuint64_t previous_n = __atomic_load_n(&native_legacy_copy_n, __ATOMIC_RELAXED);
\tuint64_t previous_ticks = __atomic_load_n(&native_legacy_copy_sum, __ATOMIC_RELAXED);
\tuint64_t previous_bytes = __atomic_load_n(&native_legacy_copy_bytes_sum, __ATOMIC_RELAXED);
\tunsigned previous_retired = __atomic_load_n(&native_legacy_retired_frames, __ATOMIC_RELAXED);
\tchar copy_row[76] = "GOP copy: collecting 2-second sample";
\tchar pace_row[76] = "Desktop retire: collecting 2-second sample";
""" + loop)
                    source = source.replace(redraw, """
\t\tif (sample && sample % 4 == 0 && frequency) {
\t\t\tuint64_t time;
\t\t\t__asm__ volatile("isb\\n\\tmrs %0, cntpct_el0" : "=r"(time));
\t\t\tuint64_t n = __atomic_load_n(&native_legacy_copy_n, __ATOMIC_RELAXED);
\t\t\tuint64_t ticks = __atomic_load_n(&native_legacy_copy_sum, __ATOMIC_RELAXED);
\t\t\tuint64_t bytes = __atomic_load_n(&native_legacy_copy_bytes_sum, __ATOMIC_RELAXED);
\t\t\tunsigned retired = __atomic_load_n(&native_legacy_retired_frames, __ATOMIC_RELAXED);
\t\t\tuint64_t copies = n - previous_n, delta = time - previous_time;
\t\t\tuint64_t average = copies ? ((ticks - previous_ticks) * 1000000 / frequency) / copies : 0;
\t\t\tuint64_t average_kib = copies ? (bytes - previous_bytes) / copies / 1024 : 0;
\t\t\tuint64_t rate_tenths = delta ? (uint64_t)(retired - previous_retired) * frequency * 10 / delta : 0;
\t\t\tsnprintf(copy_row, sizeof(copy_row), "GOP copy n=%llu avg=%llu us %llu KiB", copies, average, average_kib);
\t\t\tsnprintf(pace_row, sizeof(pace_row), "Desktop retire n=%u rate=%llu.%llu/s",
\t\t\t    retired - previous_retired, rate_tenths / 10, rate_tenths % 10);
\t\t\tprevious_n = n;
\t\t\tprevious_ticks = ticks;
\t\t\tprevious_bytes = bytes;
\t\t\tprevious_retired = retired;
\t\t\tprevious_time = time;
\t\t}
\t\tconst char *rows[] = {report, copy_row, pace_row};
\t\terhai_s9_desktop_panel(rows, sizeof(rows) / sizeof(rows[0]));""")
                if args.s9_triangle:
                    run = "\t\t\terhai_gpu_inputs_probe(report, sizeof(report));"
                    redraw = "\t\terhai_s9_desktop_banner(report);"
                    if source.count(run) != 1 or source.count(redraw) != 1:
                        raise ValueError("Unexpected A830 diagnostic entry")
                    source = source.replace("\tchar report[512] = {0};",
                                            "\tchar report[512] = {0}, batch[76] = {0};", 1)
                    source = source.replace("\tstruct erhai_ui_pids pids = {0};",
                                            "\tstruct erhai_ui_pids pids = {0};\n\tbool triangle_ready = false;", 1)
                    source = source.replace("registering accelerator", "starting GPU diagnostic", 1)
                    source = source.replace(run, run + """
\t\t\tstatic const char ready[] = "A830 result=0x0 stage=8 ";
\t\t\ttriangle_ready = strncmp(report, ready, sizeof(ready) - 1) == 0;
""")
                    source = source.replace(redraw, """
\t\textern void erhai_gpu_s9_triangle(char *, unsigned int, char *, unsigned int);
\t\textern void erhai_s9_desktop_panel(const char *const *, unsigned int);
\t\tif (triangle_ready) {
\t\t\terhai_gpu_s9_triangle(report, sizeof(report), batch, sizeof(batch));
\t\t\tconst char *rows[] = {report, batch, "GOP preview 125 ms pause"};
\t\t\terhai_s9_desktop_panel(rows, sizeof(rows) / sizeof(rows[0]));
\t\t} else {
\t\t\terhai_s9_desktop_banner(report);
\t\t}""")
                    source = source.replace("sample < 1200", "sample < 4800", 1)
                    source = source.replace("\t\tIOSleep(500);", "\t\tIOSleep(125);", 1)
                if args.s9_readback:
                    worker = "\nstatic void\nerhai_s9_desktop_worker(void *arg, wait_result_t result)"
                    log_reader = Path(__file__).with_name("erhai-s9-metal-log.inc").read_text()
                    source = source.replace(worker, "\n" + log_reader + worker, 1)
                    run = "\t\t\terhai_gpu_inputs_probe(report, sizeof(report));"
                    if source.count(run) != 1:
                        raise ValueError("Unexpected S9 registration call")
                    source = source.replace(run, run + """
\t\t\tif (strncmp(report, "A830 result=0x0 stage=9 ", sizeof("A830 result=0x0 stage=9 ") - 1) == 0) {
\t\t\t\textern void erhai_gpu_s9_readback(char *, unsigned int, bool);
\t\t\t\terhai_s9_desktop_banner("S9 HW: submitting an isolated 4 KiB copy");
\t\t\t\terhai_gpu_s9_readback(report, sizeof(report), @CLOCK@);
\t\t\t}
""".replace("@CLOCK@", "true" if args.s9_profile_clock else "false"))
                    redraw = "\t\terhai_s9_desktop_banner(report);"
                    if source.count(redraw) != 1:
                        raise ValueError("Unexpected S9 readback display loop")
                    source = source.replace(redraw, """
\t\tconst char *visible = report;
\t\tchar client[76];
\t\tunsigned int page = (sample / 4) % 4;
\t\tstatic const char success[] = "S9 HW result=0x0 ";
\t\tif (page && strncmp(report, success, sizeof(success) - 1) == 0) {
\t\t\tif (page == 3) {
\t\t\t\tstatic const char *checkpoint;
\t\t\t\tif (sample % 4 == 0) {
\t\t\t\t\tconst char *current = erhai_s9_metal_read_checkpoint();
\t\t\t\t\tif (current) checkpoint = current;
\t\t\t\t}
\t\t\t\tvisible = checkpoint ? checkpoint : "Metal: waiting for probe log";
\t\t\t} else {
\t\t\t\textern void erhai_gpu_s9_client_banner(char *, unsigned int, unsigned int);
\t\t\t\terhai_gpu_s9_client_banner(client, sizeof(client), page == 2);
\t\t\t\tvisible = client;
\t\t\t}
\t\t}
\t\terhai_s9_desktop_banner(visible);""")
                    if args.gpu_addon_reader:
                        display = "\t\terhai_s9_desktop_banner(visible);"
                        if source.count(display) != 1:
                            raise ValueError("Expected one S9 banner for the addon handoff")
                        source = source.replace(display, """
\t\tif (page == 3) {
\t\t\textern int native_ram_block_gpu_addon(const uint8_t **, uint64_t *);
\t\t\tconst uint8_t *addon;
\t\t\tuint64_t bytes;
\t\t\tint present = native_ram_block_gpu_addon(&addon, &bytes);
\t\t\tbool magic = present && bytes >= 24 && memcmp(addon, "NGPUADD2", 8) == 0;
\t\t\tsnprintf(client, sizeof(client), "GPU ADDON present=%d bytes=%llu magic=%d",
\t\t\t    present, (unsigned long long)bytes, magic);
\t\t\tvisible = client;
\t\t}
""" + display)
                    if args.gpu_addon_install:
                        source = source.replace(
                            "\t\tconst char *visible = report;\n\t\tchar client[76];\n"
                            "\t\tunsigned int page = (sample / 4) % 4;",
                            "\t\textern void erhai_s9_desktop_panel(const char *const *, unsigned int);\n"
                            "\t\tconst char *rows[11];\n\t\tchar panel[11][76];\n"
                            "\t\tfor (unsigned int page = 0; page < 11; ++page) {\n"
                            "\t\tconst char *visible = report;\n\t\tchar *client = panel[page];")
                        source = source.replace("if (page && strncmp(report, success, sizeof(success) - 1) == 0) {",
                                                "if (page == 1 && strncmp(report, success, sizeof(success) - 1) == 0) {")
                        source = source.replace(display, """
\t\tif (page == 2) {
\t\t\textern volatile int native_gpu_addon_stage, native_gpu_addon_status;
\t\t\textern volatile int native_gpu_addon_written, native_gpu_addon_same;
\t\t\textern volatile int native_gpu_addon_failed, native_gpu_addon_error;
\t\t\tsnprintf(client, sizeof(client), "GPU INSTALL s=%d rc=%d w=%d same=%d fail=%d err=%d",
\t\t\t    native_gpu_addon_stage, native_gpu_addon_status, native_gpu_addon_written,
\t\t\t    native_gpu_addon_same, native_gpu_addon_failed, native_gpu_addon_error);
\t\t\tvisible = client;
\t\t}
\t\tif (page == 4 || page >= 6) {
\t\t\textern void erhai_gpu_s9_client_banner(char *, unsigned int, unsigned int);
\t\t\terhai_gpu_s9_client_banner(client, sizeof(client), page == 4 ? 1 : page - 4);
\t\t\tvisible = client;
\t\t}
\t\tif (page == 5) {
\t\t\tstruct erhai_ui_pids current = {0};
\t\t\textern volatile unsigned int native_touch_hid_reports;
\t\t\tproc_iterate(PROC_ALLPROCLIST | PROC_NOWAITTRANS,
\t\t\t    erhai_s9_find_ui_process, &current, NULL, NULL);
\t\t\tsnprintf(client, sizeof(client), "UI SB=%d BB=%d retired=%u HID=%u",
\t\t\t    current.springboard, current.backboard,
\t\t\t    __atomic_load_n(&native_legacy_retired_frames, __ATOMIC_RELAXED),
\t\t\t    __atomic_load_n(&native_touch_hid_reports, __ATOMIC_RELAXED));
\t\t\tvisible = client;
\t\t}
""" + display)
                        start = source.index("\t\tchar panel[11][76];")
                        end = source.index(display, start)
                        panel_body = source[start:end].replace("sizeof(client)", "sizeof(panel[page])")
                        if args.backlight_panel:
                            panel_body = panel_body.replace("[11][76]", "[15][76]").replace("page < 11", "page < 15")
                            panel_body = panel_body.replace("page == 4 || page >= 6",
                                                            "page == 4 || (page >= 6 && page < 11)")
                            panel_body += """
\t\tif (page >= 11) {
\t\t\tvisible = backlight_rows[page - 11];
\t\t}
"""
                        elif args.s9_handoff_status:
                            panel_body = panel_body.replace("[11][76]", "[15][76]").replace("page < 11", "page < 15")
                            panel_body = panel_body.replace("page == 4 || page >= 6",
                                                            "page == 4 || (page >= 6 && page < 13)")
                            source = source.replace("const char *rows[11];", "const char *rows[15];", 1)
                            panel_body += """
\t\tif (page == 13) {
\t\t\textern void erhai_gop_handoff_banner(char *, unsigned int);
\t\t\terhai_gop_handoff_banner(client, sizeof(panel[page]));
\t\t\tvisible = client;
\t\t} else if (page == 14) {
\t\t\textern volatile unsigned int native_legacy_swap_accepted_count, native_legacy_swap_rejected_count;
\t\t\textern volatile unsigned int native_legacy_rej_reason;
\t\t\textern volatile int native_legacy_transfer_status;
\t\t\tsnprintf(client, sizeof(panel[page]), "SWAP accepted=%u rejected=%u why=%u copy=%08x",
\t\t\t    __atomic_load_n(&native_legacy_swap_accepted_count, __ATOMIC_RELAXED),
\t\t\t    __atomic_load_n(&native_legacy_swap_rejected_count, __ATOMIC_RELAXED),
\t\t\t    __atomic_load_n(&native_legacy_rej_reason, __ATOMIC_RELAXED),
\t\t\t    (unsigned)__atomic_load_n(&native_legacy_transfer_status, __ATOMIC_RELAXED));
\t\t\tvisible = client;
\t\t}
"""
                        else:
                            panel_body = panel_body.replace("[11][76]", "[13][76]").replace("page < 11", "page < 13")
                            source = source.replace("const char *rows[11];", "const char *rows[13];", 1)
                        source = source[:start] + panel_body + """
\t\trows[page] = visible;
\t\t}
\t\terhai_s9_desktop_panel(rows, sizeof(rows) / sizeof(rows[0]));""" + source[end + len(display):]
                        if args.s9_ui_wait:
                            sampler = "static int\nerhai_s9_find_ui_process"
                            source = source.replace(sampler, """extern void erhai_s9_sample_ui_wait(proc_t, const char *, char *, unsigned);
struct erhai_ui_wait_rows {
\tchar springboard[76];
\tchar backboard[76];
};

static int
erhai_s9_find_ui_wait(proc_t proc, void *argument)
{
\tstruct erhai_ui_wait_rows *rows = argument;
\tconst char *name = proc_best_name(proc);
\tif (name && strcmp(name, "SpringBoard") == 0)
\t\terhai_s9_sample_ui_wait(proc, "SB", rows->springboard, sizeof(rows->springboard));
\tif (name && strcmp(name, "backboardd") == 0)
\t\terhai_s9_sample_ui_wait(proc, "BB", rows->backboard, sizeof(rows->backboard));
\treturn PROC_RETURNED;
}

""" + sampler, 1)
                            rows_anchor = "\t\tconst char *rows[15];"
                            source = source.replace(rows_anchor, """\t\tstatic struct erhai_ui_wait_rows waits;
\t\tstatic unsigned int previous_retired;
\t\tif ((sample % 16) == 0) {
\t\t\tconst unsigned int retired = __atomic_load_n(&native_legacy_retired_frames, __ATOMIC_RELAXED);
\t\t\twaits = (struct erhai_ui_wait_rows){0};
\t\t\tif (sample >= 64 && retired < 16 && retired == previous_retired)
\t\t\t\tproc_iterate(PROC_ALLPROCLIST | PROC_NOWAITTRANS,
\t\t\t\t    erhai_s9_find_ui_wait, &waits, NULL, NULL);
\t\t\tprevious_retired = retired;
\t\t}
""" + rows_anchor, 1)
                            assign = "\t\trows[page] = visible;"
                            source = source.replace(assign, """\t\tif (page == 1 && waits.springboard[0]) visible = waits.springboard;
\t\tif (page == 6 && waits.backboard[0]) visible = waits.backboard;
""" + assign, 1)
                        if args.backlight_panel:
                            source = source.replace("const char *rows[11];", "const char *rows[15];", 1)
                            loop = "\tfor (unsigned int sample = 0; sample < 1200; ++sample) {"
                            if source.count(loop) != 1:
                                raise ValueError("Unexpected clock snapshot location")
                            source = source.replace(loop, """\tchar backlight_rows[4][76] = {
\t    "BL A 980000: clock sample pending",
\t    "BL B 88c000: clock sample pending",
\t    "BL XFER preparing clock snapshot",
\t    "BL UI AppleARMBacklight=not attached slider=not tested",
\t};
\tunsigned int running_backlight_clocks = 0;
""" + loop + """
\t\t/* Publish the full panel before touching any peripheral registers. */
\t\tif (sample == 2)
\t\t\trunning_backlight_clocks = erhai_backlight_clock_rows(backlight_rows);
\t\tif (sample == 3) {
\t\t\trunning_backlight_clocks &= erhai_backlight_clock_rows(backlight_rows);
\t\t\terhai_backlight_firmware_row(running_backlight_clocks, backlight_rows);
\t\t}""")
                            clock_probe = Path(__file__).with_name("erhai-backlight-clock.inc").read_text()
                            source = source.replace(worker, "\n" + clock_probe + worker, 1)
                    if args.s9_present_frames:
                        clock = "true" if args.s9_profile_clock else "false"
                        readback = f"\t\t\t\terhai_gpu_s9_readback(report, sizeof(report), {clock});"
                        if source.count(readback) != 1:
                            raise ValueError("Unexpected S9 frame trial arm point")
                        source = source.replace(readback, readback + """
\t\t\t\tstatic const char success[] = "S9 HW result=0x0 ";
\t\t\t\tif (strncmp(report, success, sizeof(success) - 1) == 0) {
\t\t\t\t\textern void erhai_gpu_present_arm_trial(unsigned int, unsigned int);
\t\t\t\t\terhai_gpu_present_arm_trial(@FRAMES@, @MODE@);
\t\t\t\t}
""".replace("@FRAMES@", str(args.s9_present_frames))
   .replace("@MODE@", "4" if args.s9_dpu_frame else "3" if args.s9_profile_clock else "2" if args.s9_compare_direct
            else "1" if args.s9_compare_batches else "0"))
                        result_page = '\t\t\t\tvisible = checkpoint ? checkpoint : "Metal: waiting for probe log";'
                        if source.count(result_page) != 1:
                            raise ValueError("Unexpected frame trial status page")
                        page_start = source.index("\t\t\t\tstatic const char *checkpoint;")
                        page_end = source.index(result_page, page_start) + len(result_page)
                        source = source[:page_start] + """
\t\t\t\textern void erhai_gpu_present_trial_status(char *, unsigned int, unsigned int);
\t\t\t\terhai_gpu_present_trial_status(client, sizeof(client), page);
\t\t\t\tvisible = client;""".lstrip("\n") + source[page_end:]
                        source = source.replace("\n" + log_reader + worker, worker, 1)
                        if args.s9_compare_batches or args.s9_compare_direct or args.s9_profile_clock or args.s9_dpu_frame:
                            start = source.index("\t\t\tif (page == 3) {")
                            end = source.index("\n\t\t}\n\t\terhai_s9_desktop_banner(visible);", start)
                            source = source[:start] + """
\t\t\textern void erhai_gpu_present_trial_status(char *, unsigned int, unsigned int);
\t\t\terhai_gpu_present_trial_status(client, sizeof(client), page);
\t\t\tvisible = client;""".lstrip("\n") + source[end:]
                        if args.s9_dpu_frame:
                            # CPU composition can supply the test surface without starting Adreno.
                            start = source.index('\t\t\terhai_boot_handoff_screen("S9: eight cores ready,')
                            end = source.index("\n\t\t\tbreak;", start)
                            source = source[:start] + """\t\t\textern void erhai_gpu_present_arm_trial(unsigned int, unsigned int);
\t\t\terhai_gpu_present_arm_trial(1, 4);
\t\t\tstrlcpy(report, "DPU trial armed", sizeof(report));""" + source[end:]
                            old = ('\t\tstatic const char success[] = "S9 HW result=0x0 ";\n'
                                   '\t\tif (page && strncmp(report, success, sizeof(success) - 1) == 0) {')
                            if source.count(old) != 1:
                                raise ValueError("Unexpected DPU result page")
                            source = source.replace(old, '\t\tif (strcmp(report, "DPU trial armed") == 0) {')
                            sleep = "\t\tIOSleep(500);"
                            if source.count(sleep) != 1:
                                raise ValueError("Unexpected DPU input polling interval")
                            source = source.replace(sleep, """\t\textern void erhai_dpu_poll_gesture(void);
\t\tfor (unsigned int tick = 0; tick < 10; ++tick) {
\t\t\tIOSleep(50);
\t\t\terhai_dpu_poll_gesture();
\t\t}""")
                            if args.s9_boot_display_control:
                                arm = """\t\t\textern void erhai_gpu_present_arm_trial(unsigned int, unsigned int);
\t\t\terhai_gpu_present_arm_trial(1, 4);
\t\t\tstrlcpy(report, "DPU trial armed", sizeof(report));"""
                                if source.count(arm) != 1:
                                    raise ValueError("Unexpected CPU display control entry")
                                source = source.replace(arm, '\t\t\tstrlcpy(report, "CPU display control", sizeof(report));')
                                result = """\t\tif (strcmp(report, "DPU trial armed") == 0) {
\t\t\textern void erhai_gpu_present_trial_status(char *, unsigned int, unsigned int);
\t\t\terhai_gpu_present_trial_status(client, sizeof(client), page);
\t\t\tvisible = client;
\t\t}"""
                                if source.count(result) != 1:
                                    raise ValueError("Unexpected CPU display control status page")
                                source = source.replace(result, """\t\tif (strcmp(report, "CPU display control") == 0) {
\t\t\tif ((sample % 16) == 0) {
\t\t\t\tpids = (struct erhai_ui_pids){0};
\t\t\t\tproc_iterate(PROC_ALLPROCLIST | PROC_NOWAITTRANS,
\t\t\t\t    erhai_s9_find_ui_process, &pids, NULL, NULL);
\t\t\t}
\t\t\tif (page == 1 || page == 3) {
\t\t\t\tsnprintf(client, sizeof(client), "CPU UI SB=%d BB=%d t=%us",
\t\t\t\t    pids.springboard, pids.backboard, sample / 2);
\t\t\t} else {
\t\t\t\textern volatile unsigned int native_legacy_swap_rejected_count;
\t\t\t\textern volatile unsigned int native_legacy_swap_validation_reason;
\t\t\t\tsnprintf(client, sizeof(client), "CPU F=%u Q=%u R=%u reject=%u last=%u",
\t\t\t\t    __atomic_load_n(&native_legacy_frame_count, __ATOMIC_RELAXED),
\t\t\t\t    __atomic_load_n(&native_legacy_swap_accepted_count, __ATOMIC_RELAXED),
\t\t\t\t    __atomic_load_n(&native_legacy_retired_frames, __ATOMIC_RELAXED),
\t\t\t\t    __atomic_load_n(&native_legacy_swap_rejected_count, __ATOMIC_RELAXED),
\t\t\t\t    __atomic_load_n(&native_legacy_swap_validation_reason, __ATOMIC_RELAXED));
\t\t\t}
\t\t\tvisible = client;
\t\t}""")
                                if args.s9_dpu_late_arm:
                                    frame_gate = "unsigned int frames = __atomic_load_n(&native_legacy_frame_count, __ATOMIC_RELAXED);"
                                    if source.count(frame_gate) != 1:
                                        raise ValueError("Unexpected desktop frame gate")
                                    source = source.replace(frame_gate, frame_gate.replace(
                                        "native_legacy_frame_count", "native_legacy_retired_frames"))
                                    copy_status = '''\t\t\t\tsnprintf(client, sizeof(client), "CPU F=%u Q=%u R=%u reject=%u last=%u",
\t\t\t\t    __atomic_load_n(&native_legacy_frame_count, __ATOMIC_RELAXED),'''
                                    if source.count(copy_status) != 1:
                                        raise ValueError("Unexpected CPU display counters")
                                    source = source.replace(copy_status, '''\t\t\t\textern volatile int native_legacy_transfer_status;
\t\t\t\tsnprintf(client, sizeof(client), "CPU xfer=%x Q=%u R=%u reject=%u last=%u",
\t\t\t\t    (unsigned int)__atomic_load_n(&native_legacy_transfer_status, __ATOMIC_RELAXED),''')
                                    page_cycle = "unsigned int page = (sample / 4) % 4;"
                                    if source.count(page_cycle) != 1:
                                        raise ValueError("Unexpected DPU status page cycle")
                                    source = source.replace(page_cycle, "unsigned int page = (sample / 4) % 9;")
                                    source = "#include <kern/clock.h>\n#include <kern/task.h>\n" + source
                                    pid_fields = "\tint backboard;"
                                    springboard_callback = '\tif (name && strcmp(name, "SpringBoard") == 0) pids->springboard = proc_pid(proc);'
                                    pid_callback = '\tif (name && strcmp(name, "backboardd") == 0) pids->backboard = proc_pid(proc);'
                                    if any(source.count(anchor) != 1 for anchor in
                                           (pid_fields, springboard_callback, pid_callback)):
                                        raise ValueError("Unexpected startup process sampler")
                                    source = source.replace(pid_fields, pid_fields + """
\tlong long springboard_cpu_ms;
\tlong long backboard_cpu_ms;
\tchar springboard_wait[76];
\tchar backboard_wait[76];
\tbool sample_wait;
\tint migrator;
\tint migration_plugin;
\tint setup;""")
                                    sampler = "static int\nerhai_s9_find_ui_process"
                                    source = source.replace(sampler, """extern void erhai_s9_sample_ui_wait(proc_t, const char *, char *, unsigned);
static long long
erhai_s9_proc_cpu_ms(proc_t proc)
{
\ttask_t task = proc_task(proc);
\tif (!task) return -1;
\ttask_absolutetime_info_data_t times = {0};
\tmach_msg_type_number_t count = TASK_ABSOLUTETIME_INFO_COUNT;
\tif (task_info(task, TASK_ABSOLUTETIME_INFO, (task_info_t)&times, &count) != KERN_SUCCESS ||
\t    count < TASK_ABSOLUTETIME_INFO_COUNT) return -1;
\tuint64_t ns = 0;
\tabsolutetime_to_nanoseconds(times.total_user + times.total_system, &ns);
\treturn (long long)(ns / 1000000);
}

""" + sampler)
                                    source = source.replace(springboard_callback, """
\tif (name && strcmp(name, "SpringBoard") == 0) {
\t\tpids->springboard = proc_pid(proc);
\t\tpids->springboard_cpu_ms = erhai_s9_proc_cpu_ms(proc);
\t\tif (pids->sample_wait)
\t\t\terhai_s9_sample_ui_wait(proc, "SB", pids->springboard_wait, sizeof(pids->springboard_wait));
\t}""")
                                    source = source.replace(pid_callback, """
\tif (name && strcmp(name, "backboardd") == 0) {
\t\tpids->backboard = proc_pid(proc);
\t\tpids->backboard_cpu_ms = erhai_s9_proc_cpu_ms(proc);
\t\tif (pids->sample_wait)
\t\t\terhai_s9_sample_ui_wait(proc, "BB", pids->backboard_wait, sizeof(pids->backboard_wait));
\t}
\tif (name && (strcmp(name, "datamigrator") == 0 || strcmp(name, "com.apple.datamigrator") == 0))
\t\tpids->migrator = proc_pid(proc);
\tif (name && (strcmp(name, "migrationpluginwrapper") == 0 ||
\t             strcmp(name, "com.apple.migrationpluginwrapper") == 0))
\t\tpids->migration_plugin = proc_pid(proc);
\tif (name && strcmp(name, "Setup") == 0) pids->setup = proc_pid(proc);""")
                                    cpu_page = """\t\t\t\tsnprintf(client, sizeof(client), "CPU UI SB=%d BB=%d t=%us",
\t\t\t\t    pids.springboard, pids.backboard, sample / 2);"""
                                    if source.count(cpu_page) != 1:
                                        raise ValueError("Unexpected desktop process status page")
                                    source = source.replace(cpu_page, """\t\t\t\tsnprintf(client, sizeof(client), "CPU UI SB=%d BB=%d ms=%lld/%lld t=%us",
\t\t\t\t    pids.springboard, pids.backboard, pids.springboard_cpu_ms,
\t\t\t\t    pids.backboard_cpu_ms, sample / 2);""")
                                    banner_loop = "\tfor (unsigned int sample = 0; sample < 1200; ++sample) {"
                                    if source.count(banner_loop) != 1:
                                        raise ValueError("Unexpected DPU banner lifetime")
                                    source = source.replace(banner_loop, """\textern bool erhai_dpu_late_keep_banner(void);
\tfor (unsigned int sample = 0; sample < 1200 || erhai_dpu_late_keep_banner(); ++sample) {""")
                                    control = '\t\t\tstrlcpy(report, "CPU display control", sizeof(report));'
                                    source = source.replace(control, """\t\t\textern void erhai_dpu_arm_on_gesture(void);
\t\t\terhai_dpu_arm_on_gesture();""" + "\n" + control)
                                    status = "\t\t\tif (page == 1 || page == 3) {"
                                    refresh = "\t\t\tif ((sample % 16) == 0) {\n\t\t\t\tpids = (struct erhai_ui_pids){0};"
                                    if source.count(refresh) != 1:
                                        raise ValueError("Unexpected CPU boot process refresh")
                                    source = source.replace(refresh, """\t\t\tif ((sample % 16) == 0) {
\t\t\t\tstatic unsigned last_retired;
\t\t\t\tunsigned current_retired = __atomic_load_n(&native_legacy_retired_frames, __ATOMIC_RELAXED);
\t\t\t\tpids = (struct erhai_ui_pids){0};
\t\t\t\tpids.sample_wait = sample >= 64 && current_retired == last_retired;
\t\t\t\tlast_retired = current_retired;""")
                                    if source.count(status) != 1:
                                        raise ValueError("Unexpected late DPU result page")
                                    source = source.replace(status, """\t\t\textern bool erhai_dpu_late_trial_status(char *, unsigned int, unsigned int);
\t\t\tif (erhai_dpu_late_trial_status(client, sizeof(client), page)) {
\t\t\t\tvisible = client;
\t\t\t} else if (page == 2) {
\t\t\t\textern unsigned native_legacy_prepare_report(char *, unsigned);
\t\t\t\tchar display[256];
\t\t\t\tnative_legacy_prepare_report(display, sizeof(display));
\t\t\t\tconst char *vsync = strnstr(display, "vsync ", sizeof(display));
\t\t\t\tsnprintf(client, sizeof(client), "BOOT %s", vsync ? vsync : "vsync unavailable");
\t\t\t} else if (page == 3) {
\t\t\t\tsnprintf(client, sizeof(client), "BOOT MIG=%d plugin=%d setup=%d",
\t\t\t\t    pids.migrator, pids.migration_plugin, pids.setup);
\t\t\t} else if (page == 6 && pids.springboard_wait[0]) {
\t\t\t\tstrlcpy(client, pids.springboard_wait, sizeof(client));
\t\t\t} else if (page == 7 && pids.backboard_wait[0]) {
\t\t\t\tstrlcpy(client, pids.backboard_wait, sizeof(client));
\t\t\t} else if (page == 1 || page == 3) {""")
                if args.defer_usb:
                    redraw = "\t\terhai_s9_desktop_banner(report);"
                    if source.count(redraw) != 1:
                        raise ValueError("Unexpected S9 result display loop")
                    source = source.replace(redraw, """
\t\textern volatile unsigned int pagani_usb_status[];
\t\tif (sample == 40 &&
\t\t    strncmp(report, "A830 result=0x0 stage=9 ", sizeof("A830 result=0x0 stage=9 ") - 1) == 0) {
\t\t\textern void erhai_usb_start(void);
\t\t\terhai_boot_handoff_screen("BSD: starting USB after S9");
\t\t\terhai_usb_start();
\t\t}
\t\tchar visible[96];
\t\tint prefix = strncmp(report, "S9 timeout:", 11) == 0 ? 58 : 43;
\t\tsnprintf(visible, sizeof(visible), "%.*s USB step=%d on=%u",
\t\t    prefix, report, (int)__atomic_load_n(&pagani_usb_status[0], __ATOMIC_RELAXED),
\t\t    __atomic_load_n(&pagani_usb_status[20], __ATOMIC_RELAXED));
\t\terhai_s9_desktop_banner(visible);
""")
            if args.brief_desktop_panel:
                loop = "for (unsigned int sample = 0; sample < 1200; ++sample)"
                if source.count(loop) != 1 or "erhai_s9_desktop_panel(rows," not in source:
                    raise ValueError("Unexpected GPU desktop panel worker")
                # Keep 30 seconds of startup diagnostics. The existing loop exit
                # restores the covered pixels and terminates only this worker.
                source = source.replace(loop, loop.replace("1200", "60"))
            return source

        common["rebuild"](record, filelist, stage, wait_before_local_root)
    else:
        common["rebuild"](record, filelist, stage, local_root_bsd_init)
    if args.boot_handoff:
        def show_pid1_entry(source):
            if args.gpu_addon_install:
                source = (addon_xnu / "bsd/kern/kern_exec.c").read_text()
            entry = 'boot_progress_stage("load_init_program enter");'
            if source.count(entry) != 1:
                raise ValueError("Unexpected PID 1 loader entry")
            return source.replace(entry, 'boot_progress_process_stage(1, "launchd", "PID 1: loader entered");')

        common["rebuild"](objects / "bsd/DEVELOPMENT/kern_exec.o", filelist, stage, show_pid1_entry)

        def show_pid1_user_traps(source):
            anchor = "\t\tthread->machine.exception_trace_code = (uint16_t)(ARM64_KDBG_CODE_USER | class);"
            if source.count(anchor) != 1:
                raise ValueError("Unexpected ARM64 user exception entry")
            probe = """\t\textern int proc_selfpid(void);
\t\textern void erhai_pid1_user_trap(unsigned int, unsigned int, uint64_t, uint64_t);
\t\tif (proc_selfpid() == 1) {
\t\t\tunsigned int kind = class == ESR_EC_SVC_64 ? 0 :
\t\t\t    (class == ESR_EC_DABORT_EL0 || class == ESR_EC_IABORT_EL0 ? 1 : 2);
\t\t\tuint64_t detail = kind == 0 ? (uint32_t)get_saved_state_svc_number(state) : far;
\t\t\terhai_pid1_user_trap(kind, esr, get_saved_state_pc(state), detail);
\t\t}
"""
            source = source.replace(anchor, probe + anchor)
            if args.s9_dpu_late_arm or args.s9_ui_wait:
                source += "\n" + Path(__file__).with_name("erhai-boot-ui-wait.inc").read_text()
            return source

        common["rebuild"](objects / "osfmk/DEVELOPMENT/sleh.o", filelist, stage, show_pid1_user_traps)

    archive_flag = "-Wl,-force_load,"
    original, = (value for value in command if value.endswith("/" + archive_name))
    archive = stage / archive_name
    original_archive = Path(original.removeprefix(archive_flag))
    shutil.copyfile(original_archive, archive)
    if args.trace_usb_core:
        trace_usb_core(args.baseline, original_archive, archive, stage,
                       args.reuse_usb_core_id, args.usb_post_dma)
    if not args.usb_companion:
        block = stage / "ErhaiMuxBlock.o"
        mux = build_early_touch(args.baseline, original_archive, stage) if args.early_touch else args.mux
        subprocess.run(["llvm-objcopy", "--remove-section=__DATA,__mod_init_func", mux, block], check=True)
        subprocess.run(["llvm-ar", "--format=darwin", "r", archive, block], check=True)
    if args.erhai_buttons:
        hid = build_button_hid(args.tree, original_archive, stage)
        subprocess.run(["llvm-ar", "--format=darwin", "r", archive, hid], check=True)
    common["add_smp"](args, objects, filelist, archive, stage)

    # Use the tested SMP exception-vector handoff. The local root object and
    # its ext4 and UFS objects stay from the working reference.
    name = "mach.development.bcm2837"
    recipe = objects / (name + ".link") / (name + ".linkarchives")
    archives = shlex.split(recipe.read_text())
    desktop_banner = Path(__file__).with_name("erhai-s9-banner.inc") if args.auto_s9 else None
    common["stage_smp_progress"](args.tree, objects, archives, stage,
                                 boot_handoff=args.boot_handoff, desktop_banner=desktop_banner)
    progress, = (value for value in archives if value.endswith("/libBootProgress.a"))
    old_progress, = (value for value in command if value.endswith("/libBootProgress.a"))
    old_display, = (value for value in command if value.endswith("/libNativeLegacyDisplay.late.a")
                    or value == archive_flag + str(args.display_archive))
    new_list = stage / "link.filelist"
    new_list.write_text("\n".join(filelist) + "\n")
    substitutions = {
        str(original_list): str(new_list),
        original: archive_flag + str(archive),
        old_progress: progress,
        old_display: archive_flag + str(args.display_archive),
    }
    command = [substitutions.get(value, value) for value in command]
    if args.ufs_object:
        original_ufs = str(args.baseline / "NativeUfs.o")
        if command.count(original_ufs) != 1:
            raise ValueError("Expected one local UFS object in the reference link")
        command[command.index(original_ufs)] = str(args.ufs_object)
    kernel = stage / "source-kernel.macho"
    command[command.index("-o") + 1] = str(kernel)
    command.append(archive_flag + str(args.gpu_archive))
    if args.gpu_addon_reader:
        command.append(str(args.gpu_addon_reader.resolve()))
    supply_storage_libraries(command, objects, baseline, stage)
    result = subprocess.run(command, cwd=objects, capture_output=True, text=True)
    if result.returncode:
        # The linker's complaint is the only useful thing here, and `check=True` used to swallow it.
        raise SystemExit("link failed://n" + (result.stderr or result.stdout)[-4000:])
    subprocess.run([sys.executable, args.tree / "scripts/seal-source-crypto-kernel.py", kernel],
                   cwd=args.tree, check=True)
    symbols = set(subprocess.check_output(["llvm-nm", "--defined-only", "-j", kernel], text=True).splitlines())
    required = {"_erhai_start_local_root", "_erhai_open_local_volumes", "_erhai_gpu_scanout_probe"}
    if not required <= symbols or any("hostWrite4k" in symbol for symbol in symbols):
        raise ValueError("Unexpected local storage or GPU symbols")
    data = kernel.read_bytes()
    if args.standard_gpu_permissions and b"NativeSandboxGrant" in data:
        raise ValueError("kernel still contains a GPU permission override")
    if b"starting read-only local iPadOS volumes" not in data or b"waiting for verified USB root volumes" in data:
        raise ValueError("Kernel does not use the expected local root mount")
    args.output.hardlink_to(kernel)
    print(f"Linked read-only local root and GPU diagnostics: {args.output}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("tree", "baseline", "smp-armcpu", "display-archive", "gpu-archive", "output"):
        parser.add_argument(f"--{name}", type=lambda value: Path(value).resolve(), required=True)
    usb = parser.add_mutually_exclusive_group(required=True)
    usb.add_argument("--mux", type=lambda value: Path(value).resolve(),
                     help="mux object to install into the legacy USB companion")
    usb.add_argument("--usb-companion", type=lambda value: Path(value).resolve(),
                     help="local-UFS archive generated by assemble-usb-companion.py")
    parser.add_argument("--ufs-object", type=lambda value: Path(value).resolve())
    parser.add_argument("--wait-for-smp", action="store_true")
    parser.add_argument("--boot-handoff", action="store_true")
    parser.add_argument("--auto-s9", action="store_true")
    parser.add_argument("--defer-usb", action="store_true")
    parser.add_argument("--trace-usb-core", action="store_true")
    parser.add_argument("--reuse-usb-core-id", action="store_true")
    parser.add_argument("--early-touch", action="store_true")
    parser.add_argument("--erhai-buttons", action="store_true", help="include OPD2413 PMIC buttons in the combined HID device")
    parser.add_argument("--usb-post-dma", action="store_true")
    parser.add_argument("--s9-readback", action="store_true")
    parser.add_argument("--s9-triangle", action="store_true")
    parser.add_argument("--desktop-copy-profile", action="store_true")
    parser.add_argument("--standard-gpu-permissions", action="store_true")
    parser.add_argument("--xnu-grant-source", type=lambda value: Path(value).resolve(),
                        help="IOUserClient.cpp with the comma-list NativeSandboxGrantProcess grant")
    parser.add_argument("--s9-register-before-launchd", action="store_true",
                        help="try S9 registration after root authentication but before starting PID 1")
    parser.add_argument("--gpu-addon-reader", type=Path,
                        help="isolated NativeRamBlock addon reader object for S9 handoff diagnostics")
    parser.add_argument("--gpu-addon-install", action="store_true")
    parser.add_argument("--brief-desktop-panel", action="store_true")
    parser.add_argument("--backlight-panel", action="store_true")
    parser.add_argument("--s9-ui-wait", action="store_true",
                        help="Show bounded startup wait samples after display progress stops")
    parser.add_argument("--s9-handoff-status", action="store_true",
                        help="Show live NGP and swap checkpoints in the S9 panel")
    present = parser.add_mutually_exclusive_group()
    present.add_argument("--s9-present-once", dest="s9_present_frames", action="store_const", const=1)
    present.add_argument("--s9-present-burst", dest="s9_present_frames", action="store_const", const=24)
    present.add_argument("--s9-dpu-frame", action="store_true")
    parser.add_argument("--s9-dpu-stream", action="store_true")
    parser.add_argument("--s9-boot-display-control", action="store_true")
    parser.add_argument("--s9-dpu-late-arm", action="store_true")
    comparison = parser.add_mutually_exclusive_group()
    comparison.add_argument("--s9-compare-batches", action="store_true")
    comparison.add_argument("--s9-compare-direct", action="store_true")
    comparison.add_argument("--s9-profile-clock", action="store_true")
    args = parser.parse_args()
    if args.usb_companion:
        if args.usb_companion.name != "libErhaiUsbArmCpu.a" or not args.usb_companion.is_file():
            parser.error("--usb-companion must name an existing libErhaiUsbArmCpu.a")
        if args.trace_usb_core:
            parser.error("--trace-usb-core requires the legacy USB companion source tree")
    if args.s9_ui_wait and not args.s9_handoff_status:
        parser.error("--s9-ui-wait requires --s9-handoff-status")
    if args.s9_handoff_status and (not args.auto_s9 or not args.s9_readback or not args.gpu_addon_install
                                   or args.backlight_panel or args.s9_present_frames):
        parser.error("--s9-handoff-status requires the standard S9 readback and GPU addon panel")
    if args.backlight_panel and (not args.gpu_addon_install or args.brief_desktop_panel):
        parser.error("--backlight-panel requires the full static desktop panel")
    if args.brief_desktop_panel and (not args.gpu_addon_install or args.s9_present_frames or args.defer_usb):
        parser.error("--brief-desktop-panel requires the GPU addon desktop without a frame trial or deferred USB")
    if args.s9_dpu_frame:
        args.s9_present_frames = 1
    if args.s9_dpu_stream and not args.s9_dpu_frame:
        parser.error("--s9-dpu-stream requires --s9-dpu-frame")
    if args.s9_boot_display_control and not args.s9_dpu_frame:
        parser.error("the CPU display control requires --s9-dpu-frame")
    if args.s9_dpu_late_arm and not (args.s9_boot_display_control and args.s9_dpu_stream):
        parser.error("--s9-dpu-late-arm requires the stream CPU display control")
    if args.auto_s9 and not args.boot_handoff:
        parser.error("--auto-s9 requires --boot-handoff")
    if args.defer_usb and not args.auto_s9:
        parser.error("--defer-usb requires --auto-s9")
    if args.trace_usb_core and not args.defer_usb:
        parser.error("--trace-usb-core requires --defer-usb")
    if args.reuse_usb_core_id and not args.trace_usb_core:
        parser.error("--reuse-usb-core-id requires --trace-usb-core")
    if args.usb_post_dma and not args.reuse_usb_core_id:
        parser.error("--usb-post-dma requires --reuse-usb-core-id")
    if args.s9_readback and (not args.auto_s9 or args.defer_usb):
        parser.error("--s9-readback requires --auto-s9 without deferred USB startup")
    if args.s9_triangle and (not args.auto_s9 or args.defer_usb or args.s9_readback or args.gpu_addon_reader):
        parser.error("--s9-triangle requires a standalone --auto-s9 diagnostic")
    if args.desktop_copy_profile and (not args.auto_s9 or args.defer_usb or args.s9_readback or
                                      args.s9_triangle or args.gpu_addon_reader):
        parser.error("--desktop-copy-profile requires a standalone --auto-s9 diagnostic")
    if args.s9_register_before_launchd and not (
        args.wait_for_smp and args.boot_handoff and args.auto_s9 and args.s9_readback
        and args.gpu_addon_install and not args.s9_present_frames and not args.s9_dpu_stream
    ):
        parser.error("--s9-register-before-launchd requires the SMP addon readback profile")
    if args.gpu_addon_reader and (not args.s9_readback or args.s9_present_frames or args.s9_dpu_stream):
        parser.error("--gpu-addon-reader requires standalone S9 readback")
    if args.gpu_addon_install and not args.gpu_addon_reader:
        parser.error("--gpu-addon-install requires --gpu-addon-reader")
    if args.gpu_addon_install and not args.early_touch:
        parser.error("--gpu-addon-install requires --early-touch")
    if args.s9_present_frames and not args.s9_readback:
        parser.error("the S9 presentation trial requires --s9-readback")
    if (args.s9_compare_batches or args.s9_compare_direct or args.s9_profile_clock) and args.s9_present_frames != 24:
        parser.error("S9 presentation profiling requires --s9-present-burst")
    if args.s9_profile_clock:
        # The boot display can stop submitting before the 24-frame benchmark.
        # Take a short sample and let the normal CPU presentation resume.
        args.s9_present_frames = 4
    args.output.parent.mkdir(parents=True, exist_ok=True)
    # Deterministic stage name: the linker records object paths in the output, so a
    # random temp directory makes every build byte-different.
    directory = args.output.parent / ".erhai-local-gpu"
    shutil.rmtree(directory, ignore_errors=True)
    directory.mkdir()
    with contextlib.nullcontext(directory):
        link(args, Path(directory))
