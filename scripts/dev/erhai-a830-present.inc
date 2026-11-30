// The display workloop serializes presentation and owns the source until retirement.
#ifdef ERHAI_DPU_REAL_SURFACE
extern "C" volatile uint32_t native_touch_count, native_touch_seq;
#ifdef ERHAI_DPU_STREAM
extern "C" volatile uint32_t native_legacy_frame_count, native_legacy_swap_accepted_count, native_legacy_retired_frames;
extern "C" volatile uint32_t native_legacy_swap_rejected_count;
#endif
#endif
namespace {
enum PresentState : unsigned {
    PresentOff, PresentReady, PresentDisabled, PresentUnconfirmed, PresentTrial, PresentTrialDone
};
unsigned presentState;
unsigned presentCount, presentFallbacks, presentError;
unsigned directCount, directError;
#if defined(ERHAI_S9_READBACK)
unsigned trialLimit, trialFence, trialMatched;
enum TrialMode : unsigned { TrialOriginal, TrialBatches, TrialDirect, TrialClock, TrialDpu };
TrialMode trialMode;
#ifdef ERHAI_DPU_REAL_SURFACE
char dpuTrialResult[76];
bool dpuGestureReady;
#ifdef ERHAI_DPU_STREAM
bool dpuArmOnGesture;
bool dpuSwipeReady;
constexpr uint64_t dpuReportHoldUs = 120000000;
uint64_t dpuReportUntilUs;
unsigned streamDpuSurface(IOMemoryMap *, IOMemoryMap *);
unsigned finishDpuStream(IOReturn, const char *reason = "fault");
void reportDpuStreamProgress(char *, unsigned);
void reportDpuStreamCopy(char *, unsigned);
void reportDpuStreamEnd(char *, unsigned);
void reportDpuStreamTiming(char *, unsigned);
void reportDpuStreamQueue(char *, unsigned);
void reportDpuStreamMap(char *, unsigned);
void reportDpuStreamInput(char *, unsigned);
void reportDpuStreamSource(char *, unsigned);
void reportDpuStreamIntervals(char *, unsigned);
extern "C" bool erhai_dpu_stream_expired();
extern "C" void erhai_dpu_stream_tick_display();
#else
bool testDpuSurface(IOMemoryMap *, char *, unsigned);
#endif
#endif
constexpr uint64_t directTrialIova = 0x18000000;
static_assert(destinationIova + frameBytes <= directTrialIova && directTrialIova + frameBytes <= clockIova &&
              clockIova + clockPageBytes <= 0x20000000);
constexpr size_t trialSamples = 64;
constexpr size_t trialBatchSizes[] = {defaultPacketsPerBatch, maxPacketsPerBatch};
struct TrialTiming {
    unsigned frames, late;
    uint64_t prepUs, gpuUs, waitUs, checkUs;
    uint64_t totalUs, fenceIrqs;
    uint64_t deviceUs, batchWallUs;
    unsigned waits, polls, wakes;
};
TrialTiming trialTimings[2];
#endif
uint64_t presentStride;
uint64_t presentStageUs, presentGpuUs, presentPeakUs, presentTotalUs;
NativeAdrenoMemory presentSource, presentTarget, directSource;
constexpr size_t batchSizes[] = {32, 64, 128};
struct BatchSample {
    uint32_t frames;
    uint64_t gpuUs, totalUs;
};
BatchSample batchSamples[sizeof(batchSizes) / sizeof(batchSizes[0])];

IOReturn preparePresentTarget(NativeAdrenoVm *vm, IOMemoryDescriptor *descriptor)
{
    if (presentTarget.backed()) return kIOReturnSuccess;
    IOReturn status = presentTarget.importDevice(descriptor, 0, frameBytes);
    if (status != kIOReturnSuccess) return status;
    uint64_t handle = 0;
    status = vm->map(&presentTarget, 0, destinationIova, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2, &handle);
    if (status != kIOReturnSuccess) presentTarget.release();
    return status;
}

IOReturn prepareStagedSource(NativeAdrenoVm *vm)
{
    if (presentSource.mapping()) return kIOReturnSuccess;
    IOReturn status = presentSource.allocate(frameBytes, g830.gpu_context.outputBits(), false, frameBytes);
    if (status != kIOReturnSuccess) return status;
    uint64_t handle = 0;
    status = vm->map(&presentSource, 0, sourceIova, ArmSmmu4KRead, 0, 2, &handle);
    if (status != kIOReturnSuccess) presentSource.release();
    return status;
}

unsigned stopPresent(IOReturn status, bool unconfirmed)
{
    __atomic_store_n(&presentError, unsigned(status), __ATOMIC_RELAXED);
    __atomic_store_n(&presentState, unsigned(unconfirmed ? PresentUnconfirmed : PresentDisabled), __ATOMIC_RELEASE);
    if (!unconfirmed) __atomic_add_fetch(&presentFallbacks, 1u, __ATOMIC_RELAXED);
    // On uncertain DMA completion, leave both mappings pinned and stop all
    // scanout writes. A CPU retry would race a potentially active GPU write.
    return unconfirmed ? 2 : 0;
}

void finishPresent(uint64_t start, uint64_t copyStart, const FrameResult &result, bool direct)
{
    const uint64_t elapsed = nowUs() - start;
    __atomic_store_n(&presentStageUs, copyStart - start, __ATOMIC_RELAXED);
    __atomic_store_n(&presentGpuUs, result.microseconds, __ATOMIC_RELAXED);
    if (elapsed > __atomic_load_n(&presentPeakUs, __ATOMIC_RELAXED))
        __atomic_store_n(&presentPeakUs, elapsed, __ATOMIC_RELAXED);
    __atomic_add_fetch(&presentTotalUs, elapsed, __ATOMIC_RELAXED);
    if (direct) __atomic_add_fetch(&directCount, 1u, __ATOMIC_RELAXED);
    __atomic_add_fetch(&presentCount, 1u, __ATOMIC_RELEASE);
}

unsigned presentDirect(NativeAdrenoVm *vm, IOMemoryDescriptor *source)
{
    const uint64_t start = nowUs();
    IOReturn status = directSource.importSurface(source, frameBytes, g830.gpu_context.outputBits());
    uint64_t handle = 0;
    if (status == kIOReturnSuccess) {
        // A non-cacheable read-only mapping; map() cleans the IOSurface's
        // producer cache lines through the pinned physical pages.
        status = vm->map(&directSource, 0, sourceIova, ArmSmmu4KRead, 0, 2, &handle);
    }
    if (status != kIOReturnSuccess) {
        if (directSource.backed()) directSource.release();
        __atomic_store_n(&directError, unsigned(status), __ATOMIC_RELAXED);
        return 0;
    }
    const uint64_t copyStart = nowUs();
    // Interleave modes across consecutive frames in the same desktop session.
    const size_t sample = __atomic_load_n(&directCount, __ATOMIC_RELAXED) %
                          (sizeof(batchSizes) / sizeof(batchSizes[0]));
    FrameResult result{};
    status = submitFrameCopy(frameBytes, result, batchSizes[sample]);
    if (status != kIOReturnSuccess && result.step >= 5)
        return stopPresent(status, true);

    __asm__ volatile("dsb sy" ::: "memory");
    IOReturn cleanup = vm->unmap(handle);
    if (cleanup == kIOReturnSuccess) cleanup = directSource.release();
    if (cleanup != kIOReturnSuccess) stopPresent(cleanup, false);
    if (status != kIOReturnSuccess) {
        __atomic_store_n(&directError, unsigned(status), __ATOMIC_RELAXED);
        return 0;
    }
    auto &stats = batchSamples[sample];
    __atomic_add_fetch(&stats.gpuUs, result.microseconds, __ATOMIC_RELAXED);
    __atomic_add_fetch(&stats.totalUs, nowUs() - start, __ATOMIC_RELAXED);
    __atomic_add_fetch(&stats.frames, 1u, __ATOMIC_RELEASE);
    finishPresent(start, copyStart, result, true);
    return 1;
}
}

