// Uses the same command stream as the verified memory-to-memory test.
#include <IOKit/IOWorkLoop.h>

extern "C" {
extern volatile uint64_t native_legacy_object, native_legacy_gop_map;
extern volatile uint32_t native_legacy_stage, native_legacy_frame_count;
extern volatile uint32_t native_legacy_gop_width, native_legacy_gop_height;
}

namespace {
constexpr size_t scanoutWidth = 3392, scanoutHeight = 2400;
constexpr size_t stripRow = 1184, stripRows = 32, stride = scanoutWidth * sizeof(uint32_t);
constexpr size_t stripOffset = stripRow * stride, stripBytes = stripRows * stride;
constexpr uint64_t framePhysical = 0xfc800000;
static_assert(stripOffset % 4096 == 0 && stripBytes % 4096 == 0);
static_assert(stripOffset + stripBytes <= frameBytes);

uint32_t scanoutBackup[stripBytes / sizeof(uint32_t)];
NativeAdrenoMemory scanoutTarget;

struct ScanoutResult {
    FrameResult transfer;
    size_t matched;
    bool restored;
};

uint32_t scanoutColor(size_t word)
{
    constexpr uint32_t colors[] = {0xffff3030, 0xff30ff30, 0xff3060ff, 0xffffd030};
    return colors[(word % scanoutWidth) / (scanoutWidth / 4)];
}

IOReturn scanoutAction(OSObject *, void *context, void *, void *, void *)
{
    auto &report = *static_cast<ScanoutResult *>(context);
    auto &transfer = report.transfer;
    transfer.step = 1;
    auto *mapping = reinterpret_cast<IOMemoryMap *>(native_legacy_gop_map);
    auto *vm = g830.gpu_context.vm();
    if (!mapping || !vm || native_legacy_stage != 10 || !native_legacy_frame_count ||
        native_legacy_gop_width != scanoutWidth || native_legacy_gop_height != scanoutHeight ||
        mapping->getPhysicalAddress() != framePhysical || mapping->getLength() != frameBytes ||
        !mapping->getVirtualAddress()) return kIOReturnNotReady;
    IOMemoryDescriptor *descriptor = mapping->getMemoryDescriptor();
    if (!descriptor || descriptor->getLength() != frameBytes) return kIOReturnNotReady;

    transfer.step = 2;
    IOReturn status = frameSource.allocate(stripBytes, g830.gpu_context.outputBits(),
                                          false, stripBytes);
    if (status != kIOReturnSuccess) return status;
    status = scanoutTarget.importDevice(descriptor, stripOffset, stripBytes);
    if (status != kIOReturnSuccess) {
        frameSource.release();
        return status;
    }
    auto *source = static_cast<uint32_t *>(frameSource.mapping());
    auto *pixels = reinterpret_cast<volatile uint32_t *>(mapping->getVirtualAddress() + stripOffset);
    const size_t count = stripBytes / sizeof(uint32_t);
    for (size_t i = 0; i < count; ++i) {
        source[i] = scanoutColor(i);
        scanoutBackup[i] = pixels[i];
    }

    uint64_t sourceHandle = 0, targetHandle = 0;
    transfer.step = 3;
    status = vm->map(&frameSource, 0, sourceIova, ArmSmmu4KRead, 0, 2, &sourceHandle);
    if (status != kIOReturnSuccess) return status;
    transfer.step = 4;
    status = vm->map(&scanoutTarget, 0, destinationIova, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2, &targetHandle);
    if (status != kIOReturnSuccess) return status;
    status = submitFrameCopy(stripBytes, transfer);
    if (status != kIOReturnSuccess) return status;

    transfer.step = 7;
    __asm__ volatile("dsb sy" ::: "memory");
    for (size_t i = 0; i < count; ++i) {
        if (pixels[i] == source[i]) ++report.matched;
    }
    if (report.matched == count) IOSleep(1500);
    for (size_t i = 0; i < count; ++i) pixels[i] = scanoutBackup[i];
    __asm__ volatile("dsb sy" ::: "memory");
    report.restored = true;

    const IOReturn targetUnmap = vm->unmap(targetHandle);
    const IOReturn sourceUnmap = vm->unmap(sourceHandle);
    if (targetUnmap == kIOReturnSuccess) scanoutTarget.release();
    if (sourceUnmap == kIOReturnSuccess) frameSource.release();
    if (report.matched != count) return kIOReturnIOError;
    transfer.step = 8;
    return targetUnmap != kIOReturnSuccess ? targetUnmap : sourceUnmap;
}
}

extern "C" void erhai_gpu_scanout_probe(char *buffer, unsigned capacity)
{
    auto *display = reinterpret_cast<IOService *>(native_legacy_object);
    IOWorkLoop *loop = display && native_legacy_stage == 10 ? display->getWorkLoop() : nullptr;
    ScanoutResult report{};
    const IOReturn status = loop ? loop->runAction(scanoutAction, display, &report) : kIOReturnNotReady;
    snprintf(buffer, capacity, "SCANOUT result=0x%x step=%u fence=%u us=%llu bytes=%zu matched_pixels=%zu restored=%u\n",
             unsigned(status), report.transfer.step, report.transfer.fence, report.transfer.microseconds,
             stripBytes, report.matched, unsigned(report.restored));
}
