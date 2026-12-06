// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once

#include <chrono>
#include <cstdint>
#include <span>

namespace Vulkan::ShaderSafety {

// Minimal structural validation, not a replacement for SPIR-V validation.
constexpr bool HasSpirvHeader(std::span<const std::uint32_t> words) {
    return words.size() >= 5 && words[0] == 0x07230203 && words[3] != 0 && words[4] == 0;
}

inline constexpr auto CompileWaitLimit = std::chrono::seconds(30);

} // namespace Vulkan::ShaderSafety
