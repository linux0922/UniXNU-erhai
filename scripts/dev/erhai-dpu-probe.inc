#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>

extern "C" volatile uint32_t native_legacy_stage, native_legacy_frame_count;
extern "C" const char *erhai_ufs_checkpoint() __attribute__((weak_import));

namespace {
// Board DT supplies MDP base/length. Block layout is DPU 12.0 (SM8750).
constexpr uint64_t erhaiMdpBase = 0x0ae01000;
constexpr size_t erhaiMdpBytes = 0x93000;
constexpr unsigned dsi[] = {0x35000, 0x36000};
constexpr unsigned timingEnable = 0x000, frameLineEnable = 0x0a8;
constexpr unsigned frameCount = 0x0ac, lineCount = 0x0b0;
constexpr unsigned tearCheck = 0x284, tearCount = 0x298;

uint32_t dpuRead(const volatile uint8_t *base, unsigned offset)
{
    return *reinterpret_cast<const volatile uint32_t *>(base + offset);
}

uint64_t dpuTicks()
{
    uint64_t value;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(value));
    return value;
}

struct DsiSample {
    uint32_t frames, line, tear;
};

DsiSample readDsi(const volatile uint8_t *base, unsigned offset)
{
    return {dpuRead(base, offset + frameCount), dpuRead(base, offset + lineCount),
            dpuRead(base, offset + tearCount)};
}

void dpuTiming(const volatile uint8_t *base, char *out, unsigned capacity, uint32_t revision)
{
    DsiSample first[2], last[2];
    uint64_t frequency;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    const uint64_t start = dpuTicks();
    for (size_t i = 0; i < 2; ++i) first[i] = readDsi(base, dsi[i]);
    IOSleep(300);
    for (size_t i = 0; i < 2; ++i) last[i] = readDsi(base, dsi[i]);
    const uint64_t elapsed = dpuTicks() - start;
    snprintf(out, capacity, "DPU revision=0x%08x interval_us=%llu\n",
             revision, frequency ? elapsed * 1000000 / frequency : 0);
    for (size_t i = 0; i < 2; ++i) {
        const uint32_t frames = last[i].frames - first[i].frames;
        const uint32_t te = uint16_t((last[i].tear >> 16) - (first[i].tear >> 16));
        const size_t used = strlen(out);
        snprintf(out + used, capacity - used,
                 "DSI%zu timing=%x frame_line=%x tear_en=%x frame_delta=%u frame_mHz=%llu tear_delta=%u tear_mHz=%llu line=%u/%u\n",
                 i, dpuRead(base, dsi[i] + timingEnable), dpuRead(base, dsi[i] + frameLineEnable),
                 dpuRead(base, dsi[i] + tearCheck), frames,
                 elapsed ? uint64_t(frames) * frequency * 1000 / elapsed : 0,
                 te, elapsed ? uint64_t(te) * frequency * 1000 / elapsed : 0,
                 first[i].line, last[i].line);
    }
}

struct DpuPipe { const char *name; unsigned offset; unsigned fetchBit; };
constexpr DpuPipe pipes[] = {
    {"VIG0", 0x4000, 16}, {"VIG1", 0x6000, 17}, {"VIG2", 0x8000, 18}, {"VIG3", 0xa000, 19},
    {"DMA0", 0x24000, 0}, {"DMA1", 0x26000, 1}, {"DMA2", 0x28000, 2},
    {"DMA3", 0x2a000, 3}, {"DMA4", 0x2c000, 4}, {"DMA5", 0x2e000, 5},
};

