// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once

#ifdef IOS
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>

namespace AzaharProfile {
enum class Section : std::size_t {
    CoreExecution,
    DynarmicJIT,
    JITInitialization,
    KernelSVC,
    KernelScheduler,
    PicaCommands,
    SoftwareTriangles,
    ScreenDecode,
    DSPMix,
    AudioOutput,
    PicaOuterWall,
    PicaThreadCPU,
    PicaSemaphoreWait,
    PicaWorkerDrain,
    PicaSubmissionWait,
    Count,
};
constexpr std::size_t SectionCount = static_cast<std::size_t>(Section::Count);
using Clock = std::chrono::steady_clock;

struct Counter {
    std::atomic<std::uint64_t> ns{0};
    std::atomic<std::uint64_t> calls{0};
};
inline std::array<Counter, SectionCount> counters{};
inline std::atomic<bool> profiling_enabled{false};

// These guest data-memory callbacks run on the core thread, where snapshots
// are collected. The direct-page-table path does not invoke them.
inline thread_local std::uint64_t guest_reads = 0;
inline thread_local std::uint64_t guest_writes = 0;
inline thread_local std::uint64_t guest_code_fetches = 0;
inline thread_local std::uint64_t tick_queries = 0;
inline thread_local std::uint64_t tick_commits = 0;
inline thread_local std::uint64_t sw_triangles = 0;
inline thread_local std::uint64_t sw_rows = 0;
inline thread_local std::uint64_t sw_jobs = 0;
inline thread_local std::uint64_t sw_inline = 0;
inline thread_local std::uint64_t pica_register_noops = 0;
inline thread_local unsigned pica_depth = 0;
inline thread_local unsigned pica_wait_depth = 0;

inline std::uint64_t ThreadCpuNs() {
    timespec ts{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0)
        return 0;
    return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
           static_cast<std::uint64_t>(ts.tv_nsec);
}

inline void AddSample(Section section, std::uint64_t ns) {
    auto& counter = counters[static_cast<std::size_t>(section)];
    counter.ns.fetch_add(ns, std::memory_order_relaxed);
    counter.calls.fetch_add(1, std::memory_order_relaxed);
}

inline bool Enabled() {
    return profiling_enabled.load(std::memory_order_relaxed);
}

inline void NotePicaRegisterNoop() {
    if (Enabled())
        ++pica_register_noops;
}

inline void Configure(bool enabled) {
    profiling_enabled.store(false, std::memory_order_relaxed);
    for (auto& counter : counters) {
        counter.ns.store(0, std::memory_order_relaxed);
        counter.calls.store(0, std::memory_order_relaxed);
    }
    guest_reads = 0;
    guest_writes = 0;
    guest_code_fetches = 0;
    tick_queries = 0;
    tick_commits = 0;
    sw_triangles = sw_rows = sw_jobs = sw_inline = 0;
    pica_register_noops = 0;
    profiling_enabled.store(enabled, std::memory_order_relaxed);
}

class Scope final {
public:
    explicit Scope(Section section_) : section(section_), active(Enabled()) {
        if (!active)
            return;
        started = Clock::now();
        if (section == Section::PicaCommands) {
            outer_pica = pica_depth++ == 0;
            if (outer_pica)
                cpu_started = ThreadCpuNs();
        }
    }
    ~Scope() {
        if (!active)
            return;
        const auto elapsed = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - started).count());
        AddSample(section, elapsed);
        if (section == Section::PicaCommands) {
            --pica_depth;
            if (outer_pica) {
                AddSample(Section::PicaOuterWall, elapsed);
                const auto cpu_end = ThreadCpuNs();
                if (cpu_started && cpu_end >= cpu_started)
                    AddSample(Section::PicaThreadCPU, cpu_end - cpu_started);
            }
        }
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    Section section;
    bool active;
    bool outer_pica = false;
    std::uint64_t cpu_started = 0;
    Clock::time_point started{};
};

// Attribute only waits made inside the PICA scope on the same thread. Count
// the outermost measured wait to avoid double-counting nested renderer calls.
class PicaWaitScope final {
public:
    explicit PicaWaitScope(Section section_) : section(section_) {
        if (pica_depth == 0)
            return;
        active = true;
        outer = pica_wait_depth++ == 0;
        if (outer)
            started = Clock::now();
    }
    ~PicaWaitScope() {
        if (!active)
            return;
        --pica_wait_depth;
        if (outer)
            AddSample(section, static_cast<std::uint64_t>(
                                   std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       Clock::now() - started)
                                       .count()));
    }
    PicaWaitScope(const PicaWaitScope&) = delete;
    PicaWaitScope& operator=(const PicaWaitScope&) = delete;

private:
    Section section;
    bool active = false;
    bool outer = false;
    Clock::time_point started{};
};

struct Snapshot {
    std::array<std::uint64_t, SectionCount> ns{};
    std::array<std::uint64_t, SectionCount> calls{};
    std::uint64_t reads = 0;
    std::uint64_t writes = 0;
    std::uint64_t code_fetches = 0;
    std::uint64_t timer_queries = 0;
    std::uint64_t timer_commits = 0;
    std::uint64_t triangles = 0;
    std::uint64_t rows = 0;
    std::uint64_t jobs = 0;
    std::uint64_t inline_triangles = 0;
    std::uint64_t register_noops = 0;

    double Milliseconds(Section section) const {
        return static_cast<double>(ns[static_cast<std::size_t>(section)]) / 1'000'000.0;
    }
};

inline Snapshot TakeSnapshot() {
    Snapshot result;
    for (std::size_t i = 0; i < SectionCount; ++i) {
        result.ns[i] = counters[i].ns.exchange(0, std::memory_order_relaxed);
        result.calls[i] = counters[i].calls.exchange(0, std::memory_order_relaxed);
    }
    result.reads = guest_reads;
    result.writes = guest_writes;
    result.code_fetches = guest_code_fetches;
    result.timer_queries = tick_queries;
    result.timer_commits = tick_commits;
    result.triangles = sw_triangles;
    result.rows = sw_rows;
    result.jobs = sw_jobs;
    result.inline_triangles = sw_inline;
    result.register_noops = pica_register_noops;
    pica_register_noops = 0;
    guest_reads = 0;
    guest_writes = 0;
    guest_code_fetches = 0;
    tick_queries = 0;
    tick_commits = 0;
    sw_triangles = sw_rows = sw_jobs = sw_inline = 0;
    return result;
}
} // namespace AzaharProfile
#endif
