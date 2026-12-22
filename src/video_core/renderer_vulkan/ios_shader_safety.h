// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <span>

namespace Vulkan::ShaderSafety {

// Minimal structural validation, not a replacement for SPIR-V validation.
constexpr bool HasSpirvHeader(std::span<const std::uint32_t> words) {
    return words.size() >= 5 && words[0] == 0x07230203 && words[3] != 0 && words[4] == 0;
}

inline constexpr auto CompileWaitLimit = std::chrono::seconds(30);

// One budget for both drain phases. Only the dependency currently blocking
// this scheduler worker can grant grace; never extend GPU driver deadlines.
class DrainBudget {
public:
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;
    enum class Result { Wait, DrainExpired, DependencyExpired };
    DrainBudget(Time start, Clock::duration ordinary)
        : normal{ordinary}, hard{start + std::max(ordinary, Clock::duration(CompileWaitLimit))},
          next{start + ordinary} {}
    Time Next() const {
        return next;
    }
    Result OnTimeout(Time now, Time dependency) {
        if (now >= hard) {
            return Result::DrainExpired;
        }
        if (now < next) {
            return Result::Wait; // A timed mutex can fail spuriously.
        }
        if (dependency != Time{}) {
            if (now >= dependency) {
                return Result::DependencyExpired;
            }
            grace = true;
            next = std::min({hard, dependency, now + std::chrono::milliseconds(50)});
            return Result::Wait;
        }
        if (grace) {
            // The required compile finished. Restore an ordinary stall budget,
            // capped by the original hard deadline, not the old compile deadline.
            grace = false;
            next = std::min(hard, now + normal);
            return Result::Wait;
        }
        return Result::DrainExpired;
    }

private:
    Clock::duration normal;
    Time hard;
    Time next;
    bool grace = false;
};

// Per-scheduler publication of successful driver submissions. The mutex
// protects the predicate/notification handshake only, never GPU/queue work.
class SubmissionGate {
public:
    enum class Result { Submitted, Failed, SubmitExpired, DependencyExpired };
    bool IsSubmitted(std::uint64_t tick) const {
        return last_submitted.load(std::memory_order_acquire) >= tick;
    }
    void Publish(std::uint64_t tick) {
        {
            std::lock_guard lock{mutex};
            if (tick <= last_submitted.load(std::memory_order_relaxed))
                return;
            last_submitted.store(tick, std::memory_order_release);
        }
        cv.notify_all();
    }
    template <typename Failed, typename Dependency>
    Result Wait(std::uint64_t tick, DrainBudget::Clock::duration ordinary, Failed failed,
                Dependency dependency) {
        if (failed())
            return Result::Failed;
        if (IsSubmitted(tick))
            return Result::Submitted;
        using Clock = DrainBudget::Clock;
        DrainBudget budget{Clock::now(), ordinary};
        std::unique_lock lock{mutex};
        for (;;) {
            if (failed())
                return Result::Failed;
            if (IsSubmitted(tick))
                return Result::Submitted;
            const auto now = Clock::now();
            if (now >= budget.Next()) {
                switch (budget.OnTimeout(now, dependency())) {
                case DrainBudget::Result::DrainExpired:
                    return Result::SubmitExpired;
                case DrainBudget::Result::DependencyExpired:
                    return Result::DependencyExpired;
                case DrainBudget::Result::Wait:
                    break;
                }
            }
            // Observe terminal failures/dependency changes even if the worker
            // never publishes. A normal publication wakes us immediately.
            cv.wait_until(lock, std::min(budget.Next(), now + std::chrono::milliseconds(50)));
        }
    }

private:
    std::atomic<std::uint64_t> last_submitted{0};
    std::mutex mutex;
    std::condition_variable cv;
};

} // namespace Vulkan::ShaderSafety