extern "C" void erhai_gpu_present_enable()
{
    __atomic_store_n(&presentState, unsigned(PresentReady), __ATOMIC_RELEASE);
}

#if defined(ERHAI_S9_READBACK)
extern "C" void erhai_gpu_present_arm_trial(unsigned frames, unsigned mode)
{
    if (frames == 0 || frames > 24 || mode > TrialDpu ||
        ((mode == TrialBatches || mode == TrialDirect) && frames != 24) ||
        (mode == TrialClock && frames != 4) || (mode == TrialDpu && frames != 1) ||
        __atomic_load_n(&presentState, __ATOMIC_ACQUIRE) != PresentOff) return;
    __atomic_store_n(&trialLimit, frames, __ATOMIC_RELAXED);
    trialMode = static_cast<TrialMode>(mode);
    __atomic_store_n(&presentState, unsigned(PresentTrial), __ATOMIC_RELEASE);
}

#ifdef ERHAI_DPU_REAL_SURFACE
// Only the desktop diagnostics worker updates the gesture recognizer.
#ifdef ERHAI_DPU_STREAM
extern "C" void erhai_dpu_arm_on_gesture()
{
    dpuArmOnGesture = true;
}

extern "C" bool erhai_dpu_late_keep_banner()
{
    return nowUs() < __atomic_load_n(&dpuReportUntilUs, __ATOMIC_ACQUIRE);
}
#endif

