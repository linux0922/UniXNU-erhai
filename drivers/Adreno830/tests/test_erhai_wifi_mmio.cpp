/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "ErhaiWifiMmio.h"
#include <cassert>
#include <map>
#include <utility>
#include <vector>

using namespace ErhaiWifiMmio;
using Key = std::pair<Window, uint32_t>;
struct Test {
    std::map<Key, uint32_t> regs;
    std::vector<std::pair<Key, uint32_t>> writes;
    Key drop{Window::Count, 0};

    Bus bus() {
        return {this,
            [](void *p, Window w, uint32_t off) { return static_cast<Test *>(p)->regs[{w, off}]; },
            [](void *p, Window w, uint32_t off, uint32_t value) {
                auto &t = *static_cast<Test *>(p);
                t.writes.push_back({{w, off}, value});
                if (t.drop != Key{w, off}) t.regs[{w, off}] = value;
            },
            [](void *, unsigned) {}};
    }
};
int main() {
    static_assert(ranges[unsigned(Window::Perst)].address == 0x0f100000 + 102 * 0x1000);
    static_assert(ranges[unsigned(Window::ClockRequest)].address == 0x0f100000 + 103 * 0x1000);
    static_assert(ranges[unsigned(Window::Wlan)].address == 0x0f100000 + 16 * 0x1000);
    Test t;
    Board b{t.bus(), {nullptr, [](void *, const Sm8750RpmhRequest &) { return true; }, [](void *) { return true; }}};
    const auto io = bind(b, nullptr, nullptr);
    t.regs[{Window::Perst, 4}] = 3;
    t.regs[{Window::Perst, 0}] = 0x4000;
    assert(io.pcie.setPerst(io.pcie.context, true));
    assert((t.writes[0] == std::make_pair(Key{Window::Perst, 4}, 1u)));
    assert((t.writes[1] == std::make_pair(Key{Window::Perst, 0}, 0x4201u)));
    assert(io.pcie.setPerst(io.pcie.context, false));
    assert((t.regs[{Window::Perst, 4}] & 2) != 0);

    t.drop = {Window::Wlan, 4};
    assert(!io.setWlanEnable(io.context, true));
    assert((t.regs[{Window::Wlan, 0}] == 0));
    t.drop = {Window::Count, 0};
    assert(io.setWlanEnable(io.context, true));
    assert((t.regs[{Window::Wlan, 0}] == 0x2c1));

    t.regs[{Window::ClockRequest, 0}] = 0x4280;
    assert(io.setClockRequest(io.context, true));
    assert(io.setClockRequest(io.context, true));
    assert((t.regs[{Window::ClockRequest, 0}] == 0x4007));
    assert(io.setClockRequest(io.context, false));
    assert((t.regs[{Window::ClockRequest, 0}] == 0x4280));

    assert(!io.phy.csrAccessible(io.phy.context));
    t.regs[{Window::Gcc, 0x6c004}] = 1u << 16;
    t.regs[{Window::Tcsr, 0}] = 1;
    t.regs[{Window::Gcc, 0x6b040}] = 0x80000002;
    assert(io.phy.csrAccessible(io.phy.context));
    t.regs[{Window::Gcc, 0x6b064}] = 1u << 31;
    assert(!io.phy.csrAccessible(io.phy.context));
    assert(!io.pcie.controllerAccessible(io.pcie.context));

    const auto count = t.writes.size();
    io.pcie.write(io.pcie.context, ErhaiPcie::Window::Config, 0, 0);
    io.pcie.write(io.pcie.context, ErhaiPcie::Window::Config, 0x10, 0xffffffffu);
    io.phy.write(io.phy.context, 0x2000, 0);
    assert(t.writes.size() == count);
    assert(io.pcie.read(io.pcie.context, ErhaiPcie::Window::Dbi, 1) == UINT32_MAX);
    t.regs[{Window::Atu, 0}] = 4;
    t.regs[{Window::Atu, 4}] = 1u << 31;
    t.regs[{Window::Atu, 0x14}] = 1u << 24;
    io.pcie.write(io.pcie.context, ErhaiPcie::Window::Config, 4, 6);
    io.pcie.write(io.pcie.context, ErhaiPcie::Window::Config, 0x10, 0x40300004);
    io.pcie.write(io.pcie.context, ErhaiPcie::Window::Config, 0x14, 0);
    assert(t.writes.size() == count + 2);
    assert((t.regs[{Window::Config, 0x10}] == 0x40300004));

    MappedBus mapped{};
    assert(!bindMappedBus(mapped).read);
}
