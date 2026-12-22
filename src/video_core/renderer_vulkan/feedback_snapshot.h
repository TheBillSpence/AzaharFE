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
        lanes = {};
        spare_copy = false;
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
            current.Include(bounds, writes);
            if (track_lanes) {
                for (u32 i = 0; i < lanes.size(); ++i)
                    if (writes & (1u << i))
                        lanes[i] = FeedbackCopy::Bounds(lanes[i], bounds);
            }
        }
    }

    // Control estimate for this exact request, independent of pending work.
    Rect RefreshArea(u64 version, Rect full) const {
        if (!Tracking() || tick != version || !Contains(full, current.bounds)) {
            return full;
        }
        return current.bounds;
    }

    FeedbackCopy Request(u64 version, Rect full, u32 reads, bool split = false) {
        if (!Tracking() || tick != version || !Contains(full, current.bounds) ||
            !Contains(full, pending.bounds)) {
            Copied(version);
            track_lanes = split;
            return FeedbackCopy::Single(full);
        }
        const auto channels = lanes;
        const bool precise = split && track_lanes;
        lanes = {};
        track_lanes = split;
        const Batch a = pending;
        Batch b = current.channels ? current : Batch{};
        // The control rectangle also counts draws whose blend preserves all
        // lanes. Exclude those draws when forming the stream copy.
        if (precise && b.channels) {
            Rect changed{};
            for (const auto& dirty : channels)
                changed = FeedbackCopy::Bounds(changed, dirty);
            if (FeedbackCopy::Area(changed) &&
                FeedbackCopy::Area(changed) < FeedbackCopy::Both(b.first, b.second).Pixels())
                b = {changed, b.channels, changed, {}};
        }
        pending = {};
        current = {};
        const bool need_a = (a.channels & reads) != 0;
        const bool need_b = (b.channels & reads) != 0;
        // Stream mode: a large RGB draw and a small alpha update can share
        // one interval. Only defer a second rectangle when an earlier skip
        // paid for its command and both rectangles fit in the pixel budget.
        if (precise && need_b && !a.channels && (b.channels & ~reads) && spare_copy) {
            Rect requested{}, other{};
            for (u32 i = 0; i < channels.size(); ++i) {
                auto& region = (reads & (1u << i)) ? requested : other;
                region = FeedbackCopy::Bounds(region, channels[i]);
            }
            const auto spatial = FeedbackCopy::Both(b.first, b.second);
            if (FeedbackCopy::Area(requested) &&
                FeedbackCopy::Area(requested) + FeedbackCopy::Area(other) <= spatial.Pixels()) {
                pending = {other, b.channels & ~reads};
                spare_copy = false;
                return FeedbackCopy::Single(requested);
            }
        }
        if (need_a && need_b) {
            spare_copy |= split;
            return FeedbackCopy::Both(a.bounds, b.bounds);
        }
        if (!need_a && !need_b) {
            const Rect box = FeedbackCopy::Bounds(a.bounds, b.bounds);
            const u64 separate = FeedbackCopy::Area(a.bounds) + FeedbackCopy::Area(b.bounds);
            if (FeedbackCopy::Area(box) <= separate) {
                pending = {box, a.channels | b.channels};
                // An empty request (e.g. another sampler of this draw) earns no credit.
                spare_copy |= split && a.channels && b.channels;
                return {};
            }
            // Two distant patches. Retain the larger and repair the smaller.
            const bool keep_a = FeedbackCopy::Area(a.bounds) > FeedbackCopy::Area(b.bounds);
            pending = keep_a ? a : b;
            return FeedbackCopy::Single(keep_a ? b.bounds : a.bounds);
        }
        const Batch& needed = need_a ? a : b;
        const Batch& other = need_a ? b : a;
        // A hole between regions may still contain deferred channel writes.
        // Drop those only when an actual copy covers their entire rectangle.
        const auto copy = split && FeedbackCopy::Area(needed.second)
                              ? FeedbackCopy::Both(needed.first, needed.second)
                              : FeedbackCopy::Single(needed.bounds);
        pending = other;
        for (u32 i = 0; i < copy.count; ++i) {
            if (Contains(copy.regions[i], other.bounds)) {
                spare_copy |= split && other.channels;
                pending = {};
                break;
            }
        }
        return copy;
    }

private:
    struct Batch {
        Rect bounds{};
        u32 channels{};
        Rect first{}, second{};

        // Keep two clusters of damage. Add a later draw to the cluster
        // requiring the fewest new pixels. Bounds remains a conservative
        // fallback for overlapping or channel-deferred batches.
        void Include(Rect r, u32 writes) {
            channels |= writes;
            if (!FeedbackCopy::Area(first)) {
                first = bounds = FeedbackCopy::Bounds(bounds, r);
                return;
            }
            if (Contains(first, r) || Contains(second, r))
                return;
            const auto a = FeedbackCopy::Bounds(first, r);
            const auto b = FeedbackCopy::Bounds(second, r);
            if (FeedbackCopy::Area(a) - FeedbackCopy::Area(first) <=
                FeedbackCopy::Area(b) - FeedbackCopy::Area(second))
                first = a;
            else
                second = b;
            bounds = FeedbackCopy::Bounds(first, second);
        }
    };

    static bool Contains(Rect outer, Rect inner) {
        return !FeedbackCopy::Area(inner) ||
               (outer.left <= inner.left && outer.bottom <= inner.bottom &&
                outer.right >= inner.right && outer.top >= inner.top);
    }

    u64 tick{};
    Batch current{};
    Batch pending{};
    std::array<Rect, 4> lanes{};
    bool track_lanes{};
    bool spare_copy{};
};

} // namespace Vulkan