extern "C" void erhai_dpu_poll_gesture()
{
    static bool sawRelease, held;
    static uint64_t twoSince;
#ifdef ERHAI_DPU_STREAM
    if (erhai_dpu_stream_expired()) erhai_dpu_stream_tick_display();
#endif
    const auto state = __atomic_load_n(&presentState, __ATOMIC_ACQUIRE);
    bool waitingToArm = false;
#ifdef ERHAI_DPU_STREAM
    waitingToArm = dpuArmOnGesture && state == PresentOff;
#endif
    if (!waitingToArm && (state != PresentTrial || trialMode != TrialDpu)) return;
    const bool armed = __atomic_load_n(&dpuGestureReady, __ATOMIC_ACQUIRE);
    const auto seq = __atomic_load_n(&native_touch_seq, __ATOMIC_ACQUIRE);
    const auto contacts = __atomic_load_n(&native_touch_count, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if ((seq & 1) || seq != __atomic_load_n(&native_touch_seq, __ATOMIC_RELAXED)) return;
    if (armed) {
#ifdef ERHAI_DPU_STREAM
        if (contacts == 1 && !__atomic_load_n(&dpuSwipeReady, __ATOMIC_RELAXED)) {
            __atomic_store_n(&dpuReportUntilUs, nowUs() + dpuReportHoldUs, __ATOMIC_RELEASE);
            __atomic_store_n(&dpuSwipeReady, true, __ATOMIC_RELEASE);
        }
#endif
        return;
    }
    if (!contacts) {
        if (held) {
            if (waitingToArm) erhai_gpu_present_arm_trial(1, TrialDpu);
#ifdef ERHAI_DPU_STREAM
            __atomic_store_n(&dpuReportUntilUs, nowUs() + dpuReportHoldUs, __ATOMIC_RELEASE);
#endif
            __atomic_store_n(&dpuGestureReady, true, __ATOMIC_RELEASE);
        }
        sawRelease = true;
        twoSince = 0;
        held = false;
    } else if (contacts == 2 && sawRelease) {
        const auto now = nowUs();
        if (!twoSince) twoSince = now;
        if (now - twoSince >= 600000) held = true;
    } else {
        twoSince = 0;
        if (contacts > 2) held = false;
    }
}
#endif

extern "C" void erhai_gpu_present_trial_status(char *buffer, unsigned capacity, unsigned page)
{
    const unsigned state = __atomic_load_n(&presentState, __ATOMIC_ACQUIRE);
    const unsigned frames = __atomic_load_n(&presentCount, __ATOMIC_ACQUIRE);
    const unsigned limit = __atomic_load_n(&trialLimit, __ATOMIC_RELAXED);
    const unsigned fence = __atomic_load_n(&trialFence, __ATOMIC_RELAXED);
#ifdef ERHAI_DPU_REAL_SURFACE
    if (state != PresentOff && trialMode == TrialDpu) {
        const bool armed = __atomic_load_n(&dpuGestureReady, __ATOMIC_ACQUIRE);
#ifdef ERHAI_DPU_STREAM
        if (state == PresentTrial && armed) {
            if (__atomic_load_n(&dpuSwipeReady, __ATOMIC_ACQUIRE))
                reportDpuStreamProgress(buffer, capacity);
            else
                strlcpy(buffer, "DPU ready: swipe with one finger", capacity);
            return;
        }
        if (state == PresentTrialDone && page == 1) {
            reportDpuStreamCopy(buffer, capacity);
            return;
        }
        if ((state == PresentTrialDone || state == PresentUnconfirmed) && page == 2) {
            reportDpuStreamEnd(buffer, capacity);
            return;
        }
        if ((state == PresentTrialDone || state == PresentUnconfirmed) && page == 3) {
            reportDpuStreamTiming(buffer, capacity);
            return;
        }
        if ((state == PresentTrialDone || state == PresentUnconfirmed) && page == 4) {
            reportDpuStreamQueue(buffer, capacity);
            return;
        }
        if ((state == PresentTrialDone || state == PresentUnconfirmed) && page == 5) {
            reportDpuStreamMap(buffer, capacity);
            return;
        }
        if ((state == PresentTrialDone || state == PresentUnconfirmed) && page == 6) {
            reportDpuStreamInput(buffer, capacity);
            return;
        }
        if ((state == PresentTrialDone || state == PresentUnconfirmed) && page == 7) {
            reportDpuStreamSource(buffer, capacity);
            return;
        }
        if ((state == PresentTrialDone || state == PresentUnconfirmed) && page == 8) {
            reportDpuStreamIntervals(buffer, capacity);
            return;
        }
        if (state == PresentTrial && !armed && page == 0) {
            snprintf(buffer, capacity, "CPU DISPLAY frame=%u queued=%u retired=%u DPU idle",
                     __atomic_load_n(&native_legacy_frame_count, __ATOMIC_RELAXED),
                     __atomic_load_n(&native_legacy_swap_accepted_count, __ATOMIC_RELAXED),
                     __atomic_load_n(&native_legacy_retired_frames, __ATOMIC_RELAXED));
            return;
        }
#endif
        const char *waiting = armed ?
            "DPU ready: swipe for a frame" : "DPU: hold two fingers 1s, lift, then swipe";
        strlcpy(buffer, state == PresentTrial ? waiting : dpuTrialResult, capacity);
        return;
    }
#endif
    if (state == PresentTrialDone && trialMode == TrialClock && page != 3) {
        const auto &timing = trialTimings[0];
        const auto n = timing.frames;
        const auto outside = timing.batchWallUs > timing.deviceUs ? timing.batchWallUs - timing.deviceUs : 0;
        snprintf(buffer, capacity, "GPU CLOCK %uF us dev=%llu outside=%llu wall=%llu full=%llu",
                 n, (unsigned long long)(timing.deviceUs / n), (unsigned long long)(outside / n),
                 (unsigned long long)(timing.batchWallUs / n), (unsigned long long)(timing.totalUs / n));
    } else if (state == PresentTrialDone && trialMode == TrialDirect && (page == 1 || page == 2)) {
        const auto &timing = trialTimings[page - 1];
        const auto n = timing.frames;
        snprintf(buffer, capacity, "%s %uF us prep=%llu gpu=%llu wait=%llu total=%llu",
                 page == 1 ? "STAGE" : "DIRECT", n, (unsigned long long)(timing.prepUs / n),
                 (unsigned long long)(timing.gpuUs / n), (unsigned long long)(timing.waitUs / n),
                 (unsigned long long)(timing.totalUs / n));
    } else if (state == PresentTrialDone && (trialMode == TrialDirect || trialMode == TrialClock)) {
        const auto &stage = trialTimings[0];
        const auto &direct = trialTimings[1];
        snprintf(buffer, capacity, "GPU OK %u/%u f=%u poll=%u/%u irq=%llu wake=%u late=%u",
                 frames, limit, fence, stage.polls + direct.polls, stage.waits + direct.waits,
                 (unsigned long long)(stage.fenceIrqs + direct.fenceIrqs), stage.wakes + direct.wakes,
                 stage.late + direct.late);
    } else if (state == PresentTrialDone && trialMode == TrialBatches && (page == 1 || page == 2)) {
        const auto &timing = trialTimings[page - 1];
        const auto n = timing.frames;
        snprintf(buffer, capacity, "B%zu %uF us prep=%llu gpu=%llu wait=%llu chk=%llu late=%u",
                 trialBatchSizes[page - 1], n, (unsigned long long)(timing.prepUs / n),
                 (unsigned long long)(timing.gpuUs / n), (unsigned long long)(timing.waitUs / n),
                 (unsigned long long)(timing.checkUs / n), timing.late);
    } else if (state == PresentTrialDone && limit == 1) {
        snprintf(buffer, capacity, "GPU FRAME OK fence=%u samples=%u/%zu next=CPU", fence,
                 __atomic_load_n(&trialMatched, __ATOMIC_RELAXED), trialSamples);
    } else if (state == PresentTrialDone) {
        const auto average = __atomic_load_n(&presentTotalUs, __ATOMIC_RELAXED) / frames;
        const auto peak = __atomic_load_n(&presentPeakUs, __ATOMIC_RELAXED);
        snprintf(buffer, capacity, "GPU FRAMES OK %u/%u fence=%u avg=%lluus peak=%lluus",
                 frames, limit, fence, (unsigned long long)average, (unsigned long long)peak);
    } else if (state == PresentDisabled && (trialMode == TrialDirect || trialMode == TrialClock) &&
               __atomic_load_n(&directError, __ATOMIC_RELAXED)) {
        snprintf(buffer, capacity, "DIRECT blocked 0x%x stride=%llu/%zu CPU fallback",
                 __atomic_load_n(&directError, __ATOMIC_RELAXED),
                 (unsigned long long)__atomic_load_n(&presentStride, __ATOMIC_RELAXED), size_t(stride));
    } else if (state == PresentDisabled || state == PresentUnconfirmed) {
        const char *fallback = state == PresentDisabled ? "CPU fallback" : "DMA unconfirmed";
        snprintf(buffer, capacity, "GPU FRAME FAIL %u/%u 0x%x fence=%u %s",
                 frames, limit, __atomic_load_n(&presentError, __ATOMIC_RELAXED), fence, fallback);
    } else {
        snprintf(buffer, capacity, "GPU FRAME waiting %u/%u fence=%u", frames, limit, fence);
    }
}

#if defined(ERHAI_DPU_STREAM) && defined(ERHAI_S9_READBACK)
extern "C" bool erhai_dpu_late_trial_status(char *buffer, unsigned capacity, unsigned page)
{
    if (!__atomic_load_n(&dpuGestureReady, __ATOMIC_ACQUIRE)) return false;
    // Keep the startup process and rejection pages visible while the trial waits.
    if (page < 2 && __atomic_load_n(&presentState, __ATOMIC_ACQUIRE) == PresentTrial)
        return false;
    erhai_gpu_present_trial_status(buffer, capacity, page);
    return true;
}
#endif
#endif

extern "C" bool erhai_gpu_present_unconfirmed()
{
    return __atomic_load_n(&presentState, __ATOMIC_ACQUIRE) == PresentUnconfirmed;
}

#ifdef ERHAI_DPU_SURFACE_AUDIT
namespace { void auditDisplaySurface(IOMemoryMap *, uint64_t, uint32_t, uint32_t); }
#endif

extern "C" unsigned erhai_gpu_present(IOMemoryMap *source, IOMemoryMap *target,
                                      uint64_t sourceStride, uint32_t width, uint32_t height)
{
#ifdef ERHAI_DPU_SURFACE_AUDIT
    auditDisplaySurface(source, sourceStride, width, height);
#endif
    const unsigned state = __atomic_load_n(&presentState, __ATOMIC_ACQUIRE);
    const bool trial = state == PresentTrial;
    if (state != PresentReady && !trial) return 0;
#ifdef ERHAI_DPU_REAL_SURFACE
    if (trial && trialMode == TrialDpu) {
        if (!__atomic_load_n(&dpuGestureReady, __ATOMIC_ACQUIRE)) return 0;
#ifdef ERHAI_DPU_STREAM
        if (!__atomic_load_n(&dpuSwipeReady, __ATOMIC_ACQUIRE)) return 0;
#endif
        if (width != scanoutWidth || height != scanoutHeight || sourceStride != stride ||
            source->getLength() < frameBytes || target->getPhysicalAddress() != framePhysical ||
            target->getLength() != frameBytes) {
#ifdef ERHAI_DPU_STREAM
            return finishDpuStream(kIOReturnBadArgument);
        }
        return streamDpuSurface(source, target);
#else
            snprintf(dpuTrialResult, sizeof(dpuTrialResult), "DPU PREP incompatible stride=%llu size=%ux%u",
                     (unsigned long long)sourceStride, width, height);
        } else if (testDpuSurface(source, dpuTrialResult, sizeof(dpuTrialResult))) {
            __atomic_store_n(&presentState, unsigned(PresentUnconfirmed), __ATOMIC_RELEASE);
            return 2;
        }
        __atomic_store_n(&presentState, unsigned(PresentTrialDone), __ATOMIC_RELEASE);
        // Complete the request through the normal CPU copy after restoring GOP.
        return 0;
#endif
    }
#endif
    if (width != scanoutWidth || height != scanoutHeight || sourceStride < stride || source->getLength() < stride ||
        sourceStride > (source->getLength() - stride) / (scanoutHeight - 1) ||
        target->getPhysicalAddress() != framePhysical || target->getLength() != frameBytes ||
        (trial && !target->getVirtualAddress()))
        return stopPresent(kIOReturnBadArgument, false);

    auto *vm = g830.gpu_context.vm();
    if (!vm) return stopPresent(kIOReturnNotReady, false);
    IOReturn status = preparePresentTarget(vm, target->getMemoryDescriptor());
    if (status != kIOReturnSuccess) return stopPresent(status, false);
    __atomic_store_n(&presentStride, sourceStride, __ATOMIC_RELAXED);
    if (!trial && sourceStride == stride && !__atomic_load_n(&directError, __ATOMIC_RELAXED)) {
        const unsigned direct = presentDirect(vm, source->getMemoryDescriptor());
        if (direct || __atomic_load_n(&presentState, __ATOMIC_ACQUIRE) != PresentReady)
            return direct;
    } else if (!trial && sourceStride != stride) {
        // Once staging owns sourceIova, keep it. The compositor's layout
        // requires a row-pack before it can use the contiguous command stream.
        __atomic_store_n(&directError, unsigned(kIOReturnUnsupported), __ATOMIC_RELAXED);
    }

#if defined(ERHAI_S9_READBACK)
    const bool compare = trial && trialMode != TrialOriginal;
    // ABBA balances each mode across the beginning and end of each group.
    const bool profileClock = trial && trialMode == TrialClock;
    const unsigned phase = compare && !profileClock ? __atomic_load_n(&presentCount, __ATOMIC_RELAXED) % 4 : 0;
    const unsigned mode = phase == 1 || phase == 2;
    const bool compareDirect = trial && trialMode == TrialDirect;
    const bool directTrial = profileClock || (compareDirect && mode);
    const size_t packets = compareDirect || profileClock ? maxPacketsPerBatch : trialBatchSizes[mode];
#else
    constexpr bool directTrial = false;
#endif
    if (!directTrial) {
        status = prepareStagedSource(vm);
        if (status != kIOReturnSuccess) return stopPresent(status, false);
    }
    const uint64_t start = nowUs();
    auto *from = reinterpret_cast<const uint8_t *>(source->getVirtualAddress());
    [[maybe_unused]] const uint8_t *expectedBytes = from;
    uint64_t directHandle = 0;
    if (directTrial) {
#if defined(ERHAI_S9_READBACK)
        status = sourceStride == stride ?
            directSource.importSurface(source->getMemoryDescriptor(), frameBytes, g830.gpu_context.outputBits()) :
            kIOReturnUnsupported;
        if (status == kIOReturnSuccess)
            status = vm->map(&directSource, 0, directTrialIova, ArmSmmu4KRead, 0, 2, &directHandle);
        if (status != kIOReturnSuccess) {
            if (directSource.backed()) directSource.release();
            __atomic_store_n(&directError, unsigned(status), __ATOMIC_RELAXED);
            return stopPresent(status, false);
        }
#endif
    } else {
        auto *to = static_cast<uint8_t *>(presentSource.mapping());
        if (sourceStride == stride) {
            memcpy(to, from, frameBytes);
        } else {
            for (size_t row = 0; row < scanoutHeight; ++row)
                memcpy(to + row * stride, from + row * sourceStride, stride);
        }
        status = presentSource.publishForDevice(0, frameBytes, false);
        if (status != kIOReturnSuccess) return stopPresent(status, false);
        expectedBytes = to;
    }
    const uint64_t copyStart = nowUs();
    FrameResult result{};
#if defined(ERHAI_S9_READBACK)
    status = submitFrameCopy(frameBytes, result, packets, compare,
                             directTrial ? directTrialIova : sourceIova, profileClock);
    const uint64_t checkStart = compare ? nowUs() : 0;
    if (trial) __atomic_store_n(&trialFence, result.fence, __ATOMIC_RELAXED);
#else
    status = submitFrameCopy(frameBytes, result);
#endif
    if (status != kIOReturnSuccess && (result.step == 5 || result.step == 6)) return stopPresent(status, true);
    __asm__ volatile("dsb sy" ::: "memory");
    if (directHandle) {
        IOReturn cleanup = vm->unmap(directHandle);
        if (cleanup == kIOReturnSuccess) cleanup = directSource.release();
        if (cleanup != kIOReturnSuccess) return stopPresent(cleanup, false);
    }
    if (status != kIOReturnSuccess) return stopPresent(status, false);
#if defined(ERHAI_S9_READBACK)
    if (trial) {
        const auto *expected = reinterpret_cast<const uint32_t *>(expectedBytes);
        const auto *visible = reinterpret_cast<const volatile uint32_t *>(target->getVirtualAddress());
        unsigned matched = 0;
        for (size_t sample = 0; sample < trialSamples; ++sample) {
            const size_t word = sample * (frameBytes / sizeof(uint32_t) - 1) / (trialSamples - 1);
            if (visible[word] == expected[word]) ++matched;
        }
        __atomic_store_n(&trialMatched, matched, __ATOMIC_RELAXED);
        if (matched != trialSamples) return stopPresent(kIOReturnIOError, false);
        if (compare) {
            auto &timing = trialTimings[mode];
            ++timing.frames;
            timing.prepUs += copyStart - start;
            timing.gpuUs += result.microseconds;
            timing.waitUs += result.waitUs;
            timing.checkUs += nowUs() - checkStart;
            timing.late += result.lateWakes;
            timing.totalUs += nowUs() - start;
            timing.fenceIrqs += result.fenceIrqs;
            timing.deviceUs += result.deviceUs;
            timing.batchWallUs += result.batchWallUs;
            timing.waits += result.waitCalls;
            timing.polls += result.pollWaits;
            timing.wakes += result.wakes;
        }
    }
#endif
    finishPresent(start, copyStart, result, directTrial);
#if defined(ERHAI_S9_READBACK)
    if (trial && __atomic_load_n(&presentCount, __ATOMIC_RELAXED) == __atomic_load_n(&trialLimit, __ATOMIC_RELAXED))
        __atomic_store_n(&presentState, unsigned(PresentTrialDone), __ATOMIC_RELEASE);
#endif
    return 1;
}

