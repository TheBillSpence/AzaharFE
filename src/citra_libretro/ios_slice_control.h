// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cstdint>

namespace LibRetro {

// Borrowed only between retro_init and retro_deinit. The iOS worker retains
// the frontend for this entire interval. No Objective-C objects cross the ABI.
struct SliceControl {
    const std::atomic<bool>* stopping{};
    const std::atomic<bool>* paused{};
    const std::atomic<bool>* waiting{};
    std::atomic<std::uint64_t>* progress{};

    bool Valid() const {
        return stopping && paused && waiting && progress;
    }

    // Preserve the startup watchdog's exact counts and the gameplay sampling
    // cadence. Stop and pause are observed on every slice, even between samples.
    bool Poll(std::uint64_t slices) const {
        if (slices &&
            (slices == 1 || (slices & 63) == 0 || waiting->load(std::memory_order_relaxed)))
            progress->fetch_add(1, std::memory_order_relaxed);
        return stopping->load() || paused->load();
    }
};

} // namespace LibRetro
