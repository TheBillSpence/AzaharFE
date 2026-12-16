// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version

#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <thread>
#include "core/arm/dynarmic/ios_jit_run_registry.h"

struct TestJit {
    std::atomic<unsigned> halts{0};
    void HaltExecution() {
        ++halts;
    }
};

int main() {
    Core::IOSJitRunRegistry<TestJit> runs;
    std::array<TestJit, 4> cores{};
    std::uint64_t values[3]{};
    assert(runs.HaltAll() == 0);
    runs.Enter(&cores[0]);
    runs.Enter(&cores[1]);
    runs.Leave(&cores[0]);
    assert(runs.HaltAll() == 1);
    assert(cores[0].halts == 0 && cores[1].halts == 1);
    runs.ReadCounters(values);
    assert(values[0] == 1 && values[1] == 2 && values[2] == 1);
    runs.Leave(&cores[1]);
    runs.ResetCounters();
    runs.ReadCounters(values);
    assert(values[0] == 0 && values[1] == 0 && values[2] == 0);

    constexpr unsigned iterations = 25000;
    std::atomic<unsigned> ready{0};
    std::atomic<bool> start{false};
    std::array<std::thread, 4> threads;
    for (unsigned i = 0; i < threads.size(); ++i) {
        threads[i] = std::thread([&, i] {
            runs.Enter(&cores[i]);
            ++ready;
            while (!start.load()) {
                std::this_thread::yield();
            }
            runs.Leave(&cores[i]);
            for (unsigned n = 1; n < iterations; ++n) {
                runs.Enter(&cores[i]);
                runs.Leave(&cores[i]);
            }
        });
    }
    while (ready.load() != threads.size()) {
        std::this_thread::yield();
    }
    assert(runs.HaltAll() == cores.size());
    runs.ReadCounters(values);
    assert(values[0] == cores.size() && values[1] == cores.size() && values[2] == 0);
    start = true;
    for (unsigned i = 0; i < iterations; ++i) {
        runs.ReadCounters(values);
        assert(values[0] <= cores.size());
        assert(runs.HaltAll() <= cores.size());
    }
    for (auto& thread : threads) {
        thread.join();
    }
    runs.ReadCounters(values);
    assert(values[0] == 0 && values[1] == cores.size() * iterations && values[2] == values[1]);
    assert(runs.HaltAll() == 0);
}
