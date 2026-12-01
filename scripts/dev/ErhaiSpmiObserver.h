/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <stdint.h>

namespace ErhaiSpmiObserver {
constexpr unsigned maxApids = 1024, channelStride = 0x20;
constexpr uint32_t statusDone = 1, statusError = 0xe;
struct State {
    uint32_t held{};
    int pending = -1;
};
enum class Result { Ok, Invalid, Busy, Timeout, Error };

template <class Read, class Write, class Delay>
Result read(State &state, unsigned apid, uint8_t reg, uint8_t *out, unsigned bytes,
            Read rd, Write wr, Delay delay)
{
    if (apid >= maxApids || !out || bytes == 0 || bytes > 8 || unsigned(reg) + bytes > 256)
        return Result::Invalid;
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&state.held, &expected, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return Result::Busy;
    const auto finish = [&](Result rc) {
        __atomic_store_n(&state.held, 0u, __ATOMIC_RELEASE);
        return rc;
    };
    if (state.pending >= 0) {
        const uint32_t stateWord = rd(unsigned(state.pending) * channelStride + 8);
        if (stateWord == UINT32_MAX || !(stateWord & statusDone)) return finish(Result::Busy);
        state.pending = -1;
    }

    const uint32_t ch = apid * channelStride;
    wr(ch, (1u << 27) | (uint32_t(reg) << 4) | (bytes - 1));
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        const uint32_t status = rd(ch + 8);
        if (status != UINT32_MAX && (status & statusDone)) {
            if (status & statusError) return finish(Result::Error);
            uint32_t word = rd(ch + 0x18);
            for (unsigned i = 0; i < bytes; ++i) {
                if (i == 4) word = rd(ch + 0x1c);
                out[i] = uint8_t(word >> ((i & 3) * 8));
            }
            return finish(Result::Ok);
        }
        delay(1);
    }
    state.pending = int(apid);
    return finish(Result::Timeout);
}
} // namespace ErhaiSpmiObserver
