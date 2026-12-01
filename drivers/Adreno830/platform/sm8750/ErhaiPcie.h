/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <stdint.h>

namespace ErhaiPcie {
enum class Window { Parf, Dbi, Atu, Config };
struct Io {
    void *context;
    bool (*controllerAccessible)(void *);
    uint32_t (*read)(void *, Window, uint32_t);
    void (*write)(void *, Window, uint32_t, uint32_t);
    bool (*setPerst)(void *, bool asserted);
    void (*delayUs)(void *, unsigned);
};
enum class Stage { Idle, Wrapper, RootPort, Reset, Training, Translation, Endpoint, Found };
struct Result {
    Stage stage{};
    uint32_t rootId{}, debug0{}, debug1{}, endpointId{}, linkStatus{};
    bool cleanupFailed{};
};

// Cold controller, GCC prepared, PERST# asserted. This step precedes QMP start.
bool prepare(const Io &, Result &);
// QMP and endpoint supplies must be ready. Success leaves the link up and disables the temporary iATU region.
bool identify(const Io &, Result &);
// Stop LTSSM after PERST# has been asserted by the board.
bool stopTraining(const Io &);
} // namespace ErhaiPcie
