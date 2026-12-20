// SPDX-License-Identifier: GPL-3.0-or-later
#include <cassert>
#include "common/bounded_threadsafe_queue.h"
#include <stdexcept>
#include "core/arm/ios_cpu_switch.h"
using namespace Core::IOSCPU;
using namespace std::chrono_literals;
struct CPU {
    static inline unsigned live{};
    unsigned id;
    explicit CPU(unsigned index) : id(index) { ++live; }
    ~CPU() { --live; }
};
int main() {
    // A full diagnostics queue must return immediately even if no consumer runs.
    Common::MPSCQueue<unsigned, 4> queue;
    for (unsigned i = 0; i < 4; ++i) assert(queue.TryEmplace(i));
    for (unsigned i = 0; i < 10000; ++i) assert(!queue.TryEmplace(i));
    unsigned value{};
    for (unsigned i = 0; i < 4; ++i) assert(queue.TryPop(value) && value == i);
    assert(queue.TryEmplace(42u) && queue.TryPop(value) && value == 42u);
    LatePermission poll{};
    const auto start = LatePermission::Clock::time_point{};
    assert(!poll.Due(start, true, false, false));
    poll.armed = true;
    assert(poll.Due(start, false, false, false));
    assert(!poll.Due(start + 499ms, false, false, false));
    assert(poll.Due(start + 500ms, false, false, false));
    assert(!poll.Due(start + 501ms, true, true, false));
    assert(!poll.Due(start + 501ms, true, false, true));
    assert(poll.Due(start + 502ms, true, false, false));
    poll.armed = false;
    assert(!poll.Due(start + 5s, true, false, false));
    for (unsigned n : {2u, 4u}) {
        for (unsigned fail = 0; fail <= n; ++fail) {
            for (bool throws : {false, true}) {
                assert(!CPU::live);
                std::array<std::unique_ptr<CPU>, 4> installed{};
                unsigned count{};
                bool ready = false;
                try {
                    ready = StageAll<CPU>(n, [&](unsigned i) {
                        assert(!count);
                        if (i == fail && throws) throw std::runtime_error("preparation");
                        return i == fail ? nullptr : std::make_unique<CPU>(i);
                    }, [&](unsigned i, std::unique_ptr<CPU> next) noexcept {
                        assert(CPU::live == n && next->id == i);
                        ++count;
                        installed[i] = std::move(next);
                    });
                } catch (const std::runtime_error&) {
                    assert(throws && fail < n);
                }
                assert(ready == (fail == n) && count == (ready ? n : 0));
                assert(CPU::live == count);
            }
        }
    }
    assert(!CPU::live);
}
