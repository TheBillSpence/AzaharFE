// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#include "common/arm64_arithmetic.h"
#include "core/arm/fastinterp/fastinterp_flags.h"
#include <array>
#include <cassert>
#include <cstdint>
#include <limits>

int main() {
    using namespace Common::ArmArithmetic;
    using namespace Core::FastInterp;
    for (unsigned n = 0; n <= 65025; ++n)
        assert(Divide255(n) == n / 255);
    for (unsigned a = 0; a < 256; ++a) {
        for (unsigned b = 0; b < 256; ++b) {
            const RGB x{static_cast<std::uint8_t>(a), static_cast<std::uint8_t>(b), 255};
            const RGB y{static_cast<std::uint8_t>(b), static_cast<std::uint8_t>(a), 0};
            const auto p = ModulateRGB(x, y);
            assert(p[0] == a*b/255 && p[1] == a*b/255 && p[2] == 0);
            for (unsigned w = 0; w < 256; ++w) {
                const RGB weights{static_cast<std::uint8_t>(w), 0, 255};
                const auto v = LerpRGB(x, y, weights);
                assert(v[0] == (a*w+b*(255-w))/255 && v[1] == a && v[2] == 255);
            }
        }
    }
    std::uint32_t state = 0x87594321;
    for (std::uint32_t d = 1; d <= 4096; ++d) {
        const U32Reciprocal divisor{d};
        for (unsigned k = 0; k < 4096; ++k) {
            state = state * 1664525u + 1013904223u;
            assert(divisor.Divide(state) == state/d);
            assert(divisor.Remainder(state) == state%d);
        }
        for (const auto n : {0u, 1u, d-1, d, UINT32_MAX-1, UINT32_MAX})
            assert(divisor.Divide(n) == n/d);
    }
    for (auto d : {0x80000001u, 0xFFFFFFFEu, 0xFFFFFFFFu}) {
        const U32Reciprocal divisor{d};
        for (auto n : {0u, 1u, d-1, d, UINT32_MAX-1, UINT32_MAX})
            assert(divisor.Divide(n) == n/d);
    }
    for (auto value : {0u, 1u, 0x80000000u, 0xFFFFFFFFu}) {
        for (unsigned cond = 0; cond < 16; ++cond) {
            LazyFlags lazy{};
            lazy.op = FlagOp::And;
            lazy.result = value;
            lazy.shifter_carry = 1;
            lazy.nzcv = 0x10000000;
            auto reference = lazy;
            const auto expected = CondPassed(cond, reference.GetPacked());
            bool passed = false;
            if (lazy.TryTestCondition(cond, passed)) {
                assert(passed == expected);
                assert(lazy.op == FlagOp::And);
                assert(lazy.GetPacked() == reference.GetPacked());
            }
        }
    }
}
