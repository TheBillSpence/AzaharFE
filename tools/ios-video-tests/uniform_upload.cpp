// Copyright 2026 AzaharFE contributors
// Licensed under GPLv2 or any later version

#include <array>
#include <cassert>
#include <iostream>
#include <vector>
#include "video_core/renderer_vulkan/ios_uniform_upload.h"

using Vulkan::UniformUploadPlan;

// Model the latest reader of each allocation. Keep a constant vertex block at
// the start of the ring and vary PICA / fragment data over many submissions.
static unsigned CountBlockedWraps(bool renew) {
    constexpr u32 capacity = 8 * 1024 * 1024;
    std::vector<u64> readers;
    std::array<std::size_t, 3> bindings{};
    u64 last_use = 0;
    u32 offset = 0;
    unsigned blocked = 0;
    for (u64 tick = 1; tick <= 600; ++tick) {
        for (unsigned draw = 0; draw < 480; ++draw) {
            auto plan = UniformUploadPlan::ForDraw(!readers.empty(), renew ? last_use : tick, tick,
                                                   draw % 2 == 0, false, draw % 3 == 0);
            // Blocks rounded up to 256 bytes as an example alignment.
            const auto size = [&] {
                return plan.pica * 1792u + plan.vertex * 256u + plan.fragment * 1536u;
            };
            if (offset + size() > capacity) {
                // A GPU four submissions behind still owns a recently reused head.
                blocked += readers.front() + 4 > tick;
                offset = 0;
                readers.clear();
                plan = {true, true, true};
            }
            if (size()) {
                if (plan.pica)
                    bindings[0] = readers.size();
                if (plan.vertex)
                    bindings[1] = readers.size();
                if (plan.fragment)
                    bindings[2] = readers.size();
                readers.push_back(tick);
                offset += size();
            }
            for (const auto binding : bindings) {
                assert(binding < readers.size());
                if (renew)
                    assert(readers[binding] == tick);
                readers[binding] = tick;
            }
            last_use = tick;
        }
    }
    return blocked;
}

int main() {
    for (u32 mask = 0; mask < 8; ++mask) {
        for (bool init : {false, true}) {
            for (u64 last : {6, 7}) {
                const auto plan =
                    UniformUploadPlan::ForDraw(init, last, 7, mask & 1, mask & 2, mask & 4);
                const bool full = !init || last != 7;
                assert(plan.pica == (full || (mask & 1)));
                assert(plan.vertex == (full || (mask & 2)));
                assert(plan.fragment == (full || (mask & 4)));
            }
        }
    }
    const unsigned old_waits = CountBlockedWraps(false);
    const unsigned new_waits = CountBlockedWraps(true);
    assert(old_waits > 0 && new_waits == 0);
    std::cout << "Uniform ring model, blocked wraps " << old_waits << " -> " << new_waits << '\n';
}
