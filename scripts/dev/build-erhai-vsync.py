"""Stage the 13T's software refresh changes against the working Erhai display ABI."""

import argparse
import hashlib
import json
from pathlib import Path
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile


def vtable(path, macho):
    data = path.read_bytes()
    image = macho(data)
    symtab = next(offset for command, offset, _ in image["commands"] if command == 2)
    start, count, strings, _ = struct.unpack_from("<4I", data, symtab + 8)
    symbols = []
    for i in range(count):
        name, kind, _, _, address = struct.unpack_from("<IBBHQ", data, start + i * 16)
        offset = strings + name
        symbols.append((data[offset:data.index(0, offset)].decode(), address, kind))
    address = next(address for name, address, _ in symbols if name == "__ZTV19NativeLegacyDisplay")
    section = next(section for segment in image["segments"] for section in segment["sections"]
                   if section["va"] <= address < section["va"] + section["size"])
    start, count = struct.unpack_from("<2I", data, section["command_offset"] + 56)
    relocations = {}
    for i in range(count):
        offset, flags = struct.unpack_from("<2I", data, start + i * 8)
        if flags >> 27 & 1 and flags >> 28 == 0 and flags >> 25 & 3 == 3:
            relocations[section["va"] + offset] = symbols[flags & 0xffffff][0]
    entries = [relocations.get(address + 16 + i * 8) for i in range(358)]
    if not all(entries) or address + 16 + 358 * 8 in relocations:
        raise ValueError("Unexpected display vtable extent")
    undefined = subprocess.check_output(["llvm-nm", "--undefined-only", "-j", path], text=True)
    return entries, set(undefined.splitlines())


