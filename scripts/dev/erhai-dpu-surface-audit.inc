#include "ArmSmmu4KAudit.h"
#ifdef ERHAI_DPU_REAL_SURFACE
#include "ArmSmmu4KContext.h"
extern "C" bool erhai_dpu_show_surface(const ArmSmmu4KContextImage &, uint32_t, char *, unsigned);
#endif

namespace {
struct SurfaceAuditStats {
    unsigned offered, eligible, checked, passed, error, hits, evictions;
    unsigned pages, spans;
    uint64_t rowBytes, tablesUs, peakUs, hitPeakUs;
};
#ifdef ERHAI_DPU_SURFACE_AUDIT
SurfaceAuditStats surfaceAudit{};
bool surfaceAuditBusy;
bool surfaceAuditArmed;
#endif
struct CachedDisplaySurface {
    NativeAdrenoMemory surface, tables;
    IOMemoryDescriptor *descriptor = nullptr;
    unsigned lastUsed = 0;
};
#ifdef ERHAI_DPU_SURFACE_AUDIT
CachedDisplaySurface cachedSurfaces[3];
#endif
constexpr size_t auditPage = 4096;
#ifndef ERHAI_DPU_STREAM
constexpr size_t auditTablePages = 48;
#endif
constexpr uint64_t auditIova = 0x40000000, auditOriginal = 0xfc800000, auditOriginalBytes = 0x2b00000;

int readSurfaceAuditDescriptor(void *cookie, uint64_t physical, uint64_t *out)
{
    const auto &pool = *static_cast<const NativeAdrenoMemory *>(cookie);
    const auto start = pool.spans()[0].physical;
    if (physical < start || physical - start > pool.bytes() - sizeof(*out) || (physical & 7))
        return -1;
    *out = static_cast<const uint64_t *>(pool.mapping())[(physical - start) / sizeof(*out)];
    return 0;
}

#ifndef ERHAI_DPU_STREAM
IOReturn auditSurfaceLayout(CachedDisplaySurface &entry, SurfaceAuditStats &stats
#ifdef ERHAI_DPU_REAL_SURFACE
                            , ArmSmmu4KContextImage *context = nullptr
#endif
)
{
    auto &surface = entry.surface;
    auto &tables = entry.tables;
    constexpr size_t bytes = auditTablePages * auditPage;
    auto status = tables.allocate(bytes, 36, true, bytes);
    if (status != kIOReturnSuccess) return status;
    const size_t count = surface.spanCount() + 1;
    const size_t rangeBytes = count * sizeof(ArmSmmu4KRange);
    auto *ranges = static_cast<ArmSmmu4KRange *>(IOMallocData(rangeBytes));
    if (!ranges) {
        tables.release();
        return kIOReturnNoMemory;
    }
    for (size_t index = 0; index < count - 1; ++index) {
        const auto &span = surface.spans()[index];
        ranges[index] = {auditIova + span.offset, span.physical, span.bytes, ArmSmmu4KRead, 0, 2};
    }
    ranges[count - 1] = {auditOriginal, auditOriginal, auditOriginalBytes, ArmSmmu4KRead, 0, 2};
    if (tables.spanCount() != 1 || tables.spans()[0].bytes < bytes) {
        IOFreeData(ranges, rangeBytes);
        return kIOReturnUnsupported;
    }
    const auto root = tables.spans()[0].physical;
    const ArmSmmu4KConfig config{32, 36, root, (surface.bytes() + auditOriginalBytes) / auditPage};
    ArmSmmu4KResult image{};
    const auto begin = nowUs();
    auto checked = ArmSmmu4KBuild(&config, ranges, count, static_cast<uint64_t *>(tables.mapping()),
                                  auditTablePages, &image);
    if (checked == ArmSmmu4KSuccess) {
        unsigned char visited[auditTablePages]{};
        const ArmSmmu4KTableIo io{&tables, readSurfaceAuditDescriptor};
        const ArmSmmu4KAuditRegion region{ranges, count, auditTablePages, auditTablePages * 512,
                                         visited, sizeof(visited)};
        ArmSmmu4KTableAuditResult result{};
        checked = ArmSmmu4KAuditTables(&io, &config, &image, &region, root, &result);
        if (checked == ArmSmmu4KSuccess && !result.complete) checked = ArmSmmu4KStateMismatch;
    }
#ifdef ERHAI_DPU_REAL_SURFACE
    if (checked == ArmSmmu4KSuccess && context) {
        const ArmSmmu4KContextConfig contextConfig{&config, nullptr, &image, nullptr,
                                                  0x4c017e84, 0x5111, 0xe003, 0, 0, 0};
        checked = ArmSmmu4KEncodeContext(&contextConfig, context);
    }
#endif
    stats.tablesUs = nowUs() - begin;
    IOFreeData(ranges, rangeBytes);
    return checked == ArmSmmu4KSuccess ? kIOReturnSuccess : kIOReturnUnsupported;
}

IOReturn clearSurfaceAuditSlot(CachedDisplaySurface &entry)
{
    const auto status = entry.tables.release();
    if (status != kIOReturnSuccess) return status;
    entry.lastUsed = 0;
    entry.descriptor = nullptr;
    return entry.surface.release();
}
#endif

// The existing display workloop owns the submitted surface during this probe.
// No descriptor from this audit is installed in hardware or used after retirement.
#ifdef ERHAI_DPU_SURFACE_AUDIT
void auditDisplaySurface(IOMemoryMap *source, uint64_t rowBytes, uint32_t width, uint32_t height)
{
    if (!__atomic_load_n(&surfaceAuditArmed, __ATOMIC_ACQUIRE)) return;
    if (__atomic_exchange_n(&surfaceAuditBusy, true, __ATOMIC_ACQUIRE)) return;
    auto &stats = surfaceAudit;
    ++stats.offered;
    stats.rowBytes = rowBytes;
    if (source && width == scanoutWidth && height == scanoutHeight && rowBytes == stride &&
        source->getLength() >= frameBytes) {
        ++stats.eligible;
        const auto begin = nowUs();
        auto *descriptor = source->getMemoryDescriptor();
        CachedDisplaySurface *hit = nullptr;
        auto *candidate = &cachedSurfaces[0];
        for (auto &entry : cachedSurfaces) {
            if (entry.lastUsed && entry.descriptor == descriptor) hit = &entry;
            if (entry.lastUsed < candidate->lastUsed) candidate = &entry;
        }
        if (hit) {
            ++stats.hits;
            hit->lastUsed = stats.offered;
            const auto elapsed = nowUs() - begin;
            if (elapsed > stats.hitPeakUs) stats.hitPeakUs = elapsed;
        } else if (stats.checked < 12) {
            ++stats.checked;
            if (candidate->lastUsed) ++stats.evictions;
            auto status = clearSurfaceAuditSlot(*candidate);
            const size_t bytes = (frameBytes + auditPage - 1) & ~(auditPage - 1);
            auto &surface = candidate->surface;
            if (status == kIOReturnSuccess) status = surface.importSurface(descriptor, bytes, 36);
            if (status == kIOReturnSuccess) {
                stats.pages = unsigned(surface.bytes() / auditPage);
                stats.spans = unsigned(surface.spanCount());
                status = auditSurfaceLayout(*candidate, stats);
            }
            if (status == kIOReturnSuccess) {
                ++stats.passed;
                candidate->descriptor = descriptor;
                candidate->lastUsed = stats.offered;
            } else {
                clearSurfaceAuditSlot(*candidate);
            }
            stats.error = unsigned(status);
            const auto elapsed = nowUs() - begin;
            if (elapsed > stats.peakUs) stats.peakUs = elapsed;
        }
    }
    __atomic_store_n(&surfaceAuditBusy, false, __ATOMIC_RELEASE);
}
#endif
}

