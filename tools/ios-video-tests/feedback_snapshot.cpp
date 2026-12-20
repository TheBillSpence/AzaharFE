// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version

#include <array>
#include <cassert>
#include <random>
#include "video_core/renderer_vulkan/feedback_snapshot.h"

int main() {
    using Rect = Vulkan::FeedbackSnapshot::Rect;
    constexpr u32 w = 48, h = 24;
    constexpr Rect full{0, h, w, 0};
    Vulkan::FeedbackSnapshot history;
    std::array<u32, w * h> image{}, snapshot{};
    u64 tick = 1;
    auto refresh = [&] {
        const Rect area = history.RefreshArea(tick, full);
        for (u32 y = area.bottom; y < area.top; ++y) {
            for (u32 x = area.left; x < area.right; ++x) {
                snapshot[y * w + x] = image[y * w + x];
            }
        }
        assert(snapshot == image);
        history.Copied(tick);
        return area;
    };
    auto draw = [&](Rect area) {
        for (u32 y = area.bottom; y < area.top; ++y) {
            for (u32 x = area.left; x < area.right; ++x) {
                ++image[y * w + x];
            }
        }
        ++tick;
        history.AfterDraw(tick - 1, tick, area);
    };
    assert(refresh() == full);
    assert(refresh() == Rect{});
    draw({2, 5, 6, 1});
    draw({8, 9, 11, 4});
    assert((refresh() == Rect{2, 9, 11, 1}));
    draw({w, h, w, 0});
    assert(refresh() == Rect{});
    image.fill(255);
    ++tick; // Untracked cache invalidation, followed by a known draw.
    draw({0, 1, 1, 0});
    assert(refresh() == full);
    history.Reset(); // A blend-only copy can overwrite the shared snapshot.
    snapshot.fill(77);
    assert(refresh() == full);

    // Two separated draws before one read, with an older deferred
    // alpha write in the gap. Both strips fit in one copy command.
    Vulkan::FeedbackSnapshot sparse;
    sparse.Copied(1);
    const Rect middle{12, h, 18, 0};
    sparse.AfterDraw(1, 2, middle, 8);
    assert(!sparse.Request(2, full, 7, true).count);
    sparse.AfterDraw(2, 3, {0, h, 3, 0}, 7);
    sparse.AfterDraw(3, 4, {w - 3, h, w, 0}, 7);
    const auto strips = sparse.Request(4, full, 7, true);
    assert(strips.count == 2 && strips.Pixels() == 6 * h);
    assert(sparse.Request(4, full, 8, true).regions[0] == middle);
    assert(sparse.Request(5, full, 15, true).regions[0] == full);
    // A draw that repaired both batches already saved one copy. A later
    // alpha-only read can now leave the disjoint RGB writes for the next draw.
    Vulkan::FeedbackSnapshot lanes;
    const Rect rgb{0, h, 20, 0}, alpha{32, h, w, 0};
    assert(lanes.Request(1, full, 15, true).Pixels() == w * h);
    lanes.AfterDraw(1, 2, rgb, 7);
    assert(!lanes.Request(2, full, 8, true).count);
    lanes.AfterDraw(2, 3, full, 8);
    assert(lanes.Request(3, full, 15, true).Pixels() == w * h);
    lanes.AfterDraw(3, 4, rgb, 7);
    lanes.AfterDraw(4, 5, alpha, 8);
    assert(lanes.Request(5, full, 8, true).Pixels() == 16 * h);
    assert(lanes.Request(5, full, 7, true).Pixels() == 20 * h);
    lanes.AfterDraw(5, 6, rgb, 7);
    lanes.AfterDraw(6, 7, alpha, 8);
    assert(lanes.Request(7, full, 8, true).Pixels() == 36 * h);
    assert(!lanes.Request(7, full, 7, true).count);
    lanes.AfterDraw(7, 8, full, 0);
    lanes.AfterDraw(8, 9, alpha, 8);
    assert(lanes.RefreshArea(9, full) == full);
    assert(lanes.Request(9, full, 15, true).Pixels() == 16 * h);
    std::mt19937 rng{37};
    for (unsigned i = 0; i < 10000; ++i) {
        if (rng() % 31 == 0) {
            image.fill(rng());
            history.Reset(); // GPU clear or transfer, even if the tick has not advanced.
        } else {
            const u32 x = rng() % w, y = rng() % h;
            draw({x, static_cast<u32>(y + 1 + rng() % (h - y)),
                  static_cast<u32>(x + 1 + rng() % (w - x)), y});
        }
        if (rng() % 3 == 0) {
            refresh();
        }
    }
    refresh();
}
