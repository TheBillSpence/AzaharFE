// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once

#include <chrono>

// Owned by the video producer. CPU readback stops the Metal worker for the
// session, so a long gap between video callbacks must not exhaust its timeout.
class AZMetalProgress {
public:
    using Clock = std::chrono::steady_clock;
    enum class Action { Wait, ReportRetry, Readback };

    void Reset() {
        *this = {};
    }

    unsigned Attempts() const {
        return attempts;
    }

    // Call only while no queue acceptance has been observed. A queued blit
    // alone is not acceptance. A bridge error always requests immediate handoff.
    Action Poll(Clock::time_point now, int result, bool hasGeometry) {
        if (result < 0)
            return Action::Readback;
        if (!attempts || geometry != hasGeometry) {
            Reset();
            geometry = hasGeometry;
            first = last = now;
        }
        ++attempts;
        const auto gap = now - last;
        last = now;
        // Charge normal frame intervals in full down to four callbacks/s.
        // Layout startup without a valid rectangle keeps its wall-clock limit.
        constexpr auto maxGap = std::chrono::milliseconds(250);
        if (hasGeometry && gap > maxGap)
            busy += maxGap;
        else
            busy += gap;

        constexpr auto timeout = std::chrono::seconds(2);
        if (busy >= timeout)
            return Action::Readback;
        if (!reported && now - first >= timeout) {
            reported = true;
            return Action::ReportRetry;
        }
        return Action::Wait;
    }

private:
    Clock::time_point first{}, last{};
    Clock::duration busy{};
    unsigned attempts = 0;
    bool geometry = false;
    bool reported = false;
};
