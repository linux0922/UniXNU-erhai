#include "ArmSmmu4KContext.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/task.h>

namespace {
constexpr uint64_t splashBase = 0xfc800000, splashBytes = 0x2b00000;
constexpr uint64_t tablePage = 4096, tableCapacity = 48;
constexpr uint64_t outputLimit = 1ull << 36;
constexpr uint64_t descriptorAddress = (outputLimit - 1) & ~(tablePage - 1);

bool displayBankExclusive(const volatile uint8_t *smmu)
{
    if (dpuRead(smmu, 0x20) != 0x4c017e84 || dpuRead(smmu, 0x24) != 0x60000053 ||
        dpuRead(smmu, 0x28) != 0x5111 || (dpuRead(smmu, 0) & ((1u << 3) | 1u)) ||
        dpuRead(smmu, 0x80c) != 0x80020800 || dpuRead(smmu, 0xc0c) != 3 ||
        dpuRead(smmu, 0x100c) != 0x1f000 || dpuRead(smmu, 0x180c) != 1 ||
        (dpuRead(smmu, 0x83000) & 1u)) return false;
    for (unsigned slot = 0; slot < 132; ++slot) {
        if (slot == 3) continue;
        const auto stream = dpuRead(smmu, 0x800 + 4 * slot);
        const auto route = dpuRead(smmu, 0xc00 + 4 * slot);
        if (!(stream & (1u << 31))) continue;
        const uint32_t wildcard = (stream >> 16) & 0x7fff;
        if ((route & 0x300ff) == 3 || !((stream ^ 0x800) & 0x7fff & ~wildcard) ||
            !((stream ^ 0x802) & 0x7fff & ~wildcard)) return false;
    }
    return true;
}

uint64_t identityLeaf(const uint64_t *tables, const ArmSmmu4KResult &result, uint64_t iova)
{
    size_t page = 0;
    for (unsigned level = result.start_level; level <= 3; ++level) {
        const uint64_t entry = tables[page * 512 + ((iova >> (12 + 9 * (3 - level))) & 511)];
        if ((entry & 3) != 3) return 0;
        if (level == 3) return entry;
        const auto physical = entry & descriptorAddress;
        if (physical < result.root_physical) return 0;
        page = (physical - result.root_physical) / tablePage;
        if (page >= result.table_pages) return 0;
    }
    return 0;
}
}

#ifdef ERHAI_DPU_IDENTITY_SWITCH
#include "NativeAdrenoMemory.h"
#include "erhai-dpu-identity-switch.inc"

