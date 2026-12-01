/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <stdint.h>

namespace ErhaiQmpV7 {

constexpr uint32_t windowBytes = 0x2000;
constexpr uint32_t phyBusy = 1u << 6;

struct Io {
    void *context;
    // The parent PCIe driver checks PHY supply, GDSC, CSR clocks and external reset.
    bool (*csrAccessible)(void *);
    uint32_t (*read)(void *, uint32_t offset);
    // The MMIO backend orders each write before a subsequent register access.
    void (*write)(void *, uint32_t offset, uint32_t value);
    // The clock backend owns the PIPE vote and restores its entry state on failure.
    bool (*setPipe)(void *, bool enabled);
    void (*delayUs)(void *, unsigned);
};

enum class Status {
    Ready,
    MissingPrerequisite,
    Active,
    InvalidRead,
    PipeFailed,
    TimedOut,
};

struct Result {
    Status status;
    uint32_t pcsStatus;
    bool pipeReleased;
};

Result start(const Io &io);
// Called with PERST# asserted, while CSR clocks and supplies remain available.
bool stop(const Io &io);

} // namespace ErhaiQmpV7