#if defined(ERHAI_DPU_REAL_SURFACE) && !defined(ERHAI_DPU_STREAM)
namespace {
CachedDisplaySurface realDpuSurface;

bool testDpuSurface(IOMemoryMap *source, char *out, unsigned capacity)
{
    auto &entry = realDpuSurface;
    auto &surface = entry.surface;
    auto &tables = entry.tables;
    SurfaceAuditStats stats{};
    ArmSmmu4KContextImage context{};
    unsigned stage = 1;
    auto status = surface.importSurface(source->getMemoryDescriptor(), frameBytes, 36);
    if (status == kIOReturnSuccess) {
        stage = 2;
        status = auditSurfaceLayout(entry, stats, &context);
    }
    if (status == kIOReturnSuccess) {
        stage = 3;
        status = tables.publishForDevice(0, tables.bytes(), false, true);
    }
    if (status == kIOReturnSuccess) {
        stage = 4;
        status = surface.publishForDevice(0, surface.bytes(), false);
    }
    if (status == kIOReturnSuccess && g830.fence.inFlight())
        status = kIOReturnBusy;
    if (status == kIOReturnSuccess) {
        if (erhai_dpu_show_surface(context, uint32_t(auditIova), out, capacity))
            return true; // Keep the scanout pages and tables wired until reset.
    } else {
        snprintf(out, capacity, "DPU PREP rc=%x stage=%u", unsigned(status), stage);
    }
    clearSurfaceAuditSlot(entry);
    return false;
}
}
#endif

#ifdef ERHAI_DPU_SURFACE_AUDIT
extern "C" void erhai_dpu_surface_audit_report(char *out, unsigned capacity)
{
    __atomic_store_n(&surfaceAuditArmed, true, __ATOMIC_RELEASE);
    if (__atomic_exchange_n(&surfaceAuditBusy, true, __ATOMIC_ACQUIRE)) {
        strlcpy(out, "DPU surface audit busy\n", capacity);
        return;
    }
    const auto stats = surfaceAudit;
    __atomic_store_n(&surfaceAuditBusy, false, __ATOMIC_RELEASE);
    snprintf(out, capacity, "DPU surface offered=%u eligible=%u builds=%u passed=%u hits=%u evict=%u err=%08x stride=%llu pages=%u spans=%u pt_us=%llu peak_us=%llu hit_us=%llu\n",
             stats.offered, stats.eligible, stats.checked, stats.passed, stats.hits, stats.evictions, stats.error,
             stats.rowBytes, stats.pages, stats.spans, stats.tablesUs, stats.peakUs, stats.hitPeakUs);
}
#endif
