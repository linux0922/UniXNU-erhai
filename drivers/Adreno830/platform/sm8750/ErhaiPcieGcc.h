/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <stdint.h>
namespace ErhaiPcieGcc {

enum class Window { Gcc, Tcsr };
enum class Phase { Idle, Arguments, Domains, Sources, Branches, Reset, Ready, Restoring };
struct Io {
    void *context;
    uint32_t (*read)(void *, Window, uint32_t);
    void (*write)(void *, Window, uint32_t, uint32_t);
    void (*delayUs)(void *, unsigned);
};
struct SavedField {
    Window window;
    uint32_t offset, mask, original;
    bool rcg;
};
struct State {
    SavedField saved[16]{};
    unsigned count{};
    Phase phase{};
    uint32_t lastOffset{}, lastValue{};
};

// The caller owns PCIe0 and its clock votes. It must hold PERST# asserted and prepare supplies and interconnect.
// On failure, restore any partial changes; phase and lastOffset/lastValue describe the failed operation.
bool prepare(const Io &, State &);
bool setPipe(const Io &, State &, bool usePhy);
// Stop the link and PHY before restoring the clock and domain votes. A failed restore can be retried.
bool restore(const Io &, State &);

} // namespace ErhaiPcieGcc
