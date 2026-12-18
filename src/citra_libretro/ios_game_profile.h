// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace LibRetro::IOSGame {
// Experimental A13 starting points. Submission depth counts GPU submissions,
// not game frames. Keep game clocks, required draws and shader math intact.
// Retail IDs from 3dsdb US/GB/JP/KR and the AMGE/AMGP retail releases.
struct Profile {
    const char* name;
    unsigned scale;
    unsigned depth;
    unsigned compilers;
    std::array<std::uint32_t, 5> titles;
};

inline constexpr Profile profiles[] = {
    {"Metal Gear Solid Snake Eater 3D", 2, 4, 2, {0x081E00, 0x082400, 0x07A000}},
    {"Resident Evil Revelations", 2, 3, 2, {0x060200, 0x05EE00, 0x053B00, 0x09FF00}},
    {"Monster Hunter 4 Ultimate", 2, 5, 2, {0x126300, 0x126100, 0x11D700, 0x153200}},
    {"Monster Hunter Generations", 2, 4, 2, {0x187000, 0x185B00, 0x155400}},
    {"Xenoblade Chronicles 3D", 1, 4, 1, {0x0F700100, 0x0F700200, 0x0F700000, 0x0F700400, 0x0F700700}},
    {"Hyrule Warriors Legends", 1, 3, 2, {0x17EA00, 0x17EB00, 0x17D500, 0x189E00}},
    {"Luigi's Mansion Dark Moon", 2, 4, 1, {0x055F00, 0x076500, 0x076400, 0x0CFF00}},
    {"Super Smash Bros. for Nintendo 3DS", 3, 3, 2, {0x0EDF00, 0x0EE000, 0x0B8B00, 0x167C00}},
    {"Kid Icarus Uprising", 2, 3, 2, {0x030100, 0x030200, 0x030000}},
    {"Pokemon Ultra Sun", 3, 4, 2, {0x1B5000}},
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

struct Plan {
    const char* title;
    unsigned scale, depth, compilers;
};

constexpr Plan Select(std::uint64_t id, unsigned requested, bool enabled, bool pinned,
                      bool compact, bool recovery) {
    const auto* p = enabled ? Find(id) : nullptr;
    const unsigned scale = p && !pinned ? std::min(requested, p->scale) : requested;
    return {p ? p->name : nullptr, recovery ? 1u : scale,
            recovery ? 3u : p ? p->depth : 8u,
            recovery ? 1u : p ? p->compilers : compact ? 2u : 0u};
}
} // namespace LibRetro::IOSGame
