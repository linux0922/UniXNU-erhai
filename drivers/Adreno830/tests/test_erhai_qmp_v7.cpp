/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "ErhaiQmpV7.h"
#include "ErhaiQmpV7Data.h"
#include <cassert>
#include <vector>

using namespace ErhaiQmpV7;

struct Mock {
    struct Write { unsigned offset, value; };
    std::vector<Write> writes;
    unsigned regs[windowBytes / 4]{};
    unsigned reads = 0, elapsed = 0, readsUntilReady = 0;
    unsigned pipeOnAt = 0, pipeChanges = 0;
    bool accessible = true, pipe = false, clockEnableFails = false, clockDisableFails = false;

    Mock() {
        regs[swReset / 4] = 0x81;
        regs[powerControl / 4] = 0x80;
    }

    Io io() {
        return {this,
            [](void *p) { return static_cast<Mock *>(p)->accessible; },
            [](void *p, unsigned offset) {
                auto &m = *static_cast<Mock *>(p);
                assert(offset % 4 == 0 && offset < windowBytes && m.accessible);
                ++m.reads;
                if (offset == status) {
                    assert(m.pipe && m.elapsed >= 1000 && (m.regs[startControl / 4] & 3) == 3);
                    if (m.readsUntilReady != 0) {
                        --m.readsUntilReady;
                        return phyBusy;
                    }
                }
                return m.regs[offset / 4];
            },
            [](void *p, unsigned offset, unsigned value) {
                auto &m = *static_cast<Mock *>(p);
                assert(offset % 4 == 0 && offset < windowBytes && m.accessible && offset != status);
                if (offset == startControl && (value & 3)) assert(m.pipe && m.regs[swReset / 4] == 0x80);
                m.regs[offset / 4] = value;
                m.writes.push_back({offset, value});
            },
            [](void *p, bool enable) {
                auto &m = *static_cast<Mock *>(p);
                ++m.pipeChanges;
                if (enable) {
                    m.pipeOnAt = m.writes.size();
                    assert(m.regs[powerControl / 4] == 0x83 && m.regs[swReset / 4] == 0x81);
                    if (m.clockEnableFails) return false;
                } else {
                    assert(m.regs[powerControl / 4] == 0x80 && m.regs[swReset / 4] == 0x81);
                    if (m.clockDisableFails) return false;
                }
                m.pipe = enable;
                return true;
            },
            [](void *p, unsigned time) { static_cast<Mock *>(p)->elapsed += time; },
        };
    }
};

static void checkSequence(const Mock &m) {
    assert(m.writes[0].offset == 0x440 && m.writes[0].value == 0x83);
    assert(m.pipeOnAt == 124);
    assert(m.writes[m.pipeOnAt].offset == 0x400);
    assert(m.writes[m.pipeOnAt + 1].offset == 0x444);
    unsigned i = 1;
    const auto check = [&](unsigned base, const auto &table) {
        for (const auto &entry : table) {
            assert(m.writes[i].offset == base + entry.offset && m.writes[i].value == entry.value);
            ++i;
        }
    };
    check(0, serdes);
    check(0x1000, tx);
    check(0x1200, rx);
    check(0x1800, tx);
    check(0x1a00, rx);
    check(0x400, pcs);
    check(0x800, pcs_misc);
    assert(i == m.pipeOnAt);
}

int main() {
    Mock inaccessible;
    inaccessible.accessible = false;
    assert(start(inaccessible.io()).status == Status::MissingPrerequisite);
    assert(inaccessible.reads == 0 && inaccessible.writes.empty() && inaccessible.pipeChanges == 0);

    Mock active;
    active.regs[startControl / 4] = 1;
    assert(start(active.io()).status == Status::Active && active.writes.empty());

    Mock invalid;
    invalid.regs[powerControl / 4] = UINT32_MAX;
    assert(start(invalid.io()).status == Status::InvalidRead && invalid.writes.empty());

    Mock ready;
    ready.readsUntilReady = 2;
    const auto ok = start(ready.io());
    assert(ok.status == Status::Ready && !ok.pipeReleased && ready.pipe);
    assert(ready.elapsed == 1400 && ready.pipeChanges == 1);
    checkSequence(ready);

    Mock clockFailed;
    clockFailed.clockEnableFails = true;
    assert(start(clockFailed.io()).status == Status::PipeFailed);
    assert(clockFailed.writes.size() == clockFailed.pipeOnAt + 1 && !clockFailed.pipe);

    Mock stalled;
    stalled.regs[status / 4] = phyBusy;
    const auto timeout = start(stalled.io());
    assert(timeout.status == Status::TimedOut && timeout.pcsStatus == phyBusy);
    assert(timeout.pipeReleased && !stalled.pipe && stalled.elapsed == 11000);
    assert(stalled.regs[swReset / 4] == 0x81 && stalled.regs[startControl / 4] == 0);

    Mock badStatus;
    badStatus.regs[status / 4] = UINT32_MAX;
    badStatus.clockDisableFails = true;
    const auto failed = start(badStatus.io());
    assert(failed.status == Status::InvalidRead && !failed.pipeReleased && badStatus.pipe);
}
