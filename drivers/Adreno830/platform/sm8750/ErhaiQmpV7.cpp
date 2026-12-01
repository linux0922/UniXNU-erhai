/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "ErhaiQmpV7.h"
#include "ErhaiQmpV7Data.h"

namespace ErhaiQmpV7 {
namespace {
constexpr uint32_t powerBits = 3; // SW_PWRDN (active low) and REFCLK_DRV_DSBL.
constexpr uint32_t startBits = 3; // SERDES_START and PCS_START.
constexpr uint32_t resetBit = 1;
constexpr unsigned startDelayUs = 1000;
constexpr unsigned pollIntervalUs = 200;
constexpr unsigned timeoutUs = 10000;

template <unsigned Count>
void apply(const Io &io, uint32_t base, const RegisterValue (&table)[Count])
{
    for (const auto &entry : table)
        io.write(io.context, base + entry.offset, entry.value);
}
}

Result start(const Io &io)
{
    if (!io.csrAccessible || !io.read || !io.write || !io.setPipe || !io.delayUs ||
        !io.csrAccessible(io.context))
        return {Status::MissingPrerequisite, 0, true};

    const uint32_t reset = io.read(io.context, swReset);
    const uint32_t control = io.read(io.context, startControl);
    const uint32_t power = io.read(io.context, powerControl);
    if (reset == UINT32_MAX || control == UINT32_MAX || power == UINT32_MAX)
        return {Status::InvalidRead, UINT32_MAX, true};
    if (control & startBits)
        return {Status::Active, 0, true};

    io.write(io.context, powerControl, power | powerBits);
    apply(io, serdesBase, serdes);
    apply(io, txBase, tx);
    apply(io, rxBase, rx);
    apply(io, tx2Base, tx);
    apply(io, rx2Base, rx);
    apply(io, pcsBase, pcs);
    apply(io, pcs_miscBase, pcs_misc);
    if (!io.setPipe(io.context, true)) {
        io.write(io.context, powerControl, power);
        return {Status::PipeFailed, 0, true};
    }

    io.write(io.context, swReset, reset & ~resetBit);
    io.write(io.context, startControl, control | startBits);
    io.delayUs(io.context, startDelayUs);

    uint32_t pcsStatus = 0;
    for (unsigned waited = 0;; waited += pollIntervalUs) {
        pcsStatus = io.read(io.context, status);
        if (pcsStatus == UINT32_MAX)
            break;
        if (!(pcsStatus & phyBusy))
            return {Status::Ready, pcsStatus, false};
        if (waited == timeoutUs)
            break;
        io.delayUs(io.context, pollIntervalUs);
    }

    io.write(io.context, swReset, reset | resetBit);
    io.write(io.context, startControl, control);
    io.write(io.context, powerControl, power);
    const bool released = io.setPipe(io.context, false);
    return {pcsStatus == UINT32_MAX ? Status::InvalidRead : Status::TimedOut, pcsStatus, released};
}

bool stop(const Io &io)
{
    if (!io.csrAccessible(io.context)) return false;
    const uint32_t reset = io.read(io.context, swReset);
    const uint32_t control = io.read(io.context, startControl);
    const uint32_t power = io.read(io.context, powerControl);
    if (reset == UINT32_MAX || control == UINT32_MAX || power == UINT32_MAX) return false;
    io.write(io.context, swReset, reset | resetBit);
    io.write(io.context, startControl, control & ~startBits);
    io.write(io.context, powerControl, power & ~powerBits);
    return io.setPipe(io.context, false);
}

} // namespace ErhaiQmpV7
