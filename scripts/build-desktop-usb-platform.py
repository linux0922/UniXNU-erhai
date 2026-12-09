#!/usr/bin/env python3
"""Qualify the original USB ABI and build the remaining desktop USB companion objects."""

import hashlib
import json
import runpy
import shutil
import struct
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
SOURCE = REPO / "baseline/desktop/usb"


class OriginalImage:
    slide = 0x1000000

    def __init__(self, path, prelink):
        self.prelink = prelink
        self.data = path.read_bytes()
        self.sha256 = hashlib.sha256(self.data).hexdigest()
        if self.sha256 != "f18b4df865405f2a287b84977d7aca745e056d656d9fc9df1662970ce2969de7":
            raise ValueError("Require the pinned 21H461 original kernelcache")
        self.image = prelink["macho"](self.data)
        self.names = {name: address - self.slide for address, names in
                      prelink["exports"](self.data, self.image).items() for name in names}

    def read(self, address, size):
        offset = self.prelink["backed_offset"](
            self.image["segments"], address + self.slide, size, len(self.data))
        return self.data[offset:offset + size]

    def pointers(self, address, count):
        return tuple(value - self.slide if value else 0
                     for value in struct.unpack(f"<{count}Q", self.read(address, count * 8)))


def require(value, message):
    if not value:
        raise ValueError(message)


def qualify(original):
    table = original.pointers(0xfffffff005ef3710, 267)
    service = original.pointers(original.names['__ZTV9IOService'] + 16, 168)
    require(all(table) and original.read(0xfffffff005ef3710 + 267 * 8, 24) == bytes(24), 'USB vtable extent')
    require([i for i, value in enumerate(table) if value == original.names['___cxa_pure_virtual']] ==
            [179, 255, 256, 257, 258, 264, 265], 'USB abstract methods')
    require([i for i in range(168) if table[i] != service[i]] == [0,1,7,14,21,44,76,86,87,111,117], 'USB IOService overrides')
    witnesses = {
        0xfffffff0055420b4: 'fd7bbfa9fd030091955c0094884d00b008411c91080000f9fd7bc1a8c0035fd6',
        0xfffffff0055420d4: '925c0014',
        0xfffffff0055420e0: '20af00f000400091c0035fd6',
        0xfffffff00555a250: '601a01f9e00700b4080040f9083d40f900013fd6601e01f9',
        0xfffffff005543b50: '081c41f9024921b8c0035fd6',
        0xfffffff00555aa3c: 'e880ff9000d5c13d0004893dc0035fd6',
        0xfffffff00518285c: '004440f9080040f9067540f90100009021102291020080d2030080d2040080d2050080d2c0001fd6',
        0xfffffff005181f14: '004440f9400100b4080040f9067540f90100009021103d91020080d2030080d2040080d2050080d2c0001fd6c0035fd6',
        0xfffffff00554aa04: '682247399401003448070034682264b9',
        0xfffffff00554b0d4: '680240f9080544f9e00313aa00013fd6140080527f220739a5000014',
        0xfffffff00554451c: 'ff0302d1fa6703a9f85f04a9f65705a9f44f06a9fd7b07a9fdc30191f30301aaf40300aa390440f9280040b909791f53',
    }
    # Field accesses and constructors are checked in addition to the image hash and vtable slots.
    for address, expected in witnesses.items():
        require(original.read(address, len(bytes.fromhex(expected))).hex() == expected, f'USB ABI witness {address:#x}')
    require(table[263] == 0xfffffff00554dbd4 and original.read(0xfffffff0045709a9,16) == b'controllerReset\0', 'USB reset method')
    require([table[i] for i in (177,204,205,227)] ==
            [0xfffffff00554a898,0xfffffff00518285c,0xfffffff005181f14,0xfffffff00554451c] and
            original.read(0xfffffff00456f00c,8) == b'ioGated\0', 'USB cable methods and inherited transfer slot')
    info = next(s for s in original.image['segments'] if s['name'] == '__PRELINK_INFO')
    metadata = original.prelink["unserialize_xml"](original.read(info['va'] - original.slide,info['filesize']))
    family, = [e for e in metadata['_PrelinkInfoDictionary'] if e['CFBundleIdentifier'] == 'com.apple.iokit.IOUSBDeviceFamily']
    config = family['IOKitPersonalities']['Configuration-standardBringup']
    require(config['IOPropertyMatch'] == {'ConfigurationType':'standardBringup'} and
            config['DeviceDescription']['ConfigurationDescriptors'][0]['Interfaces'] == ['AppleUSBMux'], 'USBMux configuration')
    return table, service


