// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version

#pragma once

#include <algorithm>
#include <cstddef>
#include <string_view>

#include <dynarmic/interface/optimization_flags.h>
#include "ios_jit_cache_sizes.h"

namespace Core {

// Keep one policy shared by the actual iOS CPU and native ARM64 harness.
constexpr bool IOSJitRelaxedFP(std::string_view mode) {
    return mode == "hyperfp" || mode == "fastmemfp";
}
// Keep the proven startup sequence on the most aggressive modes until the
// device confirms a first frame. Turbo/direct remain raw-start comparisons.
constexpr bool IOSJitUseStartupProbes(std::string_view mode) {
    return !IOSJitSkipProbes(mode) || IOSJitHyper(mode);
}
constexpr bool IOSJitTrueFastmem(std::string_view mode) {
    return mode == "fastmem" || mode == "fastmemfp";
}
// Mode selection affects only newly constructed JITs. Never hot-patch code.
inline Dynarmic::OptimizationFlag SelectIOSJitOptimizations(Dynarmic::OptimizationFlag upstream,
                                                            std::string_view mode) {
    using Flag = Dynarmic::OptimizationFlag;
    if (IOSJitRelaxedFP(mode)) {
        // Deliberately opt in to approximate FP only; never bypass the exclusive
        // monitor, and never relax cycle accounting.
        return upstream | Flag::Unsafe_ReducedErrorFP | Flag::Unsafe_InaccurateNaN |
               Flag::Unsafe_IgnoreStandardFPCRValue;
    }
    if (mode == "fast" || IOSJitSkipProbes(mode)) {
        // Restore upstream block linking, return-stack prediction
        // and fast dispatch. Verify stability on the target iPhone.
        return upstream;
    }
    if (mode == "linked") {
        // Experimental intermediate step: block linking enabled only.
        return upstream & ~(Flag::ReturnStackBuffer | Flag::FastDispatch);
    }
    // Compatibility: preserve the iPhone configuration already shown to run.
    return upstream & ~(Flag::BlockLinking | Flag::ReturnStackBuffer | Flag::FastDispatch);
}

} // namespace Core
