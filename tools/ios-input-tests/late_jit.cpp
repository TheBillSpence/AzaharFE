// SPDX-License-Identifier: GPL-3.0-or-later
#include <cassert>
#include <string_view>
#include "citra_libretro/ios_benchmark.h"
#include "citra_libretro/ios_slice_control.h"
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
static void TestBenchmark() {
    using namespace LibRetro::IOSBench;
    Counters a{}, b{};
    b.guest_us = 5000000;
    b.frames = 100;
    auto w = Measure(a, b);
    assert(w.valid && std::string_view(w.cpu) == "fastinterp");
    assert(w.frames == 100 && w.guest_us == 5000000);
    assert(!Measure(b, a).valid);
    b.jit = true;
    assert(!Measure(a, b).valid); // Mixed window during late promotion.
    a.jit = true;
    assert(!Measure(a, b).valid); // No actual guest returns.
    b.jit_returns = 150;
    w = Measure(a, b);
    assert(w.valid && std::string_view(w.cpu) == "dynarmic" && w.jit_returns == 150);
    a.jit = b.jit = false;
    b.jit_returns = 0;
    a.pack = b.pack = true;
    b.fallback = 4;
    assert(std::string_view(Measure(a, b).cpu) == "fastinterp");
    b.native = 11;
    w = Measure(a, b);
    assert(w.valid && std::string_view(w.cpu) == "aot" && w.native == 11 && w.fallback == 4);
    b.stale = true;
    assert(!Measure(a, b).valid);
    a.stale = true;
    assert(std::string_view(Measure(a, b).cpu) == "fastinterp");
}

static void TestSliceControl() {
    using LibRetro::SliceControl;
    std::atomic<bool> stopping{}, paused{}, waiting{true};
    std::atomic<std::uint64_t> progress{};
    const SliceControl control{&stopping, &paused, &waiting, &progress};
    assert(control.Valid() && !SliceControl{}.Valid());
    auto partial = control;
    partial.progress = nullptr;
    assert(!partial.Valid());
    std::uint64_t expected{};
    for (unsigned frame = 0; frame < 24; ++frame) {
        for (unsigned i = 0; i < 4096; ++i) {
            waiting = frame == 0 && i < 137;
            stopping = i % 23 == 3;
            paused = i % 37 == 9;
            if (i && (waiting || i == 1 || (i & 63) == 0))
                ++expected;
            assert(control.Poll(i) == (stopping || paused));
            assert(progress == expected);
        }
    }
}

int main() {
    TestSliceControl();
    TestBenchmark();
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
