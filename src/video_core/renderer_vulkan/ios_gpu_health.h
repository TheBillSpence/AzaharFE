// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <thread>
#ifdef IOS
#include "citra_libretro/ios_flight_recorder.h"
#endif

namespace Vulkan::IOSGPU {

enum class Failure : std::uint64_t {
    TimelineWait = 1,
    FenceWait,
    QueueLock,
    QueueSubmit,
    WorkerDrain,
    WorkerBackpressure,
    DrawableAcquire,
    Present,
    DriverQuery,
    ShaderCompile,
    PipelineCompile,
    ShaderWait,
    SubmissionWait, // 13: target not submitted before bounded producer deadline
};

inline constexpr auto WaitLimit = std::chrono::seconds(5);
inline constexpr std::uint64_t WaitNanoseconds = 5'000'000'000ULL;

// A terminal failure is never cleared in a live session. First failure wins.
inline std::atomic<std::uint64_t> failure{0};
inline std::atomic<std::uint64_t> queued_tick{0};
inline std::atomic<std::uint64_t> submitted_tick{0};
inline std::atomic<std::uint64_t> completed_tick{0};
inline std::atomic<std::uint64_t> waiting_tick{0};
inline std::atomic<std::uint64_t> submit_stage{0};
inline std::atomic<std::uint64_t> acquire_deferred{0};

// Wait phase is captured before the scheduler scope restores its marker.
// 0 = not a scheduler wait, 1 = queue drain, 2 = execution mutex, 3 = submission.
enum class DrainPhase : std::uint64_t { None, Queue, Execution, Submission };
inline void Latch(Failure reason, std::uint64_t tick = 0,
                  DrainPhase wait = DrainPhase::None) {
    std::uint64_t expected = 0;
    const auto value = (tick << 8) | static_cast<std::uint64_t>(reason);
    const bool first = failure.compare_exchange_strong(expected, value, std::memory_order_release,
                                                       std::memory_order_relaxed);
#ifdef IOS
    if (first) {
        auto* record = AZFlight::core_record.load(std::memory_order_relaxed);
        AZFlight::Put(record, AZFlight::GpuFailure, value);
        AZFlight::Put(record, AZFlight::FailureWait, static_cast<std::uint64_t>(wait));
        AZFlight::Put(record, AZFlight::FailureWorker,
                      AZFlight::Get(record, AZFlight::SchedulerWorker));
        AZFlight::Put(record, AZFlight::FailureDriver,
                      AZFlight::Get(record, AZFlight::DriverWorker));
        AZFlight::Put(record, AZFlight::FailureMetal,
                      AZFlight::Get(record, AZFlight::MetalSubmit));
        AZFlight::Put(record, AZFlight::FailureDependencyDeadline,
                      AZFlight::Get(record, AZFlight::WorkerDependencyDeadline));
        AZFlight::Publish(record, AZFlight::FailureContextReady, value);
    }
#else
    (void)first;
    (void)wait;
#endif
}

inline bool Failed() {
    return failure.load(std::memory_order_acquire) != 0;
}

// Only after every graphics worker and device has been destroyed. A latched
// failure is never cleared here; callers must not reuse a failed live session.
inline void ResetCompletedSessionCounters() {
    queued_tick.store(0, std::memory_order_relaxed);
    submitted_tick.store(0, std::memory_order_relaxed);
    completed_tick.store(0, std::memory_order_relaxed);
    waiting_tick.store(0, std::memory_order_relaxed);
    submit_stage.store(0, std::memory_order_relaxed);
    acquire_deferred.store(0, std::memory_order_relaxed);
}

// The GPU may still own resources on this stack. Do not unwind it, signal a
// fabricated tick, unload the dylib, or destroy a live device. The independent
// frontend watchdog reports this terminal state and asks the user to reopen.
[[noreturn]] inline void Park() {
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}

[[noreturn]] inline void FailAndPark(Failure reason, std::uint64_t tick = 0) {
    Latch(reason, tick);
    Park();
}

inline void Check() {
    if (Failed()) {
        Park();
    }
}

// No driver calls or Vulkan locks: safe to sample while submission is stalled.
inline bool Snapshot(std::uint64_t* values, std::size_t count) {
    if (!values || count < 8) {
        return false;
    }
    const auto fault = failure.load(std::memory_order_acquire);
    values[0] = fault & 255;
    values[1] = fault >> 8;
    values[2] = queued_tick.load(std::memory_order_relaxed);
    values[3] = submitted_tick.load(std::memory_order_relaxed);
    values[4] = completed_tick.load(std::memory_order_relaxed);
    values[5] = waiting_tick.load(std::memory_order_relaxed);
    values[6] = submit_stage.load(std::memory_order_relaxed);
    values[7] = acquire_deferred.load(std::memory_order_relaxed);
    return true;
}

} // namespace Vulkan::IOSGPU
