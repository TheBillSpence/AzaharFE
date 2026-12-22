// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace LibRetro::IOSGame {
// A split blit shares the render queue on older phones. Leaving eight renders
// ahead of the layer exhausts drawables before the first blit can retire.
// Two renders still overlap. Reserve one slot for the just-finished render's
// blit and one for acquiring the next drawable without reusing a busy fence.
inline constexpr unsigned SplitDepth = 2;
inline constexpr unsigned BlitSlots = SplitDepth + 2;
constexpr unsigned PresentationDepth(unsigned planned, bool tuned, bool shared, bool split) {
    return tuned && shared && split ? std::min(planned, SplitDepth) : planned;
}

// On a temporarily empty layer let the worker, rather than the next guest
// frame, request the drawable again. Never wait on the emulation thread.
constexpr unsigned AcquireRetryMs(unsigned attempt) {
    return attempt < 5 ? 1u << std::min(attempt, 3u) : 0u;
}

// These paths specialize the game's actual draw stream. Each still needs
// a proof for this draw. A title ID alone never permits a skipped operation.
enum Path : unsigned {
    PruneStages = 1,
    FoldAlpha = 2,
    IndexReuse = 4,
    FixedReuse = 8,
    StreamFeedback = 16
};

// Retail IDs from 3dsdb US/GB/JP/KR and the AMGE/AMGP retail releases.
struct Profile {
    const char* name;
    unsigned paths;
    std::array<std::uint32_t, 5> titles;
};

inline constexpr Profile profiles[] = {
    {"Metal Gear Solid Snake Eater 3D",
     PruneStages | FoldAlpha | FixedReuse | StreamFeedback,
     {0x081E00, 0x082400, 0x07A000}},
    {"Resident Evil Revelations",
     PruneStages | FoldAlpha | IndexReuse,
     {0x060200, 0x05EE00, 0x053B00, 0x09FF00}},
    {"Monster Hunter 4 Ultimate",
     PruneStages | IndexReuse | FixedReuse,
     {0x126300, 0x126100, 0x11D700, 0x153200}},
    {"Monster Hunter Generations",
     FoldAlpha | IndexReuse | FixedReuse,
     {0x187000, 0x185B00, 0x155400}},
    {"Xenoblade Chronicles 3D",
     PruneStages | FoldAlpha | IndexReuse | FixedReuse,
     {0x0F700100, 0x0F700200, 0x0F700000, 0x0F700400, 0x0F700700}},
    {"Hyrule Warriors Legends",
     FoldAlpha | IndexReuse | FixedReuse,
     {0x17EA00, 0x17EB00, 0x17D500, 0x189E00}},
    {"Luigi's Mansion Dark Moon",
     PruneStages | FoldAlpha | FixedReuse,
     {0x055F00, 0x076500, 0x076400, 0x0CFF00}},
    {"Super Smash Bros. for Nintendo 3DS",
     PruneStages | IndexReuse | FixedReuse,
     {0x0EDF00, 0x0EE000, 0x0B8B00, 0x167C00}},
    {"Kid Icarus Uprising", PruneStages | FoldAlpha | IndexReuse, {0x030100, 0x030200, 0x030000}},
    {"Pokemon Ultra Sun", PruneStages | FoldAlpha | FixedReuse, {0x1B5000}},
};

constexpr const Profile* Find(std::uint64_t id) {
    if ((id >> 32) != 0x00040000 || !static_cast<std::uint32_t>(id))
        return nullptr;
    for (const auto& p : profiles)
        for (auto low : p.titles)
            if (low == static_cast<std::uint32_t>(id))
                return &p;
    return nullptr;
}

struct CompilerBudget {
    unsigned pipelines, shaders;
};

// During the first heavy Snake Eater scene it is driver pipelines which
// block progress. Keep compact mode's total of four workers, including a
// dedicated shader worker so dependent pipelines can never starve shaders.
constexpr CompilerBudget Budget(unsigned normal, unsigned limit, bool stream) {
    const auto usual = limit ? std::min(normal, limit) : normal;
    if (stream && limit == 2 && normal >= 3)
        return {3, 1};
    return {usual, usual};
}

struct Plan {
    const char* title;
    unsigned scale, depth, compilers, paths;
};

constexpr Plan Select(std::uint64_t id, unsigned requested, bool enabled, bool compact,
                      bool recovery) {
    const auto* p = enabled && !recovery ? Find(id) : nullptr;
    return {p ? p->name : nullptr, recovery ? 1u : requested, recovery ? 3u : 8u,
            recovery  ? 1u
            : compact ? 2u
                      : 0u,
            p ? p->paths : 0u};
}
} // namespace LibRetro::IOSGame
