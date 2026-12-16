// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version

#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace Core {

// The registry lock protects JIT lifetimes during halt requests. It is never
// held across guest execution. Only the watchdog reads counters without it.
template <typename Jit>
class IOSJitRunRegistry {
public:
    void ResetCounters() {
        std::lock_guard lock{mutex};
        active.store(running.size(), std::memory_order_relaxed);
        entered.store(0, std::memory_order_relaxed);
        returned.store(0, std::memory_order_relaxed);
    }

    void Enter(Jit* jit) {
        std::lock_guard lock{mutex};
        running.push_back(jit);
        // All writers hold mutex, so publication needs no atomic read-modify-write.
        entered.store(entered.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        active.store(running.size(), std::memory_order_relaxed);
    }

    void Leave(Jit* jit) {
        std::lock_guard lock{mutex};
        if (running.back() == jit) {
            running.pop_back();
        } else {
            running.erase(std::find(running.begin(), running.end(), jit));
        }
        active.store(running.size(), std::memory_order_relaxed);
        returned.store(returned.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }

    std::size_t HaltAll() {
        std::lock_guard lock{mutex};
        for (auto* jit : running) {
            jit->HaltExecution();
        }
        return running.size();
    }

    // Preserve the existing independent snapshot fields and their ABI order.
    void ReadCounters(std::uint64_t* values) const {
        values[0] = active.load(std::memory_order_relaxed);
        values[1] = entered.load(std::memory_order_relaxed);
        values[2] = returned.load(std::memory_order_relaxed);
    }

private:
    std::mutex mutex;
    std::vector<Jit*> running;
    std::atomic<std::uint64_t> active{0}, entered{0}, returned{0};
};

} // namespace Core
