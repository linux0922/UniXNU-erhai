// Included after the real-surface mapping code in Adreno830Start.cpp.
extern "C" IOReturn erhai_dpu_live_bank_start(const ArmSmmu4KContextImage &);
extern "C" IOReturn erhai_dpu_live_bank_flip(uint32_t);
extern "C" bool erhai_dpu_live_bank_restore();
extern "C" bool erhai_dpu_copy_back(IOMemoryMap *, const void *, uint64_t, uint64_t, uint32_t, uint32_t);

namespace {
constexpr unsigned streamSlots = 2, streamTargetFrames = 120;
#ifdef ERHAI_DPU_CONTINUOUS
constexpr bool streamContinuous = true;
#else
constexpr bool streamContinuous = false;
#endif
constexpr uint64_t streamSpacing = 0x04000000, streamIdleUs = 2000000, streamLimitUs = 15000000;
constexpr size_t streamTablePages = 128;
static_assert(frameBytes < streamSpacing && auditIova + streamSlots * streamSpacing < auditOriginal);
NativeAdrenoMemory streamSources[streamSlots];
IOMemoryMap *streamSourceMaps[streamSlots];
NativeAdrenoMemory streamTables;
IOMemoryMap *streamTarget;
unsigned streamSourcesUsed, streamOffers, streamFrames;
unsigned streamActiveSlot;
uint32_t streamAcceptedAtStart, streamRetiredAtStart, streamRejectedAtStart;
uint32_t streamProgress;
uint64_t streamBegin, streamLast, streamFlipUs, streamCleanUs, streamGapUs, streamDeadline;
char streamCopyResult[76];
char streamEndResult[76];
char streamTimingResult[76];
char streamQueueResult[76];
char streamMapResult[76];
char streamInputResult[76];
char streamSourceResult[76];
char streamIntervalsResult[76];
uint64_t streamFrameIntervals[streamTargetFrames - 1];
uintptr_t streamSourceDescriptors[streamSlots];
uintptr_t streamPreviousDescriptor;
unsigned streamUniqueSources, streamAdjacentReuse, streamGpuSamples, streamGpuPending;
uintptr_t streamLastDisplayedSurface;
unsigned streamLayerSamples, streamLayerMatches, streamLayerPairs, streamLayerContinuity;

// Accessed only on the primary display workloop. No request reference is retained.
struct DpuRequestTiming {
    uintptr_t request;
    uint64_t validated;
    uint64_t processing;
    uint64_t mapBegin;
    uint64_t mapEnd;
    uint64_t offered;
    uint64_t flipped;
    uint64_t entered;
    uint32_t touchSequence;
    uint32_t gpuIssued;
    uint32_t gpuCompleted;
};
constexpr unsigned streamTraceSlots = 16;
DpuRequestTiming streamTrace[streamTraceSlots];
unsigned streamTraceNext;
unsigned streamTraceMatched, streamTraceGaps, streamTraceCompleted;
unsigned streamTraceMaps;
uint64_t streamProducerUs, streamDispatchUs, streamPreparationUs, streamNotificationUs;
uint64_t streamPreMapUs, streamMapUs, streamPostMapUs;
uint64_t streamPreviousCompletion;
uint32_t streamPreviousTouchSequence;
unsigned streamInputGaps, streamInputActive, streamValidationSamples;
uint64_t streamInputUpdates, streamEntryUs, streamValidationUs;

DpuRequestTiming *findStreamTrace(uintptr_t request)
{
    for (auto &entry : streamTrace)
        if (entry.request == request) return &entry;
    return nullptr;
}

bool streamTraceEnabled()
{
    return __atomic_load_n(&presentState, __ATOMIC_ACQUIRE) == PresentTrial && trialMode == TrialDpu &&
        __atomic_load_n(&dpuSwipeReady, __ATOMIC_ACQUIRE);
}

void reportDpuStreamQueue(char *buffer, unsigned capacity)
{
    strlcpy(buffer, streamQueueResult, capacity);
}

void reportDpuStreamMap(char *buffer, unsigned capacity)
{
    strlcpy(buffer, streamMapResult, capacity);
}

void reportDpuStreamInput(char *buffer, unsigned capacity)
{
    strlcpy(buffer, streamInputResult, capacity);
}

void reportDpuStreamSource(char *buffer, unsigned capacity)
{
    strlcpy(buffer, streamSourceResult, capacity);
}

void reportDpuStreamIntervals(char *buffer, unsigned capacity)
{
    strlcpy(buffer, streamIntervalsResult, capacity);
}

void summarizeStreamIntervals(unsigned count)
{
    if (!count) {
        strlcpy(streamIntervalsResult, "DPU GAP n=0", sizeof(streamIntervalsResult));
        return;
    }
    // Report nearest-rank values. Sort only once, after the last flip.
    for (unsigned i = 1; i < count; ++i) {
        const auto interval = streamFrameIntervals[i];
        unsigned j = i;
        while (j && streamFrameIntervals[j - 1] > interval) {
            streamFrameIntervals[j] = streamFrameIntervals[j - 1];
            --j;
        }
        streamFrameIntervals[j] = interval;
    }
    snprintf(streamIntervalsResult, sizeof(streamIntervalsResult),
             "DPU GAP us n=%u min=%llu p50=%llu p95=%llu max=%llu", count,
             streamFrameIntervals[0], streamFrameIntervals[(count - 1) / 2],
             streamFrameIntervals[(95 * count + 99) / 100 - 1], streamFrameIntervals[count - 1]);
}

void reportDpuStreamCopy(char *buffer, unsigned capacity)
{
    strlcpy(buffer, streamCopyResult, capacity);
}

void reportDpuStreamEnd(char *buffer, unsigned capacity)
{
    strlcpy(buffer, streamEndResult, capacity);
}

void reportDpuStreamTiming(char *buffer, unsigned capacity)
{
    strlcpy(buffer, streamTimingResult, capacity);
}

void publishStreamProgress()
{
    // The display workloop publishes one snapshot for the overlay worker.
    const uint32_t progress = ((streamOffers < 65535 ? streamOffers : 65535) << 16) |
        (streamSourcesUsed << 8) | (streamFrames < 255 ? streamFrames : 255);
    __atomic_store_n(&streamProgress, progress, __ATOMIC_RELAXED);
}

void reportDpuStreamProgress(char *buffer, unsigned capacity)
{
    const auto progress = __atomic_load_n(&streamProgress, __ATOMIC_RELAXED);
    snprintf(buffer, capacity, "DPU WAIT offers=%u maps=%u flips=%u q=%u r=%u",
             progress >> 16, (progress >> 8) & 0xff, progress & 0xff,
             __atomic_load_n(&native_legacy_swap_accepted_count, __ATOMIC_RELAXED),
             __atomic_load_n(&native_legacy_retired_frames, __ATOMIC_RELAXED));
}

uint32_t streamAddress(unsigned slot)
{
    return uint32_t(auditIova + slot * streamSpacing);
}

bool streamPagesAreDisjoint(const ArmSmmu4KRange *ranges, size_t count)
{
    constexpr uint64_t physicalLimit = 1ull << 36;
    constexpr size_t bitmapBytes = physicalLimit / auditPage / 8;
    auto *bitmap = static_cast<uint8_t *>(IOMallocData(bitmapBytes));
    if (!bitmap) return false;
    memset(bitmap, 0, bitmapBytes);
    bool distinct = true;
    for (size_t i = 0; distinct && i < count; ++i) {
        const auto &range = ranges[i];
        if (!range.bytes || ((range.bytes | range.physical) & (auditPage - 1)) ||
            range.physical >= physicalLimit || range.bytes > physicalLimit - range.physical) {
            distinct = false;
            break;
        }
        for (uint64_t page = range.physical / auditPage;
             page < (range.physical + range.bytes) / auditPage; ++page) {
            const auto mask = uint8_t(1u << (page % 8));
            if (bitmap[page / 8] & mask) {
                distinct = false;
                break;
            }
            bitmap[page / 8] |= mask;
        }
    }
    IOFreeData(bitmap, bitmapBytes);
    return distinct;
}

IOReturn prepareStreamContext(ArmSmmu4KContextImage &context)
{
    constexpr size_t bytes = streamTablePages * auditPage;
    auto status = streamTables.allocate(bytes, 36, true, bytes);
    if (status != kIOReturnSuccess) return status;
    if (streamTables.spanCount() != 1 || streamTables.spans()[0].bytes != bytes)
        return kIOReturnUnsupported;
    size_t count = 1;
    for (const auto &surface : streamSources) count += surface.spanCount();
    const size_t rangeBytes = count * sizeof(ArmSmmu4KRange);
    auto *ranges = static_cast<ArmSmmu4KRange *>(IOMallocData(rangeBytes));
    if (!ranges) return kIOReturnNoMemory;
    size_t slot = 0;
    for (unsigned i = 0; i < streamSourcesUsed; ++i) {
        const auto &surface = streamSources[i];
        for (size_t j = 0; j < surface.spanCount(); ++j) {
            const auto &span = surface.spans()[j];
            ranges[slot++] = {streamAddress(i) + span.offset, span.physical, span.bytes, ArmSmmu4KRead, 0, 2};
        }
    }
    ranges[slot] = {auditOriginal, auditOriginal, auditOriginalBytes, ArmSmmu4KRead, 0, 2};
    if (!streamPagesAreDisjoint(ranges, count)) {
        IOFreeData(ranges, rangeBytes);
        return kIOReturnUnsupported;
    }
    const auto root = streamTables.spans()[0].physical;
    const ArmSmmu4KConfig config{32, 36, root, (streamSourcesUsed * frameBytes + auditOriginalBytes) / auditPage};
    ArmSmmu4KResult image{};
    auto checked = ArmSmmu4KBuild(&config, ranges, count, static_cast<uint64_t *>(streamTables.mapping()),
                                  streamTablePages, &image);
    if (checked == ArmSmmu4KSuccess) {
        unsigned char visited[streamTablePages]{};
        const ArmSmmu4KTableIo io{&streamTables, readSurfaceAuditDescriptor};
        const ArmSmmu4KAuditRegion region{ranges, count, streamTablePages, streamTablePages * 512,
                                         visited, sizeof(visited)};
        ArmSmmu4KTableAuditResult result{};
        checked = ArmSmmu4KAuditTables(&io, &config, &image, &region, root, &result);
        if (checked == ArmSmmu4KSuccess && !result.complete) checked = ArmSmmu4KStateMismatch;
    }
    if (checked == ArmSmmu4KSuccess) {
        const ArmSmmu4KContextConfig layout{&config, nullptr, &image, nullptr, 0x4c017e84,
                                           0x5111, 0xe003, 0, 0, 0};
        checked = ArmSmmu4KEncodeContext(&layout, &context);
    }
    IOFreeData(ranges, rangeBytes);
    return checked == ArmSmmu4KSuccess ?
        streamTables.publishForDevice(0, bytes, false, true) : kIOReturnUnsupported;
}

unsigned finishDpuStream(IOReturn status, const char *reason)
{
    const auto accepted = streamOffers ?
        __atomic_load_n(&native_legacy_swap_accepted_count, __ATOMIC_RELAXED) - streamAcceptedAtStart : 0;
    const auto retired = streamOffers ?
        __atomic_load_n(&native_legacy_retired_frames, __ATOMIC_RELAXED) - streamRetiredAtStart : 0;
    const auto rejected = streamOffers ?
        __atomic_load_n(&native_legacy_swap_rejected_count, __ATOMIC_RELAXED) - streamRejectedAtStart : 0;
    snprintf(streamEndResult, sizeof(streamEndResult), "DPU END %s offer=%u newQ=%u retired=%u reject=%u",
             reason, streamOffers, accepted, retired, rejected);
    // On normal exit the original displayed layer still owns this IOSurface.
    const bool handoff = streamFrames && status == kIOReturnSuccess;
    const bool copied = handoff && erhai_dpu_copy_back(streamTarget,
        reinterpret_cast<const void *>(streamSourceMaps[streamActiveSlot]->getVirtualAddress()),
        frameBytes, stride, scanoutWidth, scanoutHeight);
    if (handoff && !copied) status = kIOReturnIOError;
    const bool restored = erhai_dpu_live_bank_restore();
    __atomic_store_n(&streamDeadline, uint64_t(0), __ATOMIC_RELEASE);
    const auto interval = streamFrames > 1 ? (streamLast - streamBegin) / (streamFrames - 1) : 0;
    const unsigned intervalSamples = streamFrames > streamTargetFrames ?
        streamTargetFrames - 1 : (streamFrames ? streamFrames - 1 : 0);
    summarizeStreamIntervals(intervalSamples);
    snprintf(dpuTrialResult, sizeof(dpuTrialResult),
             streamContinuous ? "DPU LIVE %u (cap=%u) maps=%u period=%lluus flip=%lluus r=%u rc=%x" :
                                "DPU LIVE %u/%u maps=%u period=%lluus flip=%lluus r=%u rc=%x",
             streamFrames, streamContinuous ? 0 : streamTargetFrames, streamSourcesUsed, interval,
             streamFrames ? streamFlipUs / streamFrames : 0, unsigned(restored), unsigned(status));
    snprintf(streamCopyResult, sizeof(streamCopyResult),
             "DPU DIRECT %uF clean=%lluus period=%lluus handoff=%u",
             streamFrames, streamFrames ? streamCleanUs / streamFrames : 0,
             interval, unsigned(copied));
    snprintf(streamTimingResult, sizeof(streamTimingResult),
             "DPU TIME us wait=%llu copy=0 clean=%llu",
             streamFrames > 1 ? streamGapUs / (streamFrames - 1) : 0,
             streamFrames ? streamCleanUs / streamFrames : 0);
    snprintf(streamQueueResult, sizeof(streamQueueResult),
             "DPU Q us n=%u/%u src=%llu queue=%llu prep=%llu done=%llu",
             streamTraceMatched, streamTraceCompleted,
             streamTraceGaps ? streamProducerUs / streamTraceGaps : 0,
             streamTraceMatched ? streamDispatchUs / streamTraceMatched : 0,
             streamTraceMatched ? streamPreparationUs / streamTraceMatched : 0,
             streamTraceCompleted ? streamNotificationUs / streamTraceCompleted : 0);
    snprintf(streamMapResult, sizeof(streamMapResult),
             "DPU MAP us n=%u pre=%llu map=%llu post=%llu", streamTraceMaps,
             streamTraceMaps ? streamPreMapUs / streamTraceMaps : 0,
             streamTraceMaps ? streamMapUs / streamTraceMaps : 0,
             streamTraceMaps ? streamPostMapUs / streamTraceMaps : 0);
    snprintf(streamInputResult, sizeof(streamInputResult),
             "DPU INPUT %u/%u upd=%llu enter=%lluus val=%lluus n=%u",
             streamInputActive, streamInputGaps, streamInputUpdates,
             streamInputGaps ? streamEntryUs / streamInputGaps : 0,
             streamValidationSamples ? streamValidationUs / streamValidationSamples : 0,
             streamValidationSamples);
    snprintf(streamSourceResult, sizeof(streamSourceResult),
             "DPU SRC d=%u same=%u gpu=%u busy=%u show=%u/%u prev=%u/%u",
             streamUniqueSources, streamAdjacentReuse, streamGpuSamples, streamGpuPending,
             streamLayerMatches, streamLayerSamples, streamLayerContinuity, streamLayerPairs);
    if (restored) {
        OSSafeReleaseNULL(streamTarget);
        streamTables.release();
        for (unsigned i = 0; i < streamSourcesUsed; ++i) {
            OSSafeReleaseNULL(streamSourceMaps[i]);
            streamSources[i].release();
        }
        streamSourcesUsed = 0;
    }
    __atomic_store_n(&dpuReportUntilUs, nowUs() + dpuReportHoldUs, __ATOMIC_RELEASE);
    __atomic_store_n(&presentState, unsigned(restored ? PresentTrialDone : PresentUnconfirmed), __ATOMIC_RELEASE);
    return restored ? 0 : 2;
}

const char *streamDeadlineReason()
{
    if (streamFrames == streamTargetFrames) return "target";
    if (!streamFrames) return "warmup";
    return streamLast + streamIdleUs < streamBegin + streamLimitUs ? "idle" : "limit";
}

unsigned streamDpuSurface(IOMemoryMap *source, IOMemoryMap *target)
{
    const auto offeredAt = nowUs();
    if (!streamContinuous && streamFrames == streamTargetFrames)
        return finishDpuStream(kIOReturnSuccess, "target");
    // A validated frame is already available here. Only the overall test limit
    // can end the stream at this point. The idle exit is checked on the workloop.
    if (!streamContinuous && streamFrames && offeredAt >= streamBegin + streamLimitUs)
        return finishDpuStream(kIOReturnSuccess, "limit");
    const auto warmupDeadline = __atomic_load_n(&streamDeadline, __ATOMIC_ACQUIRE);
    if (!streamFrames && warmupDeadline && offeredAt >= warmupDeadline)
        return finishDpuStream(kIOReturnTimeout, "warmup");
    // This experiment runs with the CPU compositor. The GPU path needs a
    // fence associated with the submitted frame before it can use scanout.
    if (g830.ring.lastSubmitted() || g830.fence.inFlight())
        return finishDpuStream(kIOReturnBusy, "gpu");
    auto *descriptor = source->getMemoryDescriptor();
    unsigned slot = 0;
    while (slot < streamSourcesUsed && streamSourceMaps[slot]->getMemoryDescriptor() != descriptor) ++slot;
    if (slot == streamSourcesUsed) {
        if (slot == streamSlots) return finishDpuStream(kIOReturnUnsupported, "source");
        const auto status = streamSources[slot].importSurface(descriptor, frameBytes, 36);
        if (status != kIOReturnSuccess) return finishDpuStream(status, "import");
        source->retain();
        streamSourceMaps[slot] = source;
        ++streamSourcesUsed;
    }
    if (streamSourcesUsed < streamSlots) {
        // Present the first source through the CPU path to let the original
        // producer advance to a second buffer before installing the DPU tables.
        if (!__atomic_load_n(&streamDeadline, __ATOMIC_ACQUIRE))
            __atomic_store_n(&streamDeadline, offeredAt + streamIdleUs, __ATOMIC_RELEASE);
        return 0;
    }
    if (streamFrames && slot == streamActiveSlot)
        return finishDpuStream(kIOReturnBusy, "active");
    if (!streamFrames) {
        // The current request was accepted before the DPU was called.
        streamAcceptedAtStart = __atomic_load_n(&native_legacy_swap_accepted_count, __ATOMIC_RELAXED) - 1;
        streamRetiredAtStart = __atomic_load_n(&native_legacy_retired_frames, __ATOMIC_RELAXED);
        streamRejectedAtStart = __atomic_load_n(&native_legacy_swap_rejected_count, __ATOMIC_RELAXED);
    }
    ++streamOffers;
    publishStreamProgress();
    auto &surface = streamSources[slot];
    const auto cleanStart = nowUs();
    auto status = surface.publishForDevice(0, frameBytes, false);
    if (status != kIOReturnSuccess) return finishDpuStream(status);
    const auto cleanUs = nowUs() - cleanStart;
    if (!streamFrames) {
        ArmSmmu4KContextImage context{};
        status = prepareStreamContext(context);
        if (status == kIOReturnSuccess) status = erhai_dpu_live_bank_start(context);
        if (status != kIOReturnSuccess) return finishDpuStream(status);
    }
    const auto flipStart = nowUs();
    status = erhai_dpu_live_bank_flip(streamAddress(slot));
    if (status != kIOReturnSuccess) return finishDpuStream(status);
    streamActiveSlot = slot;
    const auto confirmedAt = nowUs();
    if (streamFrames) {
        streamGapUs += offeredAt - streamLast;
        if (streamFrames < streamTargetFrames)
            streamFrameIntervals[streamFrames - 1] = confirmedAt - streamLast;
    }
    streamLast = confirmedAt;
    streamCleanUs += cleanUs;
    streamFlipUs += streamLast - flipStart;
    // Compare descriptor addresses only. These samples convey no ownership.
    const auto descriptorIdentity = reinterpret_cast<uintptr_t>(descriptor);
    unsigned index = 0;
    while (index < streamUniqueSources && streamSourceDescriptors[index] != descriptorIdentity) ++index;
    if (index == streamUniqueSources) streamSourceDescriptors[streamUniqueSources++] = descriptorIdentity;
    if (streamFrames && descriptorIdentity == streamPreviousDescriptor) ++streamAdjacentReuse;
    streamPreviousDescriptor = descriptorIdentity;
    if (++streamFrames == 1) {
        streamBegin = streamLast;
        target->retain();
        streamTarget = target;
    }
    publishStreamProgress();
    const auto idle = streamLast + streamIdleUs;
    const auto limit = streamBegin + streamLimitUs;
    __atomic_store_n(&streamDeadline, streamContinuous ? 0 :
                     (streamFrames == streamTargetFrames ? streamLast : (idle < limit ? idle : limit)),
                     __ATOMIC_RELEASE);
    return 1;
}
}

