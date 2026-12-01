/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "ErhaiPcieGcc.h"

extern "C" volatile uint32_t sm8750_gcc_vote_owner;

namespace ErhaiPcieGcc {
namespace {
constexpr auto gcc = Window::Gcc;
constexpr auto tcsr = Window::Tcsr;
constexpr uint32_t vote0 = 0x52000, vote8 = 0x52008, collapse = 0x5214c;
constexpr uint32_t controllerGdsc = 0x6b004, phyGdsc = 0x6c000;
constexpr uint32_t gdscOn = 1u << 16, retain = 1u << 11;
constexpr uint32_t aux = 0x6b084, rateChange = 0x6b068, pipeMux = 0x6b080;
constexpr uint32_t cfgMask = (1u << 20) | (3u << 12) | (7u << 8) | 31u;
constexpr uint32_t rootOff = 1u << 31, rootEnable = 2, update = 1;
constexpr uint32_t pipeSelect = 3, pipeTcxo = 2;
constexpr uint32_t lockTag = 0x57494649; // WIFI

bool wait(const Io &io, State &s, uint32_t offset, uint32_t mask, uint32_t wanted, unsigned timeout)
{
    for (unsigned elapsed = 0;; ++elapsed) {
        s.lastOffset = offset;
        s.lastValue = io.read(io.context, gcc, offset);
        if (s.lastValue == UINT32_MAX) return false;
        if ((s.lastValue & mask) == wanted) return true;
        if (elapsed == timeout) return false;
        io.delayUs(io.context, 1);
    }
}

bool edit(const Io &io, State &s, Window window, uint32_t offset, uint32_t mask, uint32_t wanted, bool save)
{
    const bool shared = window == gcc && (offset == vote0 || offset == vote8 || offset == collapse);
    s.lastOffset = offset;
    if (shared) {
        for (unsigned elapsed = 0;; elapsed += 10) {
            uint32_t expected = 0;
            if (__atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, lockTag, false,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
                break;
            s.lastValue = expected;
            if (elapsed == 50000) return false;
            io.delayUs(io.context, 10);
        }
    }
    const uint32_t old = s.lastValue = io.read(io.context, window, offset);
    bool ok = old != UINT32_MAX;
    if (ok && (old & mask) != wanted) {
        if (save) {
            if (s.count == sizeof s.saved / sizeof *s.saved) {
                if (shared) __atomic_store_n(&sm8750_gcc_vote_owner, 0u, __ATOMIC_RELEASE);
                return false;
            }
            const uint32_t changed = (old ^ wanted) & mask;
            s.saved[s.count++] = {window, offset, changed, old & changed, false};
        }
        io.write(io.context, window, offset, (old & ~mask) | wanted);
        s.lastValue = io.read(io.context, window, offset);
        ok = s.lastValue != UINT32_MAX && (s.lastValue & mask) == wanted;
    }
    if (shared) __atomic_store_n(&sm8750_gcc_vote_owner, 0u, __ATOMIC_RELEASE);
    return ok;
}

bool programSource(const Io &io, State &s, uint32_t command, uint32_t cfg)
{
    if (!wait(io, s, command, update, 0, 500)) return false;
    const uint32_t oldCommand = s.lastValue;
    if (!edit(io, s, gcc, command, rootEnable, rootEnable, false)) return false;
    bool ok = wait(io, s, command, rootOff, 0, 500) &&
        edit(io, s, gcc, command + 4, cfgMask, cfg, false);
    if (ok) {
        const uint32_t value = io.read(io.context, gcc, command);
        ok = value != UINT32_MAX;
        if (ok) {
            io.write(io.context, gcc, command, value | update);
            ok = wait(io, s, command, update, 0, 500);
        }
    }
    if (!ok) {
        const uint32_t failedOffset = s.lastOffset, failedValue = s.lastValue;
        if (!(io.read(io.context, gcc, command) & update))
            (void)edit(io, s, gcc, command, rootEnable, oldCommand & rootEnable, false);
        s.lastOffset = failedOffset;
        s.lastValue = failedValue;
        return false;
    }
    return edit(io, s, gcc, command, rootEnable, oldCommand & rootEnable, false);
}

bool source(const Io &io, State &s, uint32_t command, uint32_t cfg)
{
    const uint32_t original = io.read(io.context, gcc, command + 4);
    if (original == UINT32_MAX) return false;
    // When CFG already matches, still reject a previous unfinished update.
    if ((original & cfgMask) == cfg) return wait(io, s, command, update, 0, 500);
    if (s.count + 2 > sizeof s.saved / sizeof *s.saved || !wait(io, s, command, update, 0, 500))
        return false;
    s.saved[s.count++] = {gcc, command, rootEnable, s.lastValue & rootEnable, false};
    s.saved[s.count++] = {gcc, command, cfgMask, original & cfgMask, true};
    return programSource(io, s, command, cfg);
}
}

bool prepare(const Io &io, State &s)
{
    if (s.phase != Phase::Idle || s.count) return false;
    s.phase = Phase::Arguments;
    if (!io.read || !io.write || !io.delayUs) return false;
    // A domain that is already up may belong to another driver. A cold start must not reset it.
    if (!wait(io, s, controllerGdsc + 4, gdscOn, 0, 0) ||
        !wait(io, s, phyGdsc + 4, gdscOn, 0, 0))
        return false;

    s.phase = Phase::Domains;
    if (!edit(io, s, gcc, collapse, 5, 0, true) ||
        !wait(io, s, controllerGdsc + 4, gdscOn, gdscOn, 2000) ||
        !wait(io, s, phyGdsc + 4, gdscOn, gdscOn, 2000))
        return false;
    io.delayUs(io.context, 1);
    if (!edit(io, s, gcc, controllerGdsc, retain, retain, true) ||
        !edit(io, s, gcc, phyGdsc, retain, retain, true))
        return false;

    s.phase = Phase::Sources;
    // Confirm GPLL0 lock before selecting it. Preserve the shared PLL's vote and configuration.
    if (!wait(io, s, 0, 1u << 31, 1u << 31, 500) ||
        !source(io, s, aux, 0) || !source(io, s, rateChange, (6u << 8) | 5u) ||
        !wait(io, s, pipeMux, 0, 0, 0))
        return false;
    // Save the complete selector even if it entered on TCXO and changes only when the PHY starts.
    s.saved[s.count++] = {gcc, pipeMux, pipeSelect, s.lastValue & pipeSelect, false};
    if (!edit(io, s, gcc, pipeMux, pipeSelect, pipeTcxo, false) ||
        !edit(io, s, tcsr, 0, 1, 1, true))
        return false;

    s.phase = Phase::Branches;
    constexpr uint32_t nocVotes = (1u << 11) | (1u << 12) | (1u << 19) | (1u << 20) | (1u << 22);
    if (!edit(io, s, gcc, vote0, nocVotes, nocVotes, true) ||
        !edit(io, s, gcc, vote8, 0x7f, 0x7f, true))
        return false;
    io.delayUs(io.context, 10);
    // These branches are not hardware-gated. PIPE remains parked on TCXO until QMP is configured.
    if (!wait(io, s, 0x6b044, rootOff, 0, 200) || !wait(io, s, 0x6b01c, rootOff, 0, 200) ||
        !wait(io, s, 0x6b064, rootOff, 0, 200))
        return false;

    s.phase = Phase::Reset;
    const uint32_t resets[] = {0x6b000, 0x6c01c};
    for (const uint32_t reset : resets) {
        const uint32_t initial = io.read(io.context, gcc, reset);
        if (initial == UINT32_MAX || !edit(io, s, gcc, reset, 1, 1, true)) return false;
        io.delayUs(io.context, 1000);
        if (!edit(io, s, gcc, reset, 1, 0, (initial & 1) != 0)) return false;
        io.delayUs(io.context, 1000);
    }
    s.phase = Phase::Ready;
    return true;
}

bool setPipe(const Io &io, State &s, bool usePhy)
{
    return s.phase == Phase::Ready && edit(io, s, gcc, pipeMux, pipeSelect, usePhy ? 0 : pipeTcxo, false);
}

bool restore(const Io &io, State &s)
{
    s.phase = Phase::Restoring;
    while (s.count) {
        const auto &field = s.saved[s.count - 1];
        const bool ok = field.rcg ? programSource(io, s, field.offset, field.original) :
            edit(io, s, field.window, field.offset, field.mask, field.original, false);
        if (!ok) return false;
        --s.count;
        if (field.offset == collapse) io.delayUs(io.context, 500);
    }
    s.phase = Phase::Idle;
    return true;
}
} // namespace ErhaiPcieGcc

