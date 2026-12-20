// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

namespace Vulkan::IOSPipeline {

// Mirrors the two 11-bit factor/equation groups and the two fragment
// emulation bits of BlendingState. This only affects the driver lookup.
// Preserve the full guest state in the disk cache and fragment shader ID.
constexpr std::uint32_t EquationKey(std::uint32_t bits, bool enabled,
                                    unsigned mask, bool dynamic_mask) {
    if (!enabled)
        return 0;
    if (dynamic_mask)
        return bits;
    if (!(mask & 7))
        bits &= ~(0x7ffu | (1u << 22));
    if (!(mask & 8))
        bits &= ~((0x7ffu << 11) | (1u << 23));
    return bits;
}
} // namespace Vulkan::IOSPipeline
