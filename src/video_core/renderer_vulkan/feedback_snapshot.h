// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version

#pragma once

#include <algorithm>
#include "common/math_util.h"

namespace Vulkan {

// A complete single-level snapshot can be repaired after ordinary framebuffer
// draws. An unaccounted change to the surface version requires a full refresh.
class FeedbackSnapshot {
public:
    using Rect = Common::Rectangle<u32>;

    bool Tracking() const {
        return tick != 0;
    }
    void Reset() {
        tick = 0;
    }

    void Copied(u64 version) {
        tick = version;
        dirty = {};
    }

    void AfterDraw(u64 before, u64 after, Rect bounds) {
        if (!Tracking() || tick != before || after != before + 1 || bounds.right < bounds.left ||
            bounds.top < bounds.bottom) {
            Reset();
            return;
        }
        tick = after;
        if (bounds.left == bounds.right || bounds.bottom == bounds.top) {
            return;
        }
        if (dirty.left == dirty.right) {
            dirty = bounds;
        } else {
            dirty = {std::min(dirty.left, bounds.left), std::max(dirty.top, bounds.top),
                     std::max(dirty.right, bounds.right), std::min(dirty.bottom, bounds.bottom)};
        }
    }

    Rect RefreshArea(u64 version, Rect full) const {
        if (!Tracking() || tick != version || dirty.right > full.right || dirty.top > full.top) {
            return full;
        }
        return dirty;
    }

private:
    u64 tick{};
    Rect dirty{};
};

} // namespace Vulkan
