// A queued IOSurface already has an I/O descriptor. Wire that descriptor
// directly so the scanout copy sees the producer's physical pages.
IOReturn NativeAdrenoMemory::importSurface(IOMemoryDescriptor *source, size_t bytes, unsigned bits)
{
    if (backed() || spans_ || quarantined_) return kIOReturnBusy;
    if (!source || !bytes || (bytes & 4095) || bytes > source->getLength() ||
        bytes > 256u * 1024u * 1024u || !outputWidth(bits)) return kIOReturnBadArgument;

    NativeAdrenoCpuState cpu{};
    IOReturn status = NativeAdrenoQueryCpu4K(&cpu);
    if (status != kIOReturnSuccess) return status;
    source->retain();
    status = source->prepare(kIODirectionOut);
    if (status != kIOReturnSuccess) {
        source->release();
        return status;
    }
    imported_ = source;
    prepared_ = true;
    read_only_ = true;
    bytes_ = bytes;
    span_capacity_ = bytes / 4096;
    spans_ = IONewData(NativeAdrenoPhysicalSpan, span_capacity_);
    if (!spans_) {
        release();
        return kIOReturnNoMemory;
    }
    const uint64_t limit = UINT64_C(1) << bits;
    for (size_t offset = 0; offset < bytes; offset += 4096) {
        IOByteCount length = 0;
        const addr64_t physical = imported_->getPhysicalSegment(offset, &length, kIOMemoryMapperNone);
        if (!physical || (physical & 4095) || length < 4096 || physical > limit - 4096) {
            release();
            return kIOReturnUnsupported;
        }
        if (span_count_ && physical == spans_[span_count_ - 1].physical + spans_[span_count_ - 1].bytes)
            spans_[span_count_ - 1].bytes += 4096;
        else
            spans_[span_count_++] = {offset, physical, 4096};
    }
    __atomic_fetch_add(&liveImports, 1u, __ATOMIC_RELAXED);
    live_import_ = true;
    return kIOReturnSuccess;
}