#ifdef ERHAI_DPU_TEST_COLORS
namespace {
constexpr uint32_t colorAddress = 0x40000000;
constexpr size_t colorBytes = (flipWidth * flipHeight * sizeof(uint32_t) + 16383) & ~size_t(16383);
NativeAdrenoMemory colorPages;

IOReturn prepareColorPages()
{
    const auto status = colorPages.allocate(colorBytes, 36, false, colorBytes);
    if (status != kIOReturnSuccess) return status;
    auto *pixels = static_cast<uint32_t *>(colorPages.mapping());
    if (!pixels || colorPages.bytes() != colorBytes) return kIOReturnUnsupported;
    constexpr uint32_t colors[] = {0xfffa382f, 0xff38d55a, 0xff2878ff, 0xffffd533};
    for (size_t y = 0; y < flipHeight; ++y)
        for (size_t x = 0; x < flipWidth; ++x)
            pixels[y * flipWidth + x] = (y >= 1152 && y < 1248) ? 0xfff0f0f0 : colors[x / (flipWidth / 4)];
    return colorPages.publishForDevice(0, colorBytes, false);
}

bool appendColorRanges(ArmSmmu4KRange *ranges, size_t count)
{
    size_t covered = 0;
    for (size_t index = 0; index < count; ++index) {
        const auto &span = colorPages.spans()[index];
        if (span.offset != covered || !span.bytes || span.bytes > colorBytes - covered ||
            (span.physical | span.bytes) & (tablePage - 1) || span.physical < (1ull << 32) ||
            span.physical > outputLimit - span.bytes) return false;
        ranges[index] = {colorAddress + covered, span.physical, span.bytes, ArmSmmu4KRead, 0, 2};
        covered += span.bytes;
    }
    return covered == colorBytes;
}
}
#endif
static void identityAudit(char *out, unsigned capacity)
#else
extern "C" void erhai_dpu_flip_test(char *out, unsigned capacity)
#endif
{
    if (!erhai_ufs_checkpoint || !erhai_ufs_checkpoint()) {
        strlcpy(out, "DPU identity audit waiting for SMMU\n", capacity);
        return;
    }
    auto *mapping = mapReadOnly(0x15000000, 0x100000);
    if (!mapping) {
        strlcpy(out, "DPU identity audit SMMU mapping failed\n", capacity);
        return;
    }
    const auto *smmu = reinterpret_cast<const volatile uint8_t *>(mapping->getVirtualAddress());
    const bool exclusive = displayBankExclusive(smmu);
    const uint32_t fsr = dpuRead(smmu, 0x83058);
    mapping->release();
    if (!exclusive || (fsr & ~0x600u)) {
        snprintf(out, capacity, "DPU identity audit bank refused exclusive=%u fsr=%08x\n", unsigned(exclusive), fsr);
        return;
    }

    constexpr size_t bytes = tablePage * tableCapacity;
    const IOOptionBits options = IOOptionBits(kIODirectionOut) | IOOptionBits(kIOMemoryMapperNone) |
                                 IOOptionBits(kIOMemoryPhysicallyContiguous);
    auto *buffer = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, options, bytes, descriptorAddress);
    if (!buffer) {
        strlcpy(out, "DPU identity audit allocation failed\n", capacity);
        return;
    }
    const auto prepared = buffer->prepare();
    if (prepared != kIOReturnSuccess) {
        snprintf(out, capacity, "DPU identity audit wire failed=%x\n", unsigned(prepared));
        buffer->release();
        return;
    }

    IOByteCount length = 0;
    const uint64_t physical = buffer->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    auto *tables = static_cast<uint64_t *>(buffer->getBytesNoCopy());
    ArmSmmu4KStatus status = ArmSmmu4KBadRange;
    ArmSmmu4KResult result{};
    ArmSmmu4KContextImage image{};
    unsigned verified = 0;
    const ArmSmmu4KRange splash{splashBase, splashBase, splashBytes, ArmSmmu4KRead, 0, 2};
#ifdef ERHAI_DPU_TEST_COLORS
    const auto colorStatus = prepareColorPages();
    const size_t colorRanges = colorPages.spanCount();
    if (colorStatus != kIOReturnSuccess || !colorRanges || colorRanges > colorBytes / tablePage) {
        snprintf(out, capacity, "DPU color allocation failed=%x spans=%zu\n", unsigned(colorStatus), colorRanges);
        colorPages.release();
        buffer->complete();
        buffer->release();
        return;
    }
    const size_t rangeCount = colorRanges + 1;
    const size_t rangeBytes = rangeCount * sizeof(ArmSmmu4KRange);
    auto *ranges = static_cast<ArmSmmu4KRange *>(IOMallocData(rangeBytes));
    const bool rangesReady = ranges && appendColorRanges(ranges, colorRanges);
    if (rangesReady) ranges[colorRanges] = splash;
    constexpr size_t leafBudget = (splashBytes + colorBytes) / tablePage;
#else
    const auto *ranges = &splash;
    constexpr size_t rangeCount = 1, leafBudget = splashBytes / tablePage;
    constexpr bool rangesReady = true;