void dpuPipes(const volatile uint8_t *base, char *out, unsigned capacity, uint32_t revision)
{
    snprintf(out, capacity, "DPU revision=0x%08x\n", revision);
    uint32_t activeFetch = 0;
    for (unsigned i = 0; i < 6; ++i) {
        const unsigned ctl = 0x15000 + i * 0x1000;
        const uint32_t intf = dpuRead(base, ctl + 0x0f4);
        const uint32_t fetch = dpuRead(base, ctl + 0x0fc);
        const uint32_t layer0 = dpuRead(base, ctl), layer1 = dpuRead(base, ctl + 4);
        activeFetch |= fetch;
        const size_t used = strlen(out);
        snprintf(out + used, capacity - used, "CTL%u intf=%x fetch=%x layer=%x/%x\n",
                 i, intf, fetch, layer0, layer1);
    }
    for (const auto &pipe : pipes) {
        if (!(activeFetch & (1u << pipe.fetchBit))) continue;
        const auto *src = base + pipe.offset;
        const size_t used = strlen(out);
        snprintf(out + used, capacity - used,
                 "%s size=%x xy=%x out=%x out_xy=%x addr0=%08x stride=%u format=%x op=%x\n",
                 pipe.name, dpuRead(src, 0x00), dpuRead(src, 0x08), dpuRead(src, 0x0c),
                 dpuRead(src, 0x10), dpuRead(src, 0x14), dpuRead(src, 0x24) & 0xffffu,
                 dpuRead(src, 0x30), dpuRead(src, 0x38));
    }
}

IOMemoryMap *mapReadOnly(uint64_t physical, size_t size)
{
    auto *memory = IODeviceMemory::withRange(physical, size);
    if (!memory) return nullptr;
    auto *mapping = memory->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly);
    memory->release();
    if (mapping && !mapping->getVirtualAddress()) {
        mapping->release();
        return nullptr;
    }
    return mapping;
}

void dpuVbif(char *out, unsigned capacity)
{
    constexpr unsigned activeVigXin = (1u << 0) | (1u << 4) | (1u << 8) | (1u << 12);
    auto *mapping = mapReadOnly(0x0aeb0000, 0x3000);
    const size_t used = strlen(out);
    if (!mapping) {
        snprintf(out + used, capacity - used, "DPU VBIF mapping failed\n");
        return;
    }
    const auto *base = reinterpret_cast<const volatile uint8_t *>(mapping->getVirtualAddress());
    snprintf(out + used, capacity - used,
             "DPU VBIF version=%08x vig_xin=%04x halt_req=%08x halt_ack=%08x pending_err=%08x source_err=%08x"
#ifdef ERHAI_DPU_PAUSE_TEST
             " pause_test=3"
#elif defined(ERHAI_DPU_REFLUSH_ONLY)
             " reflush_only=1"
#elif defined(ERHAI_DPU_TEST_COLORS)
             " color_switch=1"
#elif defined(ERHAI_DPU_IDENTITY_SWITCH)
             " identity_switch=1"
#elif defined(ERHAI_DPU_TIMING_CYCLE)
             " timing_cycle=1"
#endif
             "\n",
             dpuRead(base, 0), activeVigXin, dpuRead(base, 0x200), dpuRead(base, 0x204),
             dpuRead(base, 0x190), dpuRead(base, 0x194));
    mapping->release();
}

