// Diagnostic-only boot. The accelerator has not been published and owns no clients.
#include "ErhaiA830Triangle.h"
#include "erhai-a830-triangle-pixels.h"

namespace {
using namespace ErhaiA830Triangle;
constexpr size_t triangleBufferCount = sizeof(buffers) / sizeof(buffers[0]);
NativeAdrenoMemory triangleMemory[triangleBufferCount];
uint64_t triangleMappings[triangleBufferCount];
uint32_t verifiedTriangle[pixelBytes / sizeof(uint32_t)];
NativeAdrenoSubmitBuffer triangleCommand;
NativeAdrenoMemory *triangleReadback, *triangleConstants;
constexpr uint64_t constantsBufferIova = 0x20037000;
constexpr size_t constantsOffset = 0x38;

struct TriangleReport {
    unsigned stage, mapped, completed, copied;
    uint32_t fence;
    uint64_t gpuUs, copyUs;
    ErhaiTrianglePixels pixels;
};
TriangleReport triangleReport;
IOReturn triangleStatus = kIOReturnNotReady;

IOReturn prepareTriangle(TriangleReport &result)
{
    result.stage = 1;
    auto *vm = g830.gpu_context.vm();
    const auto *board = g830.board;
    if (g830.published || !vm || !board || g830.ring.poisoned())
        return kIOReturnNotReady;
    // The capture's shader and tiled image layout depend on this device profile.
    if (board->chip_id != 0x44050001u || board->highest_bank_bit != 16 || board->ubwc_mode != 5)
        return kIOReturnUnsupported;

    result.stage = 2;
    auto status = g830.submit.attach(vm, &g830.ring);
    if (status != kIOReturnSuccess) return status;
    for (size_t i = 0; i < triangleBufferCount; ++i) {
        const auto &input = buffers[i];
        auto &memory = triangleMemory[i];
        result.stage = 3;
        status = memory.allocate(input.bytes, g830.gpu_context.outputBits(), false, input.bytes);
        if (status != kIOReturnSuccess) return status;
        memset(memory.mapping(), 0, input.bytes);
        if (input.wordCount) memcpy(memory.mapping(), input.data, input.wordCount * sizeof(uint32_t));
        status = memory.publishForDevice(0, input.bytes, true);
        if (status != kIOReturnSuccess) return status;
        result.stage = 4;
        status = vm->map(&memory, 0, input.iova, ArmSmmu4KRead | ArmSmmu4KWrite,
                         0, 2, &triangleMappings[i]);
        if (status != kIOReturnSuccess) return status;
        ++result.mapped;
        if (input.iova == root)
            triangleCommand = {triangleMappings[i], root, rootWords * sizeof(uint32_t)};
        if (input.iova == readback && input.bytes == pixelBytes) triangleReadback = &memory;
        if (input.iova == constantsBufferIova && input.wordCount >= constantsOffset / 4 + 4) {
            const auto *rgba = input.data + constantsOffset / 4;
            // Pinned capture: a four-word write to SP_SHARED_CONSTANT_GFX.
            if (rgba[-1] != 0x40ab3004u || rgba[0] != 0x3f800000u || rgba[1] != 0x3f000000u ||
                rgba[2] != 0u || rgba[3] != 0x3f800000u)
                return kIOReturnBadArgument;
            triangleConstants = &memory;
        }
    }
    return triangleCommand.handle && triangleReadback && triangleConstants ?
           kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn drawTriangle(TriangleReport &result)
{
    constexpr uint32_t diagnosticContext = 1;
    constexpr uint32_t fenceTimeoutUs = 100000;
    const bool green = result.completed % 2;
    result.stage = 5;
    auto *rgba = static_cast<uint32_t *>(triangleConstants->mapping()) + constantsOffset / 4;
    rgba[0] = green ? 0 : 0x3f800000u;
    rgba[1] = green ? 0x3f800000u : 0x3f000000u;
    // NativeAdrenoMemory publishes complete 4 KiB pages.
    auto status = triangleConstants->publishForDevice(0, 4096, true);
    if (status != kIOReturnSuccess) return status;
    memset(triangleReadback->mapping(), 0x5a, pixelBytes);
    status = triangleReadback->publishForDevice(0, pixelBytes, true);
    if (status != kIOReturnSuccess) return status;
    const uint64_t start = nowUs();
    status = g830.submit.submit(&triangleCommand, 1, 0, &result.fence, nullptr,
                                 diagnosticContext, NativeAdrenoRingSourceKernel);
    if (status != kIOReturnSuccess || !result.fence)
        return status != kIOReturnSuccess ? status : kIOReturnIOError;
    result.stage = 6;
    status = g830.submit.wait(result.fence, &g830.clock, fenceTimeoutUs);
    if (status != kIOReturnSuccess) return status;
    const uint64_t elapsed = nowUs() - start;
    result.stage = 7;
    status = triangleReadback->acquireDeviceWrites(0, pixelBytes);
    if (status != kIOReturnSuccess) return status;
    const auto *pixels = static_cast<const volatile uint32_t *>(triangleReadback->mapping());
    result.pixels = countErhaiTrianglePixels(pixels, green);
    if (!result.pixels.valid()) return kIOReturnIOError;
    for (size_t i = 0; i < sizeof(verifiedTriangle) / sizeof(verifiedTriangle[0]); ++i)
        verifiedTriangle[i] = pixels[i];
    result.gpuUs += elapsed;
    ++result.completed;
    // Keep the mappings alive for this boot, including state used by context
    // ambles. The diagnostic never hands the GPU or its address space to clients.
    result.stage = 8;
    return kIOReturnSuccess;
}

IOReturn trianglePreviewAction(OSObject *, void *, void *, void *, void *)
{
    auto *mapping = reinterpret_cast<IOMemoryMap *>(native_legacy_gop_map);
    if (!mapping || native_legacy_stage != 10 ||
        native_legacy_gop_width != scanoutWidth || native_legacy_gop_height != scanoutHeight ||
        mapping->getPhysicalAddress() != framePhysical || mapping->getLength() != frameBytes ||
        !mapping->getVirtualAddress()) return kIOReturnNotReady;
    constexpr size_t x0 = 24, y0 = 172, side = 64, scale = 4;
    static_assert(x0 + side * scale <= scanoutWidth && y0 + side * scale <= scanoutHeight);
    auto *scanout = reinterpret_cast<volatile uint32_t *>(mapping->getVirtualAddress());
    for (size_t y = 0; y < side * scale; ++y) {
        auto *line = scanout + (y0 + y) * scanoutWidth + x0;
        for (size_t x = 0; x < side * scale; ++x) {
            const uint32_t pixel = erhaiTrianglePreviewPixel(verifiedTriangle[(y / scale) * side + x / scale]);
            if (line[x] != pixel) line[x] = pixel;
        }
    }
    __asm__ volatile("dsb oshst" ::: "memory");
    return kIOReturnSuccess;
}
}

extern "C" void erhai_gpu_s9_triangle(char *buffer, unsigned capacity, char *batch, unsigned batchCapacity)
{
    auto &result = triangleReport;
    if (!result.stage) triangleStatus = prepareTriangle(result);
    if (triangleStatus == kIOReturnSuccess) {
        triangleStatus = drawTriangle(result);
        if (triangleStatus == kIOReturnSuccess) {
            auto *display = reinterpret_cast<IOService *>(native_legacy_object);
            IOWorkLoop *loop = display ? display->getWorkLoop() : nullptr;
            const uint64_t start = nowUs();
            triangleStatus = loop ? loop->runAction(trianglePreviewAction, display) : kIOReturnNotReady;
            if (triangleStatus == kIOReturnSuccess) {
                result.copyUs += nowUs() - start;
                ++result.copied;
            } else {
                result.stage = 9;
            }
        }
    }
    snprintf(buffer, capacity, "A830 3D rc=%x s=%u m=%u f=%u C=%u B=%u X=%u",
             unsigned(triangleStatus), result.stage, result.mapped, result.fence,
             result.pixels.foreground, result.pixels.blue, result.pixels.other);
    snprintf(batch, batchCapacity, "GPU %u GOP %u avg us %llu/%llu",
             result.completed, result.copied,
             result.completed ? result.gpuUs / result.completed : 0,
             result.copied ? result.copyUs / result.copied : 0);
}
