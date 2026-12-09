// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once
#include <cstdint>

namespace Pica {
// For ordinary state registers only. Triggers and stream-data registers
// have side effects even when their stored value does not change.
constexpr bool UpdateOrdinaryRegister(std::uint32_t& reg, std::uint32_t value,
                                      std::uint32_t mask) {
    const auto next = (reg & ~mask) | (value & mask);
    if (next == reg) return false;
    reg = next;
    return true;
}
} // namespace Pica
