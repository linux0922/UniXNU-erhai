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
    // Endpoint configuration dwords 0x00..0x1c, from the ID through BAR3.
    uint32_t config[8]{};
    uint32_t barSize{};      /* bytes, from the sizing write */
    bool cleanupFailed{};
};

// Cold controller, GCC prepared, PERST# asserted. This step precedes QMP start.
bool prepare(const Io &, Result &);
// QMP and endpoint supplies must be ready. Success leaves the link up and disables the temporary iATU region.
bool identify(const Io &, Result &);
// Assign an unconfigured 64-bit BAR0 with address decoding and bus mastering off. The link must be up (Stage::Found).
// Start at or above the requested base, aligned to the measured size, within the DT window 0x40300000..0x63ffffff.
bool configureBar(const Io &, Result &, uint32_t base);
// Probe MHI through BAR0, then restore the command words and close both outbound regions.
enum class BarProbe : uint32_t { Ready = 1, Preconditions, Mapping, Registers, Cleanup };
constexpr uint32_t MhiProbeMapBytes = 4096;
struct MhiSnapshot {
    uint32_t length{}, status{}, version{}, bhiOffset{}, bhieOffset{};
    uint32_t execEnv{UINT32_MAX};
};
BarProbe probeBar(const Io &, Result &, uint32_t (*readBar)(void *, uint32_t), void *context,
                  MhiSnapshot &);
// Stop LTSSM after PERST# has been asserted by the board.
bool stopTraining(const Io &);
} // namespace ErhaiPcie