def build(tree, reference, output, stage, gpu_present=False, dpu_stream=False):
    base = tree / "build/native-legacy-display"
    source_dir = tree / "drivers/NativeMobileDisplay"
    source = stage / "NativeLegacyDisplay.cpp"
    source.write_text((source_dir / source.name).read_text())
    # The display commits leading to the 13T build. Keep the current Erhai
    # presentation path, including its existing pixel-copy and retirement code.
    patch = subprocess.check_output([
        "git", "-C", reference, "diff", "c031d882^", "c99046af", "--", source.name,
    ])
    if not patch:
        raise ValueError("Could not resolve the two upstream refresh commits")
    subprocess.run(["git", "apply", "--whitespace=nowarn", "-"], input=patch, cwd=stage, check=True)
    content = source.read_text()
    for old, new in (("if(primary && hz>60 && hz<=240)", "if(primary && hz>=60 && hz<=240)"),
                     ("if(hz<=60 || hz>240)", "if(hz<60 || hz>240)")):
        if content.count(old) != 1:
            raise ValueError("Unexpected refresh-rate validation in reference source")
        content = content.replace(old, new)
    if gpu_present:
        hooks = [
            ('extern "C" void native_legacy_copy_timing_observed(uint64_t ticks,uint64_t bytes);',
             '''
extern "C" bool erhai_gpu_present_unconfirmed();
extern "C" unsigned erhai_gpu_present(IOMemoryMap *, IOMemoryMap *, uint64_t, uint32_t, uint32_t);
'''),
            ('if(enabled!=1 || transferred || !logicalPM || !bootMapping || !primary)return;',
             '\n        if(erhai_gpu_present_unconfirmed())return;'),
            ('uint64_t stored=UINT64_MAX;',
             '''
        const unsigned gpuStatus=erhai_gpu_present(source,bootMapping,sourceStride,width,height);
        if(gpuStatus!=0) {
            shadowValid=false;
            OSSafeReleaseNULL(source);
            if(gpuStatus==1) {
                transferred=true;
                native_legacy_transfer_observed(kIOReturnSuccess,request,length);
                finishTransfer(request);
            } else {
                native_legacy_transfer_observed(kIOReturnTimeout,request,0);
            }
            return;
        }'''),
        ]
        for anchor, insertion in hooks:
            if content.count(anchor) != 1:
                raise ValueError(f"Unexpected display hook location: {anchor}")
            content = content.replace(anchor, anchor + insertion)
    if dpu_stream:
        prelink = runpy.run_path(str(tree / "kits/NativePrelink/native_prelink.py"))
        original = (tree / "build/native-prelink/native-owner-mobile-graphics-candidate.macho").read_bytes()
        original_segments = prelink["macho"](original)["segments"]
        # Slot 295, its display update call, and the IOSurface installation
        # at request +2624 to display +4952. Read these fields only on 21H461.
        for address, size, expected in (
            (0xfffffff005795b88, 44, "58824b8b6fdd7a92e87bfbfaaa3a354309489ac33ace6420111c235595846121"),
            (0xfffffff00578ad38, 32, "f52a6910912e35f58cb9e8cee6c8397f192154f604defe651f64a0e13219af8d"),
            (0xfffffff0057953b0, 208, "0c972b133a8331fea5fe081fcaba93d725ddc8354de5f394b13c7b68d20c6602"),
        ):
            offset = prelink["backed_offset"](original_segments, address, size, len(original))
            if offset is None or hashlib.sha256(original[offset:offset + size]).hexdigest() != expected:
                raise ValueError(f"Unexpected original IOSurface completion instructions at {address:#x}")
        hooks = [
            ('extern "C" bool erhai_gpu_present_unconfirmed();', '''
extern "C" bool erhai_dpu_stream_expired();
extern "C" bool erhai_dpu_stream_stop(const char *);
extern "C" bool erhai_dpu_stream_wants_frame();
extern "C" volatile uint64_t native_legacy_object;
extern "C" uint64_t erhai_dpu_trace_entry(uint32_t *);
extern "C" void erhai_dpu_trace_validated(uintptr_t, bool, uint64_t, uint32_t);
extern "C" void erhai_dpu_trace_processing(uintptr_t);
extern "C" void erhai_dpu_trace_mapping(uintptr_t, bool);
extern "C" void erhai_dpu_trace_offered(uintptr_t);
extern "C" void erhai_dpu_trace_flipped(uintptr_t);
extern "C" bool erhai_dpu_trace_completed(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
'''),
            ('        if(!request || !isValidated(request))return;', '''
        const auto traceRequest=reinterpret_cast<uintptr_t>(request);
        const bool tryDpu=erhai_dpu_stream_wants_frame();
        if(tryDpu)erhai_dpu_trace_processing(traceRequest);'''),
            ('        if(!surface) {', '''
            if(!erhai_dpu_stream_stop("blank"))return;
'''),
        ]
        for anchor, insertion in hooks:
            if content.count(anchor) != 1:
                raise ValueError(f"Unexpected DPU stream hook: {anchor}")
            content = content.replace(anchor, anchor + insertion)
        trace_hooks = [
            ('    bool validateSwap(const OriginalLegacySwapRequest *request) override {',
             '''    bool validateSwap(const OriginalLegacySwapRequest *request) override {
        uint32_t touchSequence=0;
        const uint64_t entered=primary && request ? erhai_dpu_trace_entry(&touchSequence) : 0;'''),
            ('        IOMemoryMap *source=memory->map(kIOMapAnywhere|kIOMapReadOnly);',
             '''        if(tryDpu)erhai_dpu_trace_mapping(traceRequest,false);
        IOMemoryMap *source=memory->map(kIOMapAnywhere|kIOMapReadOnly);
        if(tryDpu)erhai_dpu_trace_mapping(traceRequest,true);'''),
            ('        const unsigned gpuStatus=erhai_gpu_present(source,bootMapping,sourceStride,width,height);',
             '''        if(tryDpu)erhai_dpu_trace_offered(traceRequest);
        const unsigned gpuStatus=tryDpu ?
            erhai_gpu_present(source,bootMapping,sourceStride,width,height) : 0;'''),
            ('            if(gpuStatus==1) {', '''            if(gpuStatus==1) {
                erhai_dpu_trace_flipped(traceRequest);'''),
            ('    void finishTransfer(const OriginalLegacySwapRequest *request,bool force=false) {',
             '    void finishTransfer(const OriginalLegacySwapRequest *request,bool force=false,bool sampleLayer=false) {'),
            ('            IOMobileFramebufferLegacy::completeCurrentSwap();',
             '''            const auto traceRequest=reinterpret_cast<uintptr_t>(request);
            constexpr size_t requestLayerZero=2624, displayedLayerZero=4952;
            const auto *displayBytes=reinterpret_cast<const unsigned char *>(this);
            uintptr_t offeredSurface=0, previousSurface=0, displayedSurface=0;
            if(sampleLayer) {
                memcpy(&offeredSurface,reinterpret_cast<const unsigned char *>(request)+requestLayerZero,sizeof(offeredSurface));
                memcpy(&previousSurface,displayBytes+displayedLayerZero,sizeof(previousSurface));
            }
            IOMobileFramebufferLegacy::completeCurrentSwap();
            if(sampleLayer)memcpy(&displayedSurface,displayBytes+displayedLayerZero,sizeof(displayedSurface));
            const bool layerMatched=primary && erhai_dpu_trace_completed(traceRequest,offeredSurface,previousSurface,displayedSurface);'''),
            ('            native_legacy_retirement_observed(this);',
             '''            native_legacy_retirement_observed(this);
            if(sampleLayer) {
                if(!offeredSurface || !layerMatched) {
                    if(!erhai_dpu_stream_stop("layer"))return;
                } else if(erhai_dpu_stream_expired() && !erhai_dpu_stream_stop(nullptr))return;
            }'''),
            ('        native_legacy_swap_validation_observed(accepted,reason,request,surface);return accepted;',
             '''        if(primary && request)erhai_dpu_trace_validated(reinterpret_cast<uintptr_t>(request),accepted,entered,touchSequence);
        native_legacy_swap_validation_observed(accepted,reason,request,surface);return accepted;'''),
        ]
        for anchor, replacement in trace_hooks:
            if content.count(anchor) != 1:
                raise ValueError(f"Unexpected DPU request timing hook: {anchor}")
            content = content.replace(anchor, replacement)
        scan_start = "        // The two content scans read every pixel again;"
        scan_after = "        if(!native_legacy_prepare_scanout()) {\n            OSSafeReleaseNULL(source);"
        cpu_copy_start = "        {\n            // Store only what changed"
        if any(content.count(anchor) != 1 for anchor in (scan_start, scan_after, cpu_copy_start)):
            raise ValueError("Unexpected location of display content scans")
        scan_begin = content.index(scan_start)
        scan_end = content.index(scan_after, scan_begin)
        scan_body = "".join("    " + line for line in content[scan_begin:scan_end].splitlines(keepends=True))
        # Full-frame content inspection is optional, including during CPU boot.
        # The primary display workloop owns this cached diagnostic setting.
        scan_body = (
            "            static int scanEnabled=-1;\n"
            "            if(scanEnabled<0) {\n"
            "                unsigned enabled=0;\n"
            "                PE_parse_boot_argn(\"erhai-frame-scan\",&enabled,sizeof(enabled));\n"
            "                scanEnabled=(enabled==1);\n"
            "            }\n"
            "            if(!scanEnabled)return;\n" + scan_body
        )
        content = content[:scan_begin] + (
            "        auto scanFrame=[&] {\n" + scan_body + "        };\n"
            "        if(!tryDpu)scanFrame();\n"
        ) + content[scan_end:]
        content = content.replace(cpu_copy_start, "        if(tryDpu)scanFrame();\n" + cpu_copy_start)
        dpu_start = content.index("        const unsigned gpuStatus=tryDpu ?")
        fallback_scan = content.index("        if(tryDpu)scanFrame();")
        dpu_exit = content.index("            return;\n        }", dpu_start)
        if not dpu_start < dpu_exit < fallback_scan:
            raise ValueError("DPU frames must bypass the fallback content scan")
        power = "        if(!logicalPM)return IOMobileFramebufferLegacy::setPowerState(ordinal,device);"
        stop = "    void stop(IOService *provider) override {"
        contents = [
            (power, '\n        if(!ordinal && primary && !erhai_dpu_stream_stop("power"))return kIOReturnBusy;'),
            (stop, '\n        if(primary)erhai_dpu_stream_stop("stop");'),
            ('    // Called by the GPU client', '''    void expireDpuStream() {
        if(!primary || !erhai_dpu_stream_expired())return;
        // A swap may have arrived while the expiry worker was waiting on the gate.
        const auto *pending=pendingSwapRequest();
        if(pending && !transferred && isValidated(pending)) {
            kickSwapQueue();
            if(!erhai_dpu_stream_expired())return;
        }
        if(erhai_dpu_stream_stop(nullptr))kickSwapQueue();
    }
    // Called by the GPU client'''),
        ]
        for index, (anchor, insertion) in enumerate(contents):
            if content.count(anchor) != 1:
                raise ValueError(f"Unexpected DPU stream lifecycle hook: {anchor}")
            content = content.replace(anchor, anchor + insertion if index < 2 else insertion)
        completion = '''                finishTransfer(request);
            } else {
                native_legacy_transfer_observed(kIOReturnTimeout,request,0);'''
        if content.count(completion) != 1:
            raise ValueError("Unexpected DPU completion point")
        content = content.replace(completion, completion.replace("finishTransfer(request)", "finishTransfer(request,true,true)"))
        content += '''
extern "C" bool erhai_dpu_copy_back(IOMemoryMap *target, const void *source, uint64_t bytes,
                                     uint64_t stride, uint32_t width, uint32_t height)
{
    PE_Video video={};
    if(PE_current_console(&video) || video.v_baseAddr!=target->getPhysicalAddress() ||
       video.v_width!=width || video.v_height!=height || video.v_depth!=32 || video.v_rotate)
        return false;
    const bool copied=native_legacy_copy_pixels(
        reinterpret_cast<volatile void *>(target->getVirtualAddress()), target->getLength(),
        video.v_rowBytes, source, bytes, stride, width, height);
    if(copied)__asm__ volatile("dsb sy" ::: "memory");
    return copied;
}

extern "C" void erhai_dpu_stream_tick_display()
{
    auto *display=reinterpret_cast<NativeLegacyDisplay *>(native_legacy_object);
    auto *loop=display?display->getWorkLoop():nullptr;
    if(!loop)return;
    loop->runAction([](OSObject *owner,void *,void *,void *,void *)->IOReturn {
        static_cast<NativeLegacyDisplay *>(owner)->expireDpuStream();
        return kIOReturnSuccess;
    },display);
}
'''
    source.write_text(content)

    obj = stage / "NativeLegacyDisplay.o"
    command = []
    args = iter(json.loads((base / "compile-command.json").read_text()))
    baseline_source = source_dir / source.name
    for argument in args:
        if argument == str(baseline_source):
            command.append(str(source))
        elif argument == "-o":
            next(args)
            command += ["-o", str(obj)]
        elif argument in ("-MJ", "-MF", "-MT", "-MQ"):
            next(args)
        elif argument not in ("-MD", "-MMD", "-MP"):
            command.append(argument)
    if str(source) not in command or str(obj) not in command:
        raise ValueError("Compile recipe has unexpected source or object paths")
    command += ["-I", str(source_dir)]
    recipe = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
    record = json.loads(recipe.read_text().strip().rstrip(","))
    subprocess.run(command, cwd=record["directory"], check=True)

    sys.path.insert(0, str(tree / "kits/NativePrelink"))
    macho = runpy.run_path(str(tree / "kits/NativePrelink/native_prelink.py"))["macho"]
    old_slots, old_imports = vtable(base / obj.name, macho)
    new_slots, new_imports = vtable(obj, macho)
    changed = [i for i, (old, new) in enumerate(zip(old_slots, new_slots)) if old != new]
    if changed != [301] or "NativeLegacyDisplay20getRefreshAttributes" not in new_slots[301]:
        raise ValueError(f"Unexpected change to inherited display methods: {changed}")
    old_family = {name for name in old_imports if "25IOMobileFramebufferLegacy" in name}
    new_family = {name for name in new_imports if "25IOMobileFramebufferLegacy" in name}
    # With -fapple-kext a qualified base call can dispatch through the
    # original class vtable. The displaced slot is the sole permitted removal.
    if new_family | {old_slots[301]} != old_family:
        raise ValueError(f"Original framebuffer bindings changed: {old_family ^ new_family}")
    bindings = json.loads((base / "build-report.json").read_text())["bindings"]
    if any(symbol not in new_imports or symbol not in bindings for symbol in (
            "_native_legacy_vsync_notify", "_native_legacy_set_refresh_properties")):
        raise ValueError("Missing qualified refresh binding")
    if gpu_present and not {"_erhai_gpu_present", "_erhai_gpu_present_unconfirmed"} <= new_imports:
        raise ValueError("Missing GPU frame transfer hooks")

    late = stage / "NativeLegacyDisplay.late.o"
    subprocess.run([sys.executable, Path(__file__).with_name("build-erhai-display.py"), "--objcopy",
                    "--remove-section=__DATA,__mod_init_func",
                    "--globalize-symbol=__GLOBAL__sub_I_NativeLegacyDisplay.cpp", obj, late], check=True)
    archive = stage / "libNativeLegacyDisplay.late.a"
    shutil.copyfile(base / archive.name, archive)
    subprocess.run(["llvm-ar", "--format=darwin", "r", archive, late], check=True)
    output.hardlink_to(archive)
    print("Verified 358 display vtable entries, with slot 301 the only override added.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("tree", "reference", "output"):
        parser.add_argument(f"--{name}", type=lambda value: Path(value).resolve(), required=True)
    parser.add_argument("--gpu-present", action="store_true")
    parser.add_argument("--dpu-stream", action="store_true")
    args = parser.parse_args()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".erhai-vsync-", dir=args.output.parent) as folder:
        build(args.tree, args.reference, args.output, Path(folder), args.gpu_present or args.dpu_stream,
              args.dpu_stream)


if __name__ == "__main__":
    main()
