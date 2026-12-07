// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>

namespace Common {

struct AsyncHandle {
public:
    enum class State { Pending, Ready, Failed };
    AsyncHandle(bool is_done_ = false) : state{is_done_ ? State::Ready : State::Pending} {}

    [[nodiscard]] bool IsDone() const noexcept {
        return state.load(std::memory_order_acquire) != State::Pending;
    }
    [[nodiscard]] bool IsReady() const noexcept {
        return state.load(std::memory_order_acquire) == State::Ready;
    }

    void WaitDone() noexcept {
        std::unique_lock lock{mutex};
        condvar.wait(lock, [this] { return IsDone(); });
    }

    bool WaitDoneFor(std::chrono::steady_clock::duration timeout) noexcept {
        std::unique_lock lock{mutex};
        return condvar.wait_for(lock, timeout, [this] { return IsDone(); });
    }

    bool WaitDoneUntil(std::chrono::steady_clock::time_point deadline) noexcept {
        std::unique_lock lock{mutex};
        return condvar.wait_until(lock, deadline, [this] { return IsDone(); });
    }

    // Both terminal outcomes wake every waiter. The handle must be published
    // before success; a failed opportunistic cache lookup is not terminal.
    void MarkDone(bool success = true) noexcept {
        std::scoped_lock lock{mutex};
        if (!IsDone()) {
            state.store(success ? State::Ready : State::Failed, std::memory_order_release);
            condvar.notify_all();
        }
    }

private:
    std::condition_variable condvar;
    std::mutex mutex;
    std::atomic<State> state{State::Pending};
};

} // namespace Common