extern "C" void erhai_gpu_present_status(char *buffer, unsigned capacity)
{
    snprintf(buffer, capacity, "PRESENT state=%u frames=%u direct=%u stride=%llu direct_error=0x%x fallback=%u error=0x%x prep_us=%llu gpu_us=%llu peak_us=%llu total_us=%llu\n",
             __atomic_load_n(&presentState, __ATOMIC_ACQUIRE),
             __atomic_load_n(&presentCount, __ATOMIC_ACQUIRE),
             __atomic_load_n(&directCount, __ATOMIC_RELAXED),
             __atomic_load_n(&presentStride, __ATOMIC_RELAXED),
             __atomic_load_n(&directError, __ATOMIC_RELAXED),
             __atomic_load_n(&presentFallbacks, __ATOMIC_RELAXED),
             __atomic_load_n(&presentError, __ATOMIC_RELAXED),
             __atomic_load_n(&presentStageUs, __ATOMIC_RELAXED),
             __atomic_load_n(&presentGpuUs, __ATOMIC_RELAXED),
             __atomic_load_n(&presentPeakUs, __ATOMIC_RELAXED),
             __atomic_load_n(&presentTotalUs, __ATOMIC_RELAXED));
    size_t used = strlen(buffer);
    for (size_t i = 0; i < sizeof(batchSizes) / sizeof(batchSizes[0]) && used < capacity; ++i) {
        const auto &sample = batchSamples[i];
        const auto frames = __atomic_load_n(&sample.frames, __ATOMIC_ACQUIRE);
        const auto gpu = __atomic_load_n(&sample.gpuUs, __ATOMIC_RELAXED);
        const auto total = __atomic_load_n(&sample.totalUs, __ATOMIC_RELAXED);
        const auto n = frames ? frames : 1;
        snprintf(buffer + used, capacity - used, "B%zu=%u/%llu/%llu%s",
                 batchSizes[i], frames, gpu / n, total / n,
                 i + 1 == sizeof(batchSizes) / sizeof(batchSizes[0]) ? "\n" : " ");
        used = strlen(buffer);
    }
}
