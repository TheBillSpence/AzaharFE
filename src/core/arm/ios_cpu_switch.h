// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <chrono>
#include <memory>
#include <utility>

namespace Core::IOSCPU {
template <class CPU, class Prepare, class Commit>
bool StageAll(unsigned cores, Prepare prepare, Commit commit) {
    std::array<std::unique_ptr<CPU>, 4> staged{};
    if (!cores || cores > staged.size())
        return false;
    for (unsigned i = 0; i < cores; ++i) {
        staged[i] = prepare(i);
        if (!staged[i])
            return false;
    }
    for (unsigned i = 0; i < cores; ++i)
        commit(i, std::move(staged[i]));
    return true;
}

struct LatePermission {
    using Clock = std::chrono::steady_clock;
    Clock::time_point next{};
    bool armed{};
    bool Due(Clock::time_point now, bool resumed, bool suspended, bool stopping) {
        if (!armed || suspended || stopping || (!resumed && now < next))
            return false;
        next = now + std::chrono::milliseconds(500);
        return true;
    }
};
} // namespace Core::IOSCPU
