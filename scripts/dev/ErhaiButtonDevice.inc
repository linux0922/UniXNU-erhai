// SPDX-License-Identifier: BSD-2-Clause-Patent
// Members of the existing NativeHidInput device. Both report 2 producers run
// on its work loop so a synthetic Home press cannot release a physical key.
    ErhaiButtonReader buttonReader;
    IOTimerEventSource *buttonTimer = nullptr;
    bool buttonOwner = false;
    uint8_t buttonMask = 0, buttonSample = 0;
    unsigned buttonStable = 0, buttonMisses = 0;

    IOReturn sendConsumerReport(uint8_t keys, bool home) {
        const uint8_t report[] = {2, (uint8_t)(keys | (home ? 1u : 0u))};
        auto *buffer = IOBufferMemoryDescriptor::withBytes(report, sizeof report, kIODirectionNone);
        const IOReturn result = buffer ? handleReport(buffer, 0, 0) : kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        return result;
    }

    static void sampleButtons(OSObject *owner, IOTimerEventSource *source) {
        auto *self = OSDynamicCast(NativeHidInput, owner);
        if (!self) return;
        if (__atomic_load_n(&erhai_button_stats[0], __ATOMIC_RELAXED) == 1) {
            if (!self->hasEventDriverCached()) {
                source->setTimeoutMS(250);
                return;
            }
            if (!self->buttonReader.prepare()) {
                __atomic_store_n(&erhai_button_stats[0], -2, __ATOMIC_RELAXED);
                return;
            }
            __atomic_store_n(&erhai_button_stats[0], 2, __ATOMIC_RELAXED);
        }
        uint8_t keys = 0;
        if (self->buttonReader.sample(keys)) {
            self->buttonMisses = 0;
            if (keys != self->buttonSample) {
                self->buttonSample = keys;
                self->buttonStable = 0;
            }
            if (self->buttonStable < 3) ++self->buttonStable;
            __atomic_store_n(&erhai_button_stats[0], 3, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&erhai_button_stats[3], 1, __ATOMIC_RELAXED);
            self->buttonStable = 0;
            if (self->buttonMisses < 5) ++self->buttonMisses;
        }
        // Three samples 10 ms apart cover the stock GPIO's 15 ms debounce.
        // After repeated I/O errors release the last key instead of holding it.
        if (self->buttonStable == 3 || self->buttonMisses == 5) {
            const uint8_t target = self->buttonMisses ? 0 : self->buttonSample;
            if (target != self->buttonMask) {
                if (self->sendConsumerReport(target, self->down) == kIOReturnSuccess) {
                    self->buttonMask = target;
                    __atomic_store_n(&erhai_button_stats[1], target, __ATOMIC_RELAXED);
                    __atomic_fetch_add(&erhai_button_stats[2], 1, __ATOMIC_RELAXED);
                } else {
                    __atomic_fetch_add(&erhai_button_stats[3], 1, __ATOMIC_RELAXED);
                }
            }
        }
        source->setTimeoutMS(10);
    }

    void startButtons() {
        unsigned enabled = 0;
        if (touchOnly || !buttonOwner ||
            !PE_parse_boot_argn("erhai-buttons", &enabled, sizeof enabled) || enabled != 1) return;
        buttonTimer = IOTimerEventSource::timerEventSource(this, &NativeHidInput::sampleButtons);
        if (!buttonTimer || inputLoop->addEventSource(buttonTimer) != kIOReturnSuccess) {
            OSSafeReleaseNULL(buttonTimer);
            __atomic_store_n(&erhai_button_stats[0], -1, __ATOMIC_RELAXED);
            return;
        }
        __atomic_store_n(&erhai_button_stats[0], 1, __ATOMIC_RELAXED);
        buttonTimer->setTimeoutMS(250);
    }

    void stopButtons() {
        if (!buttonTimer) return;
        buttonTimer->cancelTimeout();
        inputLoop->removeEventSource(buttonTimer);
        OSSafeReleaseNULL(buttonTimer);
        if (buttonMask) sendConsumerReport(0, down);
        buttonReader.close();
    }