#endif
    if (tables && physical && !(physical & (tablePage - 1)) &&
        length >= bytes && physical <= outputLimit - bytes && rangesReady) {
        const ArmSmmu4KConfig config{32, 36, physical, leafBudget};
        status = ArmSmmu4KBuild(&config, ranges, rangeCount, tables, tableCapacity, &result);
        if (status == ArmSmmu4KSuccess) {
            constexpr uint64_t readOnlyNoExec = (1ull << 7) | (3ull << 53);
            for (size_t index = 0; index < rangeCount; ++index) {
                const auto &range = ranges[index];
                for (uint64_t offset = 0; offset < range.bytes; offset += tablePage) {
                    const auto entry = identityLeaf(tables, result, range.iova + offset);
                    if ((entry & descriptorAddress) != range.physical + offset ||
                        (entry & readOnlyNoExec) != readOnlyNoExec) break;
                    ++verified;
                }
            }
            if (verified != result.leaf_pages || verified != leafBudget ||
                identityLeaf(tables, result, splashBase - tablePage) ||
                identityLeaf(tables, result, splashBase + splashBytes)
#ifdef ERHAI_DPU_TEST_COLORS
                || identityLeaf(tables, result, colorAddress - tablePage)
                || identityLeaf(tables, result, colorAddress + colorBytes)
#endif
                ) {
                status = ArmSmmu4KStateMismatch;
            } else {
                const ArmSmmu4KContextConfig context{&config, nullptr, &result, nullptr,
                    0x4c017e84, 0x5111,
#ifdef ERHAI_DPU_IDENTITY_SWITCH
                    displayAsid,
#else
                    0,
#endif
                    0, 0, 0};
                status = ArmSmmu4KEncodeContext(&context, &image);
            }
        }
    }
#ifdef ERHAI_DPU_TEST_COLORS
    if (ranges) IOFreeData(ranges, rangeBytes);
    constexpr uint32_t scanout = colorAddress;
#elif defined(ERHAI_DPU_IDENTITY_SWITCH)
    constexpr uint32_t scanout = originalAddress;
#endif
#ifdef ERHAI_DPU_IDENTITY_SWITCH
    if (status == ArmSmmu4KSuccess) {
        auto cleaned = NativeAdrenoMaintainOwnedPages(tables, bytes, NativeAdrenoClean);
#ifdef ERHAI_DPU_TEST_COLORS
        bool held = false;
        if (cleaned == kIOReturnSuccess) {
            cleaned = colorPages.holdForDevice();
            held = cleaned == kIOReturnSuccess;
        }
#endif
        if (cleaned == kIOReturnSuccess && runIdentitySwitch(image, buffer, scanout, out, capacity)) return;
        if (cleaned != kIOReturnSuccess) {
            snprintf(out, capacity, "DPU identity switch memory prep failed=%x\n", unsigned(cleaned));
        }
        buffer->complete();
        buffer->release();
#ifdef ERHAI_DPU_TEST_COLORS
        if (!held || colorPages.retireAfterQuiescence() == kIOReturnSuccess)
            colorPages.release();
#endif
        return;
    }
#endif
#ifdef ERHAI_DPU_TEST_COLORS
    colorPages.release();
#endif
    const auto completed = buffer->complete();
    buffer->release();
    snprintf(out, capacity, "DPU identity audit result=%u pages=%u tables=%zu pa=%llx tcr=%08x tcr2=%08x complete=%x\n",
             unsigned(status), verified, result.table_pages, physical, image.tcr, image.tcr2, unsigned(completed));
}

#ifdef ERHAI_DPU_IDENTITY_SWITCH
extern "C" void erhai_dpu_flip_test(char *out, unsigned capacity)
{
    static bool running, finished;
    static char saved[192];
    if (native_legacy_stage != 10 || !native_legacy_frame_count) {
        strlcpy(out, "DPU identity switch display not ready\n", capacity);
        return;
    }
    if (!__atomic_exchange_n(&running, true, __ATOMIC_ACQ_REL)) {
        identityAudit(saved, sizeof(saved));
        __atomic_store_n(&finished, true, __ATOMIC_RELEASE);
    }
    strlcpy(out, __atomic_load_n(&finished, __ATOMIC_ACQUIRE) ?
        saved : "DPU identity switch running\n", capacity);
}
#endif