extern "C" uint64_t erhai_dpu_trace_entry(uint32_t *touchSequence)
{
    if (!streamTraceEnabled()) return 0;
    *touchSequence = __atomic_load_n(&native_touch_seq, __ATOMIC_ACQUIRE);
    return nowUs();
}

extern "C" void erhai_dpu_trace_validated(uintptr_t request, bool accepted, uint64_t entered,
                                          uint32_t touchSequence)
{
    if (!streamTraceEnabled()) return;
    auto *entry = findStreamTrace(request);
    if (!accepted) {
        if (entry) *entry = {};
        return;
    }
    if (entry) return;
    streamTrace[streamTraceNext++ % streamTraceSlots] = {
        request, nowUs(), 0, 0, 0, 0, 0, entered, touchSequence,
        g830.ring.lastSubmitted(), g830.fence.completed(),
    };
}

extern "C" bool erhai_dpu_stream_wants_frame()
{
    return streamTraceEnabled();
}

extern "C" void erhai_dpu_trace_processing(uintptr_t request)
{
    if (!streamTraceEnabled()) return;
    auto *entry = findStreamTrace(request);
    if (entry && !entry->processing) entry->processing = nowUs();
}

extern "C" void erhai_dpu_trace_mapping(uintptr_t request, bool mapped)
{
    if (!streamTraceEnabled()) return;
    auto *entry = findStreamTrace(request);
    if (!entry) return;
    if (mapped) entry->mapEnd = nowUs();
    else {
        entry->mapBegin = nowUs();
        entry->mapEnd = 0;
    }
}