def header(out):
    text = '''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated only after exact 21H461 image and field qualification.
#pragma once
#include <IOKit/IOService.h>
class AppleUSBXDCI : public IOService {
 OSDeclareAbstractStructors(AppleUSBXDCI)
 unsigned char originalPrivate[0x2440-sizeof(IOService)];
public:
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 bool willTerminate(IOService *,IOOptionBits) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn callPlatformFunction(const OSSymbol *,bool,void *,void *,void *,void *) override;
'''
    methods = {177:'IOReturn goOnBus(bool)', 179:'bool keepConfigurations()=0',
               204:'void cableConnect()', 205:'void cableDisconnect()', 255:'bool transportActive()=0',
               256:'IOReturn powerOn()=0', 257:'IOReturn powerOff()=0', 258:'void parameters()=0',
               263:'IOReturn controllerReset()', 264:'void periodicStart()=0', 265:'void periodicStop()=0'}
    for slot in range(168,267):
        text += ' virtual ' + methods.get(slot, f'void opaque{slot}()') + ';\n'
    text += '};\nstatic_assert(sizeof(AppleUSBXDCI)==0x2440,"Original USB instance extent");\n'
    (out / 'OriginalUsbXdciABI.h').write_text(text)


def apply_source_patch(stage, source, name):
    stage.mkdir(parents=True, exist_ok=True)
    target = stage / source.name
    target.write_bytes(source.read_bytes().replace(b"\r\n", b"\n"))
    apply_patch(stage, name)
    return target


def apply_patch(stage, name):
    subprocess.run(["patch", "--batch", "--forward", "--fuzz=0", "-p1", "-i", SOURCE / name],
                   cwd=stage, check=True)


def usb_slots(path, prelink):
    raw = path.read_bytes()
    image = prelink["macho"](raw)
    symtab = next(at for command, at, _ in image["commands"] if command == 2)
    start, count, strings, _ = struct.unpack_from("<4I", raw, symtab + 8)
    symbols = []
    for index in range(count):
        name, kind, _, _, address = struct.unpack_from("<IBBHQ", raw, start + index * 16)
        offset = strings + name
        symbols.append((raw[offset:raw.index(b"\0", offset)].decode(), address, kind))
    vtable = next(address for name, address, _ in symbols if name == "__ZTV13PaganiUsbXdci")
    relocs = {}
    for segment in image["segments"]:
        for section in segment["sections"]:
            if not section["va"] <= vtable < section["va"] + section["size"]:
                continue
            offset, count = struct.unpack_from("<II", raw, section["command_offset"] + 56)
            for index in range(count):
                at, flags = struct.unpack_from("<II", raw, offset + index * 8)
                if flags >> 27 & 1 and flags >> 28 == 0 and flags >> 25 & 3 == 3:
                    relocs[section["va"] + at] = symbols[flags & 0xffffff][0]
    slots = [relocs.get(vtable + 16 + index * 8) for index in range(267)]
    require(all(slots) and vtable + 16 + 267 * 8 not in relocs, "USB vtable size changed")
    return symbols, slots


