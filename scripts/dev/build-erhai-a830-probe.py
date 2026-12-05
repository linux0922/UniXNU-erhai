"""Bind a bounded Adreno 830 bring-up check to the Erhai diagnostic transport."""

import argparse
from pathlib import Path
import contextlib
import runpy
import os
import shlex
import shutil
import subprocess


STOP_STAGES = {
    "inputs": "A830SInputs",
    "power": "A830SPower",
    "smmu": "A830SSmmu",
    "gmu": "A830SGmu",
    "fence": "A830SFence",
    "metal": "A830SMetal",
}


PROBE = r'''
extern "C" void erhai_metal_ram_result(char *, unsigned) __attribute__((weak_import));
#if ERHAI_GPU_PRESENT
extern "C" void erhai_gpu_present_enable();
extern "C" void erhai_gpu_present_status(char *, unsigned);
#elif ERHAI_GPU_SCANOUT_CHECK
extern "C" void erhai_gpu_scanout_probe(char *, unsigned);
static char frameResult[192];
#elif ERHAI_GPU_FRAME_CHECK
extern "C" void erhai_gpu_frame_probe(char *, unsigned);
static char frameResult[192];
#endif

extern "C" void erhai_gpu_inputs_probe(char *buffer, unsigned capacity)
{
    if (!__atomic_exchange_n(&started, true, __ATOMIC_ACQ_REL)) {
        fillBoard(&board);
        Adreno830KnobDefaults(&board.knobs);
        board.knobs.stop = ERHAI_GPU_STOP;
        board.knobs.trace = 0;
        result = adreno830_start(&board);
#if ERHAI_GPU_FRAME_CHECK || ERHAI_GPU_SCANOUT_CHECK || ERHAI_GPU_PRESENT
        if (result == kIOReturnSuccess && adreno830_status.stage == A830SFence &&
            adreno830_status.state == A830Stopped) {
#if ERHAI_GPU_PRESENT
            erhai_gpu_present_enable();
#elif ERHAI_GPU_SCANOUT_CHECK
            erhai_gpu_scanout_probe(frameResult, sizeof(frameResult));
#else
            erhai_gpu_frame_probe(frameResult, sizeof(frameResult));
#endif
        }
#endif
    }
    const auto &status = adreno830_status;
    snprintf(buffer, capacity,
        "A830 result=0x%x stage=%u state=%u step=0x%x reason=%u soc=%u bin=0x%x "
        "reg=0x%llx value=0x%llx expect=0x%llx slots=0x%x irq_off=0x%x "
        "aux0=0x%llx aux1=0x%llx aux2=0x%llx aux3=0x%llx aux4=0x%llx aux5=0x%llx\n",
        unsigned(result), status.stage, status.state, status.step, status.reason,
        status.soc_id, status.speed_bin, status.reg, status.value, status.expect,
        status.smmu_slots, status.irq_off, status.aux[0], status.aux[1], status.aux[2],
        status.aux[3], status.aux[4], status.aux[5]);
    if (ERHAI_GPU_STOP == A830SMetal && result == kIOReturnSuccess && status.stage == A830SMetal) {
        if (auto *fence = A830Fence::instance()) {
            const size_t used = strnlen(buffer, capacity);
            if (used < capacity) {
                snprintf(buffer + used, capacity - used, "A830 work submits=%llu completed_fence=%u\n",
                    __atomic_load_n(&status.submits, __ATOMIC_RELAXED), fence->completed());
            }
        }
        if (erhai_metal_ram_result) {
            char log[385] = {};
            erhai_metal_ram_result(log, sizeof(log));
            strlcat(buffer, log, capacity);
        }
    }
#if ERHAI_GPU_FRAME_CHECK || ERHAI_GPU_SCANOUT_CHECK
    strlcat(buffer, frameResult, capacity);
#elif ERHAI_GPU_PRESENT
    char present[288];
    erhai_gpu_present_status(present, sizeof(present));
    strlcat(buffer, present, capacity);
#endif
}
'''


