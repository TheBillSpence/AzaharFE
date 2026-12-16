// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once

#include <cstdint>

namespace Vulkan {
// One proof per destination. The destination itself retains the pixels, so
// the history needs no image copies, GPU resources, or guest memory pointers.
struct TransferHistory {
    using Tick = std::uint64_t;
    struct Input {
        Tick source;
        Tick revision;
        std::uint32_t left, top, right, bottom;
        bool copy;
        bool operator==(const Input&) const = default;
    };
    Input input{};
    Tick expected_revision{};
    Tick frame{};

    bool Matches(Input next, Tick destination_revision, Tick now) const {
        return next.source && now > frame && input == next &&
               destination_revision == expected_revision;
    }

    void Remember(Input next, Tick destination_revision, Tick now) {
        input = next;
        // RasterizerCache::InvalidateRegion marks this destination valid once
        // after either path, even when the physical transfer was redundant.
        expected_revision = destination_revision + 1;
        frame = now;
    }
};
} // namespace Vulkan