extern "C" void erhai_dpu_trace_offered(uintptr_t request)
{
    if (!streamTraceEnabled()) return;
    if (auto *entry = findStreamTrace(request)) entry->offered = nowUs();
}

extern "C" void erhai_dpu_trace_flipped(uintptr_t request)
{
    if (!streamTraceEnabled()) return;
    auto *entry = findStreamTrace(request);
    if (!entry) {
        entry = &streamTrace[streamTraceNext++ % streamTraceSlots];
        *entry = {};
        entry->request = request;
    }
    entry->flipped = streamLast;
}

extern "C" bool erhai_dpu_trace_completed(uintptr_t request, uintptr_t offeredSurface,
                                         uintptr_t previousSurface, uintptr_t displayedSurface)
{
    if (!streamTraceEnabled()) return !offeredSurface;
    auto *entry = findStreamTrace(request);
    if (!entry) return !offeredSurface;
    bool layerMatched = !offeredSurface;
    if (entry->flipped) {
        const auto completed = nowUs();
        const auto touchSequence = __atomic_load_n(&native_touch_seq, __ATOMIC_ACQUIRE);
        ++streamTraceCompleted;
        ++streamLayerSamples;
        // Compare identities only. The original routine owns the references.
        layerMatched = offeredSurface != 0 && displayedSurface == offeredSurface;
        streamLayerMatches += layerMatched;
        if (streamLayerSamples > 1) {
            ++streamLayerPairs;
            const bool continues = previousSurface != 0 && previousSurface == streamLastDisplayedSurface;
            streamLayerContinuity += continues;
            layerMatched = layerMatched && continues;
        }
        streamLastDisplayedSurface = displayedSurface;
        streamNotificationUs += completed - entry->flipped;
        if (entry->validated && entry->processing >= entry->validated && entry->offered >= entry->processing) {
            // Global GPU progress is observational. It can include other
            // clients or a forced advance on recovery, so it gates no flip.
            ++streamGpuSamples;
            if (static_cast<int32_t>(entry->gpuIssued - entry->gpuCompleted) > 0)
                ++streamGpuPending;
            ++streamTraceMatched;
            streamDispatchUs += entry->processing - entry->validated;
            streamPreparationUs += entry->offered - entry->processing;
            if (entry->mapBegin >= entry->processing && entry->mapEnd >= entry->mapBegin &&
                entry->offered >= entry->mapEnd) {
                ++streamTraceMaps;
                streamPreMapUs += entry->mapBegin - entry->processing;
                streamMapUs += entry->mapEnd - entry->mapBegin;
                streamPostMapUs += entry->offered - entry->mapEnd;
            }
            if (streamPreviousCompletion) {
                ++streamTraceGaps;
                if (entry->validated > streamPreviousCompletion)
                    streamProducerUs += entry->validated - streamPreviousCompletion;
            }
            if (entry->entered && entry->validated >= entry->entered) {
                ++streamValidationSamples;
                streamValidationUs += entry->validated - entry->entered;
                if (streamPreviousCompletion && entry->entered >= streamPreviousCompletion) {
                    ++streamInputGaps;
                    streamEntryUs += entry->entered - streamPreviousCompletion;
                    // Round to the last completed update and use unsigned wraparound.
                    const uint32_t updates = ((entry->touchSequence & ~1u) -
                                              (streamPreviousTouchSequence & ~1u)) / 2;
                    streamInputUpdates += updates;
                    streamInputActive += updates != 0;
                }
            }
        }
        streamPreviousCompletion = completed;
        streamPreviousTouchSequence = touchSequence;
    }
    *entry = {};
    return layerMatched;
}

extern "C" bool erhai_dpu_stream_expired()
{
    const auto deadline = __atomic_load_n(&streamDeadline, __ATOMIC_ACQUIRE);
    return deadline && nowUs() >= deadline;
}

extern "C" bool erhai_dpu_stream_stop(const char *reason)
{
    if (__atomic_load_n(&presentState, __ATOMIC_ACQUIRE) == PresentUnconfirmed) return false;
    if (!streamSourcesUsed) return true;
    if (!reason) reason = streamDeadlineReason();
    return finishDpuStream(strcmp(reason, "layer") == 0 ? kIOReturnIOError : kIOReturnSuccess, reason) == 0;
}