def build_controller(args, stage, output, helper, cxx, rpmh):
    tool = args.tree / "kits/NativePrelink/native_prelink.py"
    prelink = runpy.run_path(str(tool))
    original = OriginalImage(args.kernelcache, prelink)
    table, service = qualify(original)
    usb = stage / "PaganiUsb"
    usb.mkdir()
    progress = stage / "BootProgress"
    progress.mkdir()
    shutil.copyfile(SOURCE / "PeripheralStatus.h", progress / "PeripheralStatus.h")
    source = usb / "PaganiUsb.cpp"
    shutil.copyfile(SOURCE / source.name, source)
    header(usb)
    includes = (SOURCE, rpmh, args.tree / ".cache/xnu-work/osfmk")
    flags = [*(f"-I{path}" for path in includes), "-mgeneral-regs-only",
             *helper["WARNINGS"], "-Wno-missing-field-initializers"]
    obj = helper["compile_one"](cxx, source, usb / "PaganiUsb.o", flags)
    symbols, slots = usb_slots(obj, prelink)
    bindings = {
        "__ZN12AppleUSBXDCIC2EPK11OSMetaClass": 0xfffffff0055420b4,
        "__ZN12AppleUSBXDCID2Ev": 0xfffffff0055420d4,
        "__ZN12AppleUSBXDCI10gMetaClassE": 0xfffffff006b29010,
        "__ZTV12AppleUSBXDCI": 0xfffffff005ef3700,
        "__ZN12AppleUSBXDCI15controllerResetEv": table[263],
        "__ZN12AppleUSBXDCI7goOnBusEb": table[177],
    }
    own = []
    for index, name in enumerate(slots):
        if name.startswith(("__ZN13PaganiUsbXdci", "__ZNK13PaganiUsbXdci")):
            own.append(index)
        elif "12AppleUSBXDCI" in name:
            require(index not in (179, 255, 256, 257, 258, 264, 265), "USB inherited an abstract slot")
            bindings[name] = table[index]
        else:
            require(index < 168 and table[index] == service[index] == original.names.get(name),
                    f"USB inherited slot {index} changed")
    require(own == [0, 1, 7, 86, 177, 179, 255, 256, 257, 258, 263, 264, 265],
            "USB controller overrides changed")
    imported = sorted({name for name, _, kind in symbols if kind == 1 and "12AppleUSBXDCI" in name})
    require(set(imported) <= bindings.keys(), f"Unknown USB imports: {set(imported) - bindings.keys()}")
    assembly = usb / "usb-bindings.S"
    assembly.write_text("".join(f".globl {n}\n.set {n}, {bindings[n]:#x}\n" for n in imported))
    subprocess.run([args.clang, "-target", "arm64-apple-ios17.0", "-c", assembly,
                    "-o", output / "usb-bindings.o"], check=True)
    late = output / "PaganiUsb.late.o"
    subprocess.run(["llvm-objcopy", "--remove-section=__DATA,__mod_init_func", obj, late], check=True)
    require(helper["text"](obj) == helper["text"](late), "USB late registration changed instructions")


def build(args, output, stage, helper, cxx, cc):
    stage.mkdir()
    rpmh = stage / "rpmh"
    rpmh.mkdir()
    platform = REPO / "drivers/Adreno830/platform/sm8750"
    for name in ("Sm8750Rpmh.c", "Sm8750Rpmh.h"):
        shutil.copyfile(platform / name, rpmh / name)
    apply_patch(rpmh, "Sm8750Rpmh.patch")
    subprocess.run([args.clang, "--target=arm64-apple-ios17.0", "-ffreestanding",
                    "-fno-stack-protector", "-mgeneral-regs-only", "-O2", "-c",
                    rpmh / "Sm8750Rpmh.c", "-o", output / "Sm8750Rpmh.o"], check=True)

    cpu = apply_source_patch(stage / "cpu", args.tree / "drivers/ArmCpu/ArmCpu.cpp", "ArmCpu.patch")
    record_path = args.tree / ("build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
                               "/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")
    record = json.loads(record_path.read_text().strip().rstrip(","))
    builder = runpy.run_path(str(args.tree / "scripts/build-arm-platform.py"))
    command = builder["compile_command"](record, cpu, output / "ArmCpu.o")
    subprocess.run([*command, "-I", str(SOURCE)], cwd=record["directory"], check=True)

    hid = apply_source_patch(stage / "hid", args.tree / "drivers/NativeHidInput/NativeHidInput.cpp",
                             "NativeHidInput.patch")
    hid_build = args.tree / "build/native-hid-input"
    display = runpy.run_path(str(REPO / "scripts/dev/build-display-archive.py"))
    record = json.loads((hid_build / "compile-command.json").read_text())
    hid_object = stage / "NativeHidInput.o"
    includes = ["-I", str(hid_build), "-I", str(record_path.parent)]
    display["run"](display["rewrite"](record, hid, hid_object, includes), cwd=hid_build)
    display["stage_late"]("llvm-objcopy", hid_object, output / "NativeHidInput.late.o",
                          "__GLOBAL__sub_I_NativeHidInput.cpp")
    shutil.copyfile(hid, output / hid.name)

    flags = [*helper["WARNINGS"], "-mgeneral-regs-only"]
    helper["compile_one"](cc, REPO / "baseline/drivers/BootProgress/BootWatchdogPolicy.c",
                          output / "BootWatchdogPolicy.o", flags)
    helper["compile_one"](cc, SOURCE / "xnu_crypto.c", output / "xnu_crypto.o",
                          [*flags, "-I", str(args.tree / "kits/VerifiedRoot/include"),
                           "-I", str(args.tree / "build/corecrypto-2023/include")])
    build_controller(args, stage, output, helper, cxx, rpmh)


