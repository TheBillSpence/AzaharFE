// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once

#include <cassert>
#include <initializer_list>
#include "AZMetalProgress.h"

inline void TestMetalProgress() {
    using namespace std::chrono_literals;
    using Action = AZMetalProgress::Action;
    const auto start = AZMetalProgress::Clock::time_point{};
    AZMetalProgress progress;

    // Five polls straddling a long pipeline build used to trigger readback.
    // These are synthetic times; the phone only reports the aggregate count.
    for (auto t : {0ms, 16ms, 33ms, 50ms})
        assert(progress.Poll(start + t, 0, true) == Action::Wait);
    assert(progress.Poll(start + 3050ms, 1, true) == Action::ReportRetry);
    assert(progress.Attempts() == 5);
    assert(progress.Poll(start + 8650ms, 0, true) == Action::Wait);
    progress.Reset(); // The asynchronous present was accepted.
    assert(progress.Attempts() == 0);

    // Busy and queued-without-acceptance must both eventually time out.
    for (int result : {0, 1}) {
        progress.Reset();
        for (int i = 0; i < 100; ++i)
            assert(progress.Poll(start + i * 20ms, result, true) == Action::Wait);
        assert(progress.Poll(start + 2s, result, true) == Action::Readback);
    }
    progress.Reset();
    for (int i = 0; i < 8; ++i)
        assert(progress.Poll(start + i * 1s, 0, true) != Action::Readback);
    assert(progress.Poll(start + 8s, 0, true) == Action::Readback);

    progress.Reset();
    assert(progress.Poll(start, 0, false) == Action::Wait);
    assert(progress.Poll(start + 2s, 0, false) == Action::Readback);
    progress.Reset();
    assert(progress.Poll(start, 0, false) == Action::Wait);
    assert(progress.Poll(start + 3s, 0, true) == Action::Wait);
    assert(progress.Attempts() == 1);
    assert(progress.Poll(start + 3s, -1, true) == Action::Readback);
}
