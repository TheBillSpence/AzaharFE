// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version

#pragma once

#include <algorithm>
#include <cstddef>
#include <string_view>

namespace Core {

constexpr bool IOSJitHyper(std::string_view mode) {
    return mode == "hyper" || mode == "hyperfp" || mode == "fastmem" || mode == "fastmemfp";
}
constexpr bool IOSJitDirectMemory(std::string_view mode) {
    return mode == "direct" || IOSJitHyper(mode);
}
constexpr bool IOSJitSkipProbes(std::string_view mode) {
    return mode == "turbo" || IOSJitDirectMemory(mode);
}
constexpr std::size_t IOSJitCacheSize(std::string_view mode) {
    return (IOSJitHyper(mode) ? 128 : IOSJitSkipProbes(mode) ? 32 : 16) * 1024 * 1024;
}

constexpr std::size_t IOSJitCoreCacheSize(std::string_view mode, bool mapped, unsigned core,
                                          bool compact = false) {
    constexpr std::size_t MiB = 1024 * 1024;
    if (compact && mapped && IOSJitHyper(mode))
        return (core == 0 ? 64 : 16) * MiB;
    return !mapped     ? 16 * MiB
           : core == 0 ? IOSJitCacheSize(mode)
                       : std::min(IOSJitCacheSize(mode), 32 * MiB);
}

} // namespace Core