def build(args, stage):
    recipe = runpy.run_path(str(args.source / "scripts/build-adreno830.py"))
    board = (args.reference / "package/PaganiGpuBoard.cpp").read_text()
    board = board[:board.index("bool bootArgument(")] + "IOReturn result;\n}\n" + PROBE
    board = board.replace('#include "Adreno830Board.h"',
                          '#include "A830Fence.h"\n#include "Adreno830Status.h"\n#include "Adreno830Board.h"')
    if args.dpu_real_surface:
        board = ""
    if args.dpu_pause_test:
        board += "\n#define ERHAI_DPU_PAUSE_TEST 1\n"
    if args.dpu_reflush_only:
        board += "\n#define ERHAI_DPU_REFLUSH_ONLY 1\n"
    if args.dpu_timing_cycle:
        board += "\n#define ERHAI_DPU_TIMING_CYCLE 1\n"
    if args.dpu_identity_switch:
        board += "\n#define ERHAI_DPU_IDENTITY_SWITCH 1\n#define ERHAI_DPU_TIMING_CYCLE 1\n"
    if args.dpu_real_surface:
        board += "\n#define ERHAI_DPU_REAL_SURFACE 1\n"
    if args.dpu_stream:
        board += "\n#define ERHAI_DPU_STREAM 1\n"
    if args.dpu_test_colors:
        board += "\n#define ERHAI_DPU_TEST_COLORS 1\n"
    if args.dpu_probe:
        board += "\n" + Path(__file__).with_name("erhai-dpu-probe.inc").read_text()
    if args.dpu_flip_test or args.dpu_pause_test or args.dpu_reflush_only or args.dpu_timing_cycle:
        board += "\n" + Path(__file__).with_name("erhai-dpu-flip.inc").read_text()
    elif args.dpu_identity_switch:
        board += "\n" + Path(__file__).with_name("erhai-dpu-flip.inc").read_text()
        board += "\n" + Path(__file__).with_name("erhai-dpu-identity-audit.inc").read_text()
    elif args.dpu_surface_audit:
        board += '''
extern "C" void erhai_dpu_surface_audit_report(char *, unsigned);
extern "C" void erhai_dpu_flip_test(char *out, unsigned capacity)
{
    erhai_dpu_surface_audit_report(out, capacity);
}
'''
    elif args.dpu_identity_audit:
        board += "\n" + Path(__file__).with_name("erhai-dpu-identity-audit.inc").read_text()
    elif args.dpu_probe:
        board += '''
extern "C" void erhai_dpu_flip_test(char *out, unsigned capacity)
{
    strlcpy(out, "DPU flip disabled in read-only build\\n", capacity);
}
'''
    if args.dpu_real_surface:
        # The baseline GPU-registration object already exports the original probes.
        for symbol in ("erhai_dpu_probe", "erhai_dpu_flip_test"):
            board = board.replace(f'extern "C" void {symbol}(', f'[[maybe_unused]] static void {symbol}(')
    source = stage / ("ErhaiDpuSurfaceProbe.cpp" if args.dpu_real_surface else "ErhaiGpuInputsProbe.cpp")
    source.write_text(board)
    record = recipe["load_record"](args.tree, recipe["CXX_RECORD"])
    obj = source.with_suffix(".o")
    flags = [f"-ffile-prefix-map={stage}=/erhai/stage",
             *shlex.split(os.environ.get("ERHAI_REPRO_FLAGS", "")),
        "-I", str(args.source), "-I", str(args.inputs), "-I", str(args.tree / ".cache/xnu-work/osfmk"),
        *recipe["WARNINGS"], "-Wno-self-assign", "-Wno-parentheses-equality",
        "-Wno-missing-designated-field-initializers",
    ]
    if args.dpu_identity_audit or args.dpu_identity_switch:
        flags.append("-I" + str(args.dpu_identity_audit or args.dpu_identity_switch))
    if args.dpu_identity_switch:
        flags.append("-I" + str(Path(__file__).resolve().parent))
    recipe["compile_one"]((record, source, obj, flags + [
        "-DERHAI_GPU_STOP=" + STOP_STAGES[args.stop_after],
        f"-DERHAI_GPU_FRAME_CHECK={int(args.frame_check)}",
        f"-DERHAI_GPU_SCANOUT_CHECK={int(args.scanout_check)}",
        f"-DERHAI_GPU_PRESENT={int(args.present)}",
    ]))
    firmware = stage / "ErhaiGpuFirmware.o"
    # The assembly only .incbin's the GMU firmware blob, which is not redistributable and not part of
    # this repository. A builder who has `gen80000_gmu.bin` (it ships in Linux's
    # /lib/firmware/qcom/) can drop an .S next to the inputs and get the object built here; everyone
    # else falls back to the object in baseline/prebuilt, whose provenance is recorded there.
    firmware_source = args.inputs / "ErhaiGpuFirmware.S"
    if firmware_source.is_file():
        subprocess.run([record["arguments"][0], "-target", "arm64-apple-ios17.0", "-c",
                        firmware_source, "-o", firmware], check=True)
    else:
        prebuilt = Path(__file__).resolve().parents[2] / "baseline/prebuilt/ErhaiGpuFirmware.o"
        if not prebuilt.is_file():
            raise SystemExit(f"neither {firmware_source} nor {prebuilt} exists: put "
                             f"gen80000_gmu.bin + an ErhaiGpuFirmware.S in the inputs directory")
        shutil.copy2(prebuilt, firmware)
        print(f"  ErhaiGpuFirmware.o from baseline/prebuilt (no {firmware_source.name} in the inputs)")

    objects = sorted((args.driver / "obj").glob("*.o"))
    objects = [path for path in objects if path.name != "NativeAdrenoAccelerator.o"]
    if args.frame_check or args.scanout_check or args.present:
        start = stage / "Adreno830Start.cpp"
        frame = Path(__file__).with_name("erhai-a830-frame.inc")
        content = (args.source / start.name).read_text() + "\n" + frame.read_text()
        if args.standard_gpu_permissions:
            first = content.index("    /* The two keys the original _MTLRegisterDevices")
            last = content.index("    metalAccelerator=accelerator;", first)
            keys = ("    accelerator->setProperty(\"MetalPluginName\",\"NativeAdrenoMetal\");\n"
                    "    accelerator->setProperty(\"MetalPluginClassName\",\"NativeAdrenoMetalDevice\");\n")
            if keys not in content[first:last]:
                raise ValueError("unexpected Metal discovery properties")
            content = "#define ERHAI_STANDARD_GPU_PERMISSIONS 1\n" + content[:first] + keys + content[last:]
        if args.scanout_check or args.present:
            content += "\n" + Path(__file__).with_name("erhai-a830-scanout.inc").read_text()
        if args.present:
            content = ('#include "NativeAdrenoMemory.h"\n' + content + "\n" +
                       Path(__file__).with_name("erhai-a830-present.inc").read_text())
            if args.dpu_surface_audit or args.dpu_real_surface:
                define = "ERHAI_DPU_REAL_SURFACE" if args.dpu_real_surface else "ERHAI_DPU_SURFACE_AUDIT"
                content = f"#define {define} 1\n" + content + "\n" + \
                    Path(__file__).with_name("erhai-dpu-surface-audit.inc").read_text()
            if args.dpu_stream:
                mode = "#define ERHAI_DPU_CONTINUOUS 1\n" if args.dpu_continuous else ""
                content = mode + "#define ERHAI_DPU_STREAM 1\n" + content + "\n" + \
                    Path(__file__).with_name("erhai-dpu-stream.inc").read_text()
            memory_header = "NativeAdrenoMemory.h"
            declaration = (args.source / memory_header).read_text()
            anchor = "    IOReturn importDevice("
            if declaration.count(anchor) != 1:
                raise ValueError("Unexpected GPU memory interface")
            (stage / memory_header).write_text(declaration.replace(
                anchor, "    IOReturn importSurface(IOMemoryDescriptor *, size_t, unsigned);\n" + anchor))
            memory = stage / "NativeAdrenoMemory.cpp"
            implementation = (args.source / memory.name).read_text()
            completion = "            IOReturn status=imported_->complete();"
            if implementation.count(completion) != 1:
                raise ValueError("Unexpected GPU memory completion path")
            implementation = implementation.replace(completion,
                "            IOReturn status=read_only_ ? imported_->complete(kIODirectionOut) : imported_->complete();")
            memory.write_text(implementation + "\n" + Path(__file__).with_name("erhai-a830-import.inc").read_text())
            memory_obj = memory.with_suffix(".o")
            recipe["compile_one"]((record, memory, memory_obj, flags))
            objects = [memory_obj if path.name == memory_obj.name else path for path in objects]
        if args.s9_readback:
            restart = 'IOReturn opCpStart(void *,uint32_t fence,uint16_t *step)\n{'
            reopen = '    g830.fence.wakeAll();\n    return scope.end(kIOReturnSuccess);\n}'
            gate = 'void ropGate(void *,uint8_t gate,uint8_t cause)\n{'
            if any(content.count(anchor) != 1 for anchor in (restart, reopen, gate)):
                raise ValueError("Unexpected A830 fence reset path")
            guard = Path(__file__).with_name("erhai-a830-display-fence.inc").read_text()
            content = content.replace(restart, guard + "\n" + restart + "\n    invalidateDisplayFences();")
            content = content.replace(reopen, '    resumeDisplayFences(fence,last);\n' + reopen)
            content = content.replace(gate, gate + "\n    if(gate!=A830GateOpen)invalidateDisplayFences();")
            content = "#define ERHAI_S9_READBACK 1\n" + content
            if args.s9_color_readback:
                content = "#define ERHAI_S9_COLOR_READBACK 1\n" + content
            publish = stage / "NativeAdrenoPublish.cpp"
            publish_source = (args.source / publish.name).read_text()
            if args.standard_gpu_permissions:
                first = publish_source.index("    /* The plugin's open types are granted")
                last = publish_source.index("    IOLockLock(g.lock);", first)
                original = publish_source[first:last]
                identities = ("    const bool kernel=owningTask==kernel_task;\n"
                              "    char opener[20]={};\n"
                              "    proc_selfname(opener,sizeof opener);\n")
                if identities not in original or '"NativeSandboxGrant"' not in original:
                    raise ValueError("unexpected GPU client permission block")
                publish_source = publish_source[:first] + identities + publish_source[last:]
            wait_anchor = "        adreno830_status_add64(&adreno830_status.wait_timeouts,1);"
            submit_anchor = "    else if(method==NativeAdrenoMethodSubmit)status=connection->submit(input,input_size,output,output_size);"
            dispatch_anchor = (
                "    native_adreno_metal_diag.inflight=0;\n"
                "    native_adreno_metal_diag.calls=native_adreno_metal_diag.calls+1;\n"
                "    native_adreno_metal_diag.last_selector=method;"
            )
            if any(publish_source.count(anchor) != 1 for anchor in (wait_anchor, submit_anchor, dispatch_anchor)):
                raise ValueError("Unexpected A830 client telemetry anchors")
            publish_source = publish_source.replace(wait_anchor, wait_anchor + """
        if (!strcmp(name_, "backboardd"))
            __atomic_add_fetch(&erhai_s9_backboard_gpu[limit_us ? 3 : 2], 1, __ATOMIC_RELAXED);
""").replace(submit_anchor, """
    else if(method==NativeAdrenoMethodSubmit) {
        status=connection->submit(input,input_size,output,output_size);
        if (!strcmp(connection->name_, "backboardd"))
            __atomic_add_fetch(&erhai_s9_backboard_gpu[status ? 1 : 0], 1, __ATOMIC_RELAXED);
    }
""").replace(dispatch_anchor, """
    if (status && method >= NativeAdrenoMethodQuery &&
        method <= NativeAdrenoMethodBoImport && method != NativeAdrenoMethodWaitFence &&
        !strcmp(connection->name_, "backboardd")) {
        uint64_t empty = 0;
        const uint64_t failure = (uint64_t(method) << 32) | uint32_t(status);
        __atomic_compare_exchange_n(&erhai_s9_backboard_first_error, &empty, failure,
                                    false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    }
""" + dispatch_anchor)
            publish.write_text("#include <stdint.h>\nvolatile uint32_t erhai_s9_backboard_gpu[4];\n"
                               "volatile uint64_t erhai_s9_backboard_first_error;\n" + publish_source)
            gpu_flags = flags + [
                "-I", str(args.tree / "kits/ArmSmmu4K"),
                "-I", str(args.tree / "kits/AdrenoPM4"),
                "-I", str(args.tree / "kits/Sm8750Platform"),
            ]
            for unit in (publish, args.source / "A830SelfTest.cpp"):
                updated = stage / (unit.stem + ".o")
                recipe["compile_one"]((record, unit, updated, gpu_flags))
                if sum(path.name == updated.name for path in objects) != 1:
                    raise ValueError(f"Expected one archive member {updated.name}")
                objects = [updated if path.name == updated.name else path for path in objects]
        if args.s9_triangle_header:
            (stage / "ErhaiA830Triangle.h").write_bytes(args.s9_triangle_header.read_bytes())
            pixels = Path(__file__).with_name("erhai-a830-triangle-pixels.h")
            (stage / pixels.name).write_bytes(pixels.read_bytes())
            content += "\n" + Path(__file__).with_name("erhai-a830-triangle.inc").read_text()
        start.write_text(content)
        start_obj = start.with_suffix(".o")
        recipe["compile_one"]((record, start, start_obj, flags + [
            "-I", str(args.source / "platform/sm8750"),
            "-I", str(args.tree / "kits/ArmSmmu4K"),
            "-I", str(args.tree / "kits/AdrenoPM4"),
            "-I", str(args.tree / "kits/Sm8750Platform"),
        ]))
        objects = [start_obj if path.name == start_obj.name else path for path in objects]
    if args.frame_check or args.scanout_check or args.present:
        rpmh = args.source / "platform/sm8750/Sm8750Rpmh.c"
        rpmh_obj = stage / "Sm8750Rpmh.platform.o"
        c_record = recipe["load_record"](args.tree, recipe["C_RECORD"])
        recipe["compile_one"]((c_record, rpmh, rpmh_obj,
                               [f"-ffile-prefix-map={stage}=/erhai/stage", *recipe["WARNINGS"]]))
        objects = [rpmh_obj if path.name == rpmh_obj.name else path for path in objects]
    # PCIe0/Wi-Fi cold start that the GPU bring-up calls: orchestration, its board glue
    # (windows, PERST#/WLAN_EN/clock request) and the three backends it drives live in the
    # platform layer, outside the GEN8 list, so compile them here with the same record.
    wifi_include = ["-I", str(args.source / "platform/sm8750")]
    for unit in ("ErhaiWifi.cpp", "ErhaiWifiMmio.cpp", "ErhaiPcie.cpp", "ErhaiPcieGcc.cpp", "ErhaiQmpV7.cpp"):
        wifi_source = args.source / "platform/sm8750" / unit
        wifi_object = stage / (wifi_source.stem + ".wifi.o")
        recipe["compile_one"]((record, wifi_source, wifi_object, flags + wifi_include))
        objects.append(wifi_object)
    defined, _ = recipe["symbols"](objects)
    local_hash = "__ZN18NativeAdrenoSha2564hashEPKhmPh"
    # The local-root link combines the USB/SMMU archive with the standalone SHA-256 object.
    # Their names suffice to do the same isolation when there is no reference kernel.
    if args.baseline and Path(args.baseline).is_file():
        baseline = set(subprocess.check_output(
            ["llvm-nm", "-gj", "--defined-only", args.baseline], text=True).splitlines())
    elif args.baseline_archive:
        if not args.baseline_archive.is_file():
            raise ValueError(f"Missing USB archive for GPU symbol isolation: {args.baseline_archive}")
        baseline = set(subprocess.check_output(
            ["llvm-nm", "-gj", "--defined-only", args.baseline_archive], text=True).splitlines())
        baseline.add(local_hash)
    else:
        print(f"  no baseline kernel at {args.baseline}: symbol isolation is left to the link")
        baseline = set()
    duplicates = {name for name in baseline if defined.get(name) == "strong"}
    if any(not name.startswith(("_ArmSmmu4K", "_Sm8750")) and name != local_hash for name in duplicates):
        raise ValueError(f"Unexpected strong GPU/base symbol overlap: {duplicates}")
    # Keep the GPU's pinned support routines separate from the active touch/UFS ABI.
    aliases = sorted(duplicates)
    rename = [flag for name in aliases for flag in ("--redefine-sym", f"{name}=_ErhaiA830{name[1:]}")]
    copied = stage / "objects"
    copied.mkdir()
    renamed = []
    for path in objects:
        output = copied / path.name
        subprocess.run(["/usr/bin/llvm-objcopy", *rename, path, output], check=True)
        renamed.append(output)
    renamed_definitions, remaining = recipe["symbols"](renamed)
    if duplicates & (set(renamed_definitions) | remaining):
        raise ValueError("Found an unisolated GPU support symbol")
    archive = stage / "libErhaiGpuInputs.a"
    subprocess.run(["llvm-ar", "--format=darwin", "rcs", archive, *renamed, obj, firmware], check=True)
    args.output.hardlink_to(archive)
    print(f"Linked {len(renamed)} GPU objects and isolated {len(aliases)} GPU support symbols")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("source", "tree", "reference", "inputs", "driver", "baseline", "output"):
        parser.add_argument(f"--{name}", type=lambda value: Path(value).resolve(), required=True)
    parser.add_argument("--baseline-archive", type=lambda value: Path(value).resolve(),
                        help="USB archive for symbol isolation if the reference kernel is absent")
    parser.add_argument("--stop-after", choices=STOP_STAGES, default="inputs",
                        help="last permitted stage of the GPU diagnostic")
    check = parser.add_mutually_exclusive_group()
    check.add_argument("--frame-check", action="store_true", help="measure an owned-buffer GPU frame copy after S8")
    check.add_argument("--scanout-check", action="store_true", help="test a temporary GPU write to the panel framebuffer after S8")
    check.add_argument("--present", action="store_true", help="enable GPU desktop frame transfer after S8")
    parser.add_argument("--dpu-probe", action="store_true", help="include the read-only Erhai display probe")
    dpu = parser.add_mutually_exclusive_group()
    dpu.add_argument("--dpu-flip-test", action="store_true", help="include the one-shot Erhai DPU flip test")
    dpu.add_argument("--dpu-pause-test", action="store_true", help="include the one-shot Erhai VBIF pause test")
    dpu.add_argument("--dpu-reflush-only", action="store_true", help="re-submit the original DPU address without stopping fetch")
    dpu.add_argument("--dpu-timing-cycle", action="store_true", help="stop and restore both DSI video timings once")
    dpu.add_argument("--dpu-identity-audit", type=lambda value: Path(value).resolve(), metavar="KERNEL_SMMU_KIT",
                     help="build an inactive Erhai display identity map against the base kernel's ArmSmmu4K ABI")
    dpu.add_argument("--dpu-identity-switch", type=lambda value: Path(value).resolve(), metavar="KERNEL_SMMU_KIT",
                     help="enable and restore the display identity map once")
    dpu.add_argument("--dpu-surface-audit", action="store_true", help="audit real display surfaces without enabling scanout")
    parser.add_argument("--dpu-test-colors", action="store_true", help="also scan out an owned test frame through the display SMMU")
    parser.add_argument("--dpu-real-surface", action="store_true", help="test one real compositor frame through the display SMMU")
    parser.add_argument("--dpu-stream", action="store_true", help="test DPU scanout from driver-owned double buffers")
    parser.add_argument("--dpu-continuous", action="store_true")
    parser.add_argument("--s9-readback", action="store_true", help="include the isolated post-registration 4 KiB check")
    parser.add_argument("--standard-gpu-permissions", action="store_true")
    parser.add_argument("--s9-color-readback", action="store_true")
    parser.add_argument("--s9-triangle-header", type=Path)
    args = parser.parse_args()
    if args.s9_triangle_header and (not args.present or args.stop_after != "fence" or args.s9_readback):
        parser.error("the triangle diagnostic requires --present --stop-after fence")
    if args.s9_color_readback and not args.s9_readback:
        parser.error("--s9-color-readback requires --s9-readback")
    if args.dpu_continuous and not args.dpu_stream:
        parser.error("--dpu-continuous requires --dpu-stream")
    if args.standard_gpu_permissions and not args.s9_readback:
        parser.error("--standard-gpu-permissions requires --s9-readback")
    if (args.dpu_flip_test or args.dpu_pause_test or args.dpu_reflush_only or
            args.dpu_timing_cycle or args.dpu_identity_audit or args.dpu_identity_switch or
            args.dpu_surface_audit) and not args.dpu_probe:
        parser.error("DPU tests require --dpu-probe")
    if args.dpu_surface_audit and not args.present:
        parser.error("--dpu-surface-audit requires the desktop presentation hook")
    if args.dpu_test_colors and not args.dpu_identity_switch:
        parser.error("--dpu-test-colors requires --dpu-identity-switch")
    if args.dpu_real_surface and (not args.dpu_identity_switch or not args.present or
                                  not args.s9_readback or args.dpu_test_colors):
        parser.error("--dpu-real-surface requires the identity switch and the S9 presentation hook")
    if args.dpu_stream and not args.dpu_real_surface:
        parser.error("--dpu-stream requires --dpu-real-surface")
    if (args.frame_check or args.scanout_check) and args.stop_after != "fence":
        parser.error("frame and scanout checks require --stop-after fence")
    if args.present and args.stop_after not in ("fence", "metal"):
        parser.error("desktop presentation hooks require --stop-after fence or metal")
    if args.s9_readback and (not args.present or args.stop_after != "metal"):
        parser.error("--s9-readback requires --present --stop-after metal")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    # A deterministic stage name keeps the compiled paths stable across builds;
    # a random temp directory leaks its name into __FILE__ strings and object bytes.
    directory = args.output.parent / ".erhai-a830-probe"
    shutil.rmtree(directory, ignore_errors=True)
    directory.mkdir()
    with contextlib.nullcontext(directory):
        build(args, Path(directory))
