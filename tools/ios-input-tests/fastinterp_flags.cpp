// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version

#include <array>
#include <cstdio>
#include <cstdlib>
#include "core/arm/fastinterp/fastinterp_flags.h"

using namespace Core::FastInterp;

int main() {
    constexpr std::array<u32, 7> values{0, 1, 2, 0x7fffffff, 0x80000000, 0xfffffffe, 0xffffffff};
    for (unsigned op = 0; op <= static_cast<unsigned>(FlagOp::Mul); ++op) {
        for (u32 a : values) {
            for (u32 b : values) {
                for (u32 result : values) {
                    for (u32 prior = 0; prior < 16; ++prior) {
                        // Include arbitrary intermediate states to exercise preserved C/V.
                        LazyFlags initial{static_cast<FlagOp>(op), result, a, b, prior & 1,
                                          prior << 28};
                        auto reference = initial;
                        const u32 packed = reference.GetPacked();
                        for (u8 cond = 0; cond < 16; ++cond) {
                            auto flags = initial;
                            const bool passed = CheckLazyCondition(cond, flags);
                            const bool simple = cond < 2 || cond == 4 || cond == 5;
                            if (passed != CondPassed(cond, packed) ||
                                (simple && flags.op != initial.op) ||
                                CheckLazyCondition(1, flags) != CondPassed(1, packed) ||
                                flags.GetPacked() != packed) {
                                std::fprintf(stderr, "FastInterp condition %u failed for op %u\n",
                                             static_cast<unsigned>(cond), op);
                                return EXIT_FAILURE;
                            }
                        }
                    }
                }
            }
        }
    }
    return EXIT_SUCCESS;
}
