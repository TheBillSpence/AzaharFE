// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>

namespace Vulkan::IOSShaderTrace {

enum class Stage : std::size_t {
    GLSL,
    ShaderModule,
    ShaderWait,
    PipelineDriver,
    PipelineWait,
    CacheSnapshot,
    TimelineWait,
    Count,
};

struct Counter {
    std::atomic<unsigned> active{0};
    std::atomic<unsigned> completed{0};
};

inline std::array<Counter, static_cast<std::size_t>(Stage::Count)> counters{};

class Scope {
public:
    explicit Scope(Stage stage) : counter{counters[static_cast<std::size_t>(stage)]} {
        counter.active.fetch_add(1, std::memory_order_relaxed);
    }
    ~Scope() {
        counter.completed.fetch_add(1, std::memory_order_relaxed);
        counter.active.fetch_sub(1, std::memory_order_release);
    }

    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    Counter& counter;
};

// Best-effort observation only. Never acquire a driver or worker mutex.
inline bool Snapshot(unsigned* values, std::size_t count) {
    if (!values || count < counters.size() * 2)
        return false;
    for (std::size_t i = 0; i < counters.size(); ++i) {
        values[i * 2] = counters[i].active.load(std::memory_order_acquire);
        values[i * 2 + 1] = counters[i].completed.load(std::memory_order_relaxed);
    }
    return true;
}

} // namespace Vulkan::IOSShaderTrace
