// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

namespace LibRetro::IOSBench {
// Sample on the emulation thread between frames, independently of deep
// profiling, drawable availability, interpolation or the flight recorder.
struct Counters {
    std::uint64_t guest_us{}, frames{}, native{}, fallback{}, jit_returns{};
    bool jit{}, pack{}, stale{};
};

struct Window {
    const char* cpu{"unconfirmed"};
    std::uint64_t frames{}, guest_us{}, native{}, fallback{}, jit_returns{};
    bool valid{};
};

inline Window Measure(const Counters& a, const Counters& b) {
    if (a.jit != b.jit || a.pack != b.pack || a.stale != b.stale || b.guest_us < a.guest_us ||
        b.frames < a.frames || b.native < a.native || b.fallback < a.fallback ||
        b.jit_returns < a.jit_returns)
        return {};
    Window result;
    result.guest_us = b.guest_us - a.guest_us;
    result.frames = b.frames - a.frames;
    result.native = b.native - a.native;
    result.fallback = b.fallback - a.fallback;
    result.jit_returns = b.jit_returns - a.jit_returns;
    if (b.jit && !result.jit_returns)
        return result;
    result.cpu = b.jit ? "dynarmic" : b.pack && !b.stale && result.native ? "aot" : "fastinterp";
    result.valid = true;
    return result;
}
} // namespace LibRetro::IOSBench
