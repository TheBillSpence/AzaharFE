// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version

#pragma once

#include <algorithm>
#include <array>
#include "common/math_util.h"

namespace Vulkan {

// At most one copy command. Two intersecting rectangles can be expressed
// as three disjoint horizontal bands, avoiding overlapping destination writes.
struct FeedbackCopy {
    using Rect = Common::Rectangle<u32>;
    std::array<Rect, 3> regions{};
    u32 count{};

    static u64 Area(Rect r) {
        return u64{r.right - r.left} * (r.top - r.bottom);
    }

    u64 Pixels() const {
        u64 total = 0;
        for (u32 i = 0; i < count; ++i) {
            total += Area(regions[i]);
        }
        return total;
    }

    static Rect Bounds(Rect a, Rect b) {
        if (!Area(a) || !Area(b)) {
            return Area(a) ? a : b;
        }
        return {std::min(a.left, b.left), std::max(a.top, b.top), std::max(a.right, b.right),
                std::min(a.bottom, b.bottom)};
    }

    static FeedbackCopy Single(Rect r) {
        FeedbackCopy result;
        result.Append(r);
        return result;
    }

    static FeedbackCopy Both(Rect a, Rect b) {
        const Rect box = Bounds(a, b);
        if (Area(box) <= Area(a) + Area(b)) {
            return Single(box);
        }
        FeedbackCopy result;
        const u32 lo = std::max(a.bottom, b.bottom);
        const u32 hi = std::min(a.top, b.top);
        if (lo >= hi || a.right <= b.left || b.right <= a.left) {
            result.Append(a);
            result.Append(b);
        } else {
            const Rect lower = a.bottom < b.bottom ? a : b;
            const Rect upper = a.top > b.top ? a : b;
            result.Append({lower.left, lo, lower.right, lower.bottom});
            result.Append({box.left, hi, box.right, lo});
            result.Append({upper.left, upper.top, upper.right, hi});
        }
        return result;
    }

private:
    void Append(Rect r) {
        if (Area(r)) {
            regions[count++] = r;
        }
    }
};

// The current batch is the original renderer's damage since its last request.
// Keep one additional batch when none of its writes can affect a sampler.
// Every issued rectangle is paid for by a current or a previously deferred
// batch. Never merge if the bounding box would cost more than both together.
class FeedbackSnapshot {
public:
    using Rect = FeedbackCopy::Rect;

    bool Tracking() const {
        return tick != 0;
    }
    void Reset() {
        tick = 0;
    }

    void Copied(u64 version) {
        tick = version;
        current = {};
        pending = {};
    }

    void AfterDraw(u64 before, u64 after, Rect bounds, u32 writes = 15) {
        if (!Tracking() || tick != before || after != before + 1 || bounds.right < bounds.left ||
            bounds.top < bounds.bottom) {
            Reset();
            return;
        }
        tick = after;
        if (FeedbackCopy::Area(bounds)) {
            current.bounds = FeedbackCopy::Bounds(current.bounds, bounds);
            current.channels |= writes;
        }
    }

    // Control estimate for this exact request, independent of pending work.
    Rect RefreshArea(u64 version, Rect full) const {
        if (!Tracking() || tick != version || !Contains(full, current.bounds)) {
            return full;
        }
        return current.bounds;
    }

    FeedbackCopy Request(u64 version, Rect full, u32 reads) {
        if (!Tracking() || tick != version || !Contains(full, current.bounds) ||
            !Contains(full, pending.bounds)) {
            Copied(version);
            return FeedbackCopy::Single(full);
        }
        const Batch a = pending;
        const Batch b = current.channels ? current : Batch{};
        pending = {};
        current = {};
        const bool need_a = (a.channels & reads) != 0;
        const bool need_b = (b.channels & reads) != 0;
        if (need_a && need_b) {
            return FeedbackCopy::Both(a.bounds, b.bounds);
        }
        if (!need_a && !need_b) {
            const Rect box = FeedbackCopy::Bounds(a.bounds, b.bounds);
            const u64 separate = FeedbackCopy::Area(a.bounds) + FeedbackCopy::Area(b.bounds);
            if (FeedbackCopy::Area(box) <= separate) {
                pending = {box, a.channels | b.channels};
                return {};
            }
            // Two distant patches. Retain the larger and repair the smaller.
            const bool keep_a = FeedbackCopy::Area(a.bounds) > FeedbackCopy::Area(b.bounds);
            pending = keep_a ? a : b;
            return FeedbackCopy::Single(keep_a ? b.bounds : a.bounds);
        }
        const Rect copy = need_a ? a.bounds : b.bounds;
        const Batch other = need_a ? b : a;
        if (!Contains(copy, other.bounds)) {
            pending = other;
        }
        return FeedbackCopy::Single(copy);
    }

private:
    struct Batch {
        Rect bounds{};
        u32 channels{};
    };

    static bool Contains(Rect outer, Rect inner) {
        return !FeedbackCopy::Area(inner) ||
               (outer.left <= inner.left && outer.bottom <= inner.bottom &&
                outer.right >= inner.right && outer.top >= inner.top);
    }

    u64 tick{};
    Batch current{};
    Batch pending{};
};

} // namespace Vulkan