void dpuRoutes(char *out, unsigned capacity)
{
    // Erhai DT: MDSS uses apps SMMU, stream 0x800 with mask 0x2.
    constexpr uint64_t appsSmmu = 0x15000000;
    constexpr size_t appsSmmuBytes = 0x100000;
    constexpr uint32_t streams[] = {0x800, 0x802};
    IOMemoryMap *mapping = mapReadOnly(appsSmmu, appsSmmuBytes);
    if (!mapping) {
        snprintf(out, capacity, "DPU apps SMMU mapping failed\n");
        return;
    }
    const auto *base = reinterpret_cast<const volatile uint8_t *>(mapping->getVirtualAddress());
    const uint32_t cr0 = dpuRead(base, 0), id0 = dpuRead(base, 0x20), id1 = dpuRead(base, 0x24);
    const bool extended = (id0 & (1u << 8)) && (cr0 & (1u << 3));
    const unsigned matchCount = id0 & 0xffu, bankCount = id1 & 0xffu;
    const unsigned pageBytes = id1 & (1u << 31) ? 65536 : 4096;
    const unsigned globalPages = 1u << (((id1 >> 28) & 7) + 1);
    const uint32_t idMask = extended ? 0xffff : 0x7fff;
    snprintf(out, capacity, "DPU SMMU cr0=%08x id0=%08x id1=%08x id2=%08x exid=%u slots=%u banks=%u\n",
             cr0, id0, id1, dpuRead(base, 0x28), unsigned(extended), matchCount, bankCount);
    // NUMSMRG is eight bits. All entries fit in the 0xc00..0xfff S2CR window.
    if (!(id0 & (1u << 27)) || !matchCount) {
        const size_t used = strlen(out);
        snprintf(out + used, capacity - used, "DPU SMMU stream matching not available\n");
        mapping->release();
        return;
    }
    for (const uint32_t stream : streams) {
        unsigned hits = 0;
        uint32_t route = 0;
        for (unsigned slot = 0; slot < matchCount; ++slot) {
            const uint32_t smr = dpuRead(base, 0x800 + 4 * slot);
            const uint32_t s2cr = dpuRead(base, 0xc00 + 4 * slot);
            const bool valid = extended ? (s2cr & (1u << 10)) : (smr & (1u << 31));
            const uint32_t ignored = (smr >> 16) & idMask;
            if (!valid || ((smr ^ stream) & idMask & ~ignored)) continue;
            ++hits;
            route = s2cr;
            const size_t used = strlen(out);
            snprintf(out + used, capacity - used, "SID %03x slot=%u smr=%08x s2cr=%08x type=%u bank=%u\n",
                     stream, slot, smr, s2cr, (s2cr >> 16) & 3, s2cr & 0xff);
        }
        const size_t used = strlen(out);
        if (hits != 1) {
            snprintf(out + used, capacity - used, "SID %03x matches=%u\n", stream, hits);
            continue;
        }
        const unsigned bank = route & 0xffu;
        const uint64_t context = uint64_t(globalPages + bank) * pageBytes;
        if (((route >> 16) & 3) == 0 && bank < bankCount && context + 0x5c <= appsSmmuBytes) {
            const auto *cb = base + context;
            snprintf(out + used, capacity - used,
                     "CB%u cbar=%08x cba2r=%08x sctlr=%08x actlr=%08x tcr2=%08x tcr=%08x fsr=%08x\n",
                     bank, dpuRead(base, pageBytes + 4 * bank), dpuRead(base, pageBytes + 0x800 + 4 * bank),
                     dpuRead(cb, 0), dpuRead(cb, 4), dpuRead(cb, 0x10), dpuRead(cb, 0x30), dpuRead(cb, 0x58));
        }
    }
    mapping->release();
}
}

extern "C" void erhai_dpu_probe(char *out, unsigned capacity, unsigned mode)
{
    // The apps SMMU is already mapped by the local UFS driver before the
    // first UFS read checkpoint. Route inspection does not touch the DPU.
    if (mode == 2) {
        if (erhai_ufs_checkpoint && erhai_ufs_checkpoint()) {
            dpuRoutes(out, capacity);
        } else {
            snprintf(out, capacity, "DPU apps SMMU not ready\n");
        }
        return;
    }
    if (native_legacy_stage != 10 || !native_legacy_frame_count) {
        snprintf(out, capacity, "DPU display not ready\n");
        return;
    }
    IOMemoryMap *mapping = mapReadOnly(erhaiMdpBase, erhaiMdpBytes);
    if (!mapping) {
        snprintf(out, capacity, "DPU MMIO mapping failed\n");
        return;
    }
    const auto *base = reinterpret_cast<const volatile uint8_t *>(mapping->getVirtualAddress());
    const uint32_t revision = dpuRead(base, 0);
    if (revision >> 28 != 12) {
        snprintf(out, capacity, "DPU unexpected revision=0x%08x\n", revision);
    } else if (mode == 1) {
        dpuPipes(base, out, capacity, revision);
        dpuVbif(out, capacity);
        for (size_t i = 0; i < 2; ++i) {
            const auto *intf = base + dsi[i];
            const size_t used = strlen(out);
            snprintf(out + used, capacity - used,
                     "DSI%zu cfg=%08x hsync=%08x period=%u active=%u..%u prefetch=%u line=%u status=%08x\n",
                     i, dpuRead(intf, 4), dpuRead(intf, 8), dpuRead(intf, 0xc),
                     dpuRead(intf, 0x1c), dpuRead(intf, 0x24), dpuRead(intf, 0x170),
                     dpuRead(intf, lineCount), dpuRead(intf, 0x26c));
        }
    } else {
        dpuTiming(base, out, capacity, revision);
    }
    mapping->release();
}
