/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "ErhaiWifiMmio.h"

namespace ErhaiWifiMmio {
namespace {
constexpr uint32_t pinMask = 0x3ff, outputEnable = 1u << 9, latch = 2;
constexpr uint32_t pullDown = 1, pullUp = 3;
constexpr uint32_t wlanDrive = 3u << 6; // 8 mA
constexpr uint32_t clockRequestFunction = 1u << 2;
constexpr uint32_t domainReady = 1u << 16;
constexpr uint32_t clockOff = 1u << 31;

uint32_t read(const Board &board, Window window, uint32_t offset)
{
    if ((offset & 3) || offset > ranges[unsigned(window)].bytes - 4) return UINT32_MAX;
    return board.bus.read(board.bus.context, window, offset);
}

void write(const Board &board, Window window, uint32_t offset, uint32_t value)
{
    if ((offset & 3) || offset > ranges[unsigned(window)].bytes - 4)
        return;
    if (window == Window::Config && ((offset != 0x10 && offset != 0x14 && (offset != 4 || (value & ~2u))) ||
        read(board, Window::Atu, 4) != (1u << 31) || read(board, Window::Atu, 0) != 4 ||
        read(board, Window::Atu, 0x14) != (1u << 24))) return;
    board.bus.write(board.bus.context, window, offset, value);
}

bool update(const Board &board, Window pin, uint32_t offset, uint32_t mask, uint32_t value)
{
    const uint32_t previous = read(board, pin, offset);
    if (previous == UINT32_MAX) return false;
    if ((previous & mask) != value)
        write(board, pin, offset, (previous & ~mask) | value);
    const uint32_t current = read(board, pin, offset);
    return current != UINT32_MAX && (current & mask) == value;
}

bool output(const Board &board, Window pin, uint32_t drive, bool high)
{
    // Set and verify the latch before selecting GPIO output.
    return update(board, pin, 4, latch, high ? latch : 0) &&
           update(board, pin, 0, pinMask, drive | pullDown | outputEnable);
}

bool clockRequest(Board &board, bool enable)
{
    if (!enable && !board.clockRequestSaved) return true;
    if (enable && !board.clockRequestSaved) {
        const uint32_t value = read(board, Window::ClockRequest, 0);
        if (value == UINT32_MAX) return false;
        board.savedClockRequest = value & pinMask;
        board.clockRequestSaved = true;
    }
    const uint32_t config = enable ? pullUp | clockRequestFunction : board.savedClockRequest;
    if (!update(board, Window::ClockRequest, 0, pinMask, config)) return false;
    if (!enable) board.clockRequestSaved = false;
    return true;
}

bool accessible(const Board &board, uint32_t domain, uint32_t reset)
{
    const uint32_t power = read(board, Window::Gcc, domain);
    const uint32_t resetState = read(board, Window::Gcc, reset);
    return power != UINT32_MAX && (power & domainReady) && !(resetState & 1);
}

bool clockRunning(const Board &board, uint32_t offset, bool hwGate)
{
    const uint32_t value = read(board, Window::Gcc, offset);
    return value != UINT32_MAX && (!(value & clockOff) || (hwGate && (value & 2)));
}

Window pcieWindow(ErhaiPcie::Window window)
{
    constexpr Window map[] = {Window::Parf, Window::Dbi, Window::Atu, Window::Config};
    return map[unsigned(window)];
}

Window gccWindow(ErhaiPcieGcc::Window window)
{
    return window == ErhaiPcieGcc::Window::Gcc ? Window::Gcc : Window::Tcsr;
}
}

Bus bindMappedBus(MappedBus &mapped)
{
    if (!mapped.delayUs) return {};
    for (const auto *base : mapped.base)
        if (!base) return {};
    return {&mapped,
        [](void *p, Window window, uint32_t offset) {
            return static_cast<MappedBus *>(p)->base[unsigned(window)][offset / 4];
        },
        [](void *p, Window window, uint32_t offset, uint32_t value) {
            static_cast<MappedBus *>(p)->base[unsigned(window)][offset / 4] = value;
#if defined(__aarch64__)
            __asm__ volatile("dsb sy" ::: "memory");
#else
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
        },
        [](void *p, unsigned us) { static_cast<MappedBus *>(p)->delayUs(us); }};
}

ErhaiWifi::Io bind(Board &board, const Sm8750CmdDb *db, const Sm8750RpmhIo *rpmh)
{
    if (!board.bus.read || !board.bus.write || !board.bus.delayUs || !board.noc.acquire || !board.noc.release)
        return {};
    const auto delay = [](void *p, unsigned us) {
        const auto &bus = static_cast<Board *>(p)->bus;
        bus.delayUs(bus.context, us);
    };
    return {&board, db, rpmh,
        {&board,
            [](void *p, ErhaiPcieGcc::Window w, uint32_t off) {
                return read(*static_cast<Board *>(p), gccWindow(w), off);
            },
            [](void *p, ErhaiPcieGcc::Window w, uint32_t off, uint32_t value) {
                write(*static_cast<Board *>(p), gccWindow(w), off, value);
            }, delay},
        {&board,
            [](void *p) {
                const auto &b = *static_cast<Board *>(p);
                return accessible(b, 0x6b008, 0x6b000) && clockRunning(b, 0x6b040, true);
            },
            [](void *p, ErhaiPcie::Window w, uint32_t off) {
                return read(*static_cast<Board *>(p), pcieWindow(w), off);
            },
            [](void *p, ErhaiPcie::Window w, uint32_t off, uint32_t value) {
                write(*static_cast<Board *>(p), pcieWindow(w), off, value);
            },
            [](void *p, bool asserted) { return output(*static_cast<Board *>(p), Window::Perst, 0, !asserted); },
            delay},
        {&board,
            [](void *p) {
                const auto &b = *static_cast<Board *>(p);
                const uint32_t ref = read(b, Window::Tcsr, 0);
                return accessible(b, 0x6c004, 0x6c01c) && ref != UINT32_MAX && (ref & 1) &&
                       clockRunning(b, 0x6b040, true) && clockRunning(b, 0x6b044, false) &&
                       clockRunning(b, 0x6b064, false);
            },
            [](void *p, uint32_t off) { return read(*static_cast<Board *>(p), Window::Phy, off); },
            [](void *p, uint32_t off, uint32_t value) { write(*static_cast<Board *>(p), Window::Phy, off, value); },
            nullptr, delay},
        [](void *p, bool enable) { return output(*static_cast<Board *>(p), Window::Wlan, wlanDrive, enable); },
        [](void *p, bool enable) { return clockRequest(*static_cast<Board *>(p), enable); },
        [](void *p, const Sm8750RpmhRequest &request) {
            const auto &noc = static_cast<Board *>(p)->noc;
            return noc.acquire(noc.context, request);
        },
        [](void *p) {
            const auto &noc = static_cast<Board *>(p)->noc;
            return noc.release(noc.context);
        },
        nullptr};   /* readRail: the board supplies its own power monitor */
}
} // namespace ErhaiWifiMmio
