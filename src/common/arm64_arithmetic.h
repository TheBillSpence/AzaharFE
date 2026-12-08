// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once

#include <array>
#include <cassert>
#include <cstdint>
#include <limits>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace Common::ArmArithmetic {

// Exact unsigned quotient for a reused nonzero 32-bit divisor. Precompute
// ceil(2^64 / d), then take the high half of the widened product. For
// 0 <= n < 2^32, 2 <= d < 2^32, the rounding error is < 1/d, so it
// cannot cross the next integer. This is an invariant-divisor adaptation
// of the high-product approach (Mitsunari and Hoshino, arXiv:2604.07902).
class U32Reciprocal {
public:
    explicit constexpr U32Reciprocal(std::uint32_t divisor)
        : divisor_{divisor}, reciprocal_{divisor > 1
              ? std::numeric_limits<std::uint64_t>::max() / divisor + 1
              : 0} {
        assert(divisor != 0);
    }

    [[nodiscard]] constexpr std::uint32_t Divide(std::uint32_t numerator) const {
        if (divisor_ == 1)
            return numerator;
#if defined(__SIZEOF_INT128__)
        return static_cast<std::uint32_t>(
            (static_cast<unsigned __int128>(numerator) * reciprocal_) >> 64);
#else
        return numerator / divisor_;
#endif
    }

    [[nodiscard]] constexpr std::uint32_t Remainder(std::uint32_t numerator) const {
        return numerator - Divide(numerator) * divisor_;
    }

private:
    std::uint32_t divisor_;
    std::uint64_t reciprocal_;
};

// Exact floor(n / 255) for byte products and convex byte interpolations.
// The bound 255*255 keeps both the scalar and 16-bit SIMD intermediates safe.
[[nodiscard]] constexpr std::uint32_t Divide255(std::uint32_t n) {
    assert(n <= 65025);
    return (n + 1 + (n >> 8)) >> 8;
}

using RGB = std::array<std::uint8_t, 3>;

#if defined(__aarch64__) && defined(__ARM_NEON)
inline uint16x4_t LoadRGB(const RGB& rgb) {
    return uint16x4_t{rgb[0], rgb[1], rgb[2], 0};
}
inline RGB Divide255RGB(uint16x4_t n) {
    const auto q = vshr_n_u16(vadd_u16(vadd_u16(n, vdup_n_u16(1)), vshr_n_u16(n, 8)), 8);
    return {static_cast<std::uint8_t>(vget_lane_u16(q, 0)),
            static_cast<std::uint8_t>(vget_lane_u16(q, 1)),
            static_cast<std::uint8_t>(vget_lane_u16(q, 2))};
}
#endif

[[nodiscard]] inline RGB ModulateRGB(const RGB& a, const RGB& b) {
#if defined(__aarch64__) && defined(__ARM_NEON)
    return Divide255RGB(vmul_u16(LoadRGB(a), LoadRGB(b)));
#else
    RGB out{};
    for (unsigned i = 0; i < 3; ++i)
        out[i] = static_cast<std::uint8_t>(Divide255(a[i] * b[i]));
    return out;
#endif
}

[[nodiscard]] inline RGB LerpRGB(const RGB& a, const RGB& b, const RGB& weight) {
#if defined(__aarch64__) && defined(__ARM_NEON)
    const auto w = LoadRGB(weight);
    return Divide255RGB(vmla_u16(vmul_u16(LoadRGB(a), w), LoadRGB(b),
                                vsub_u16(vdup_n_u16(255), w)));
#else
    RGB out{};
    for (unsigned i = 0; i < 3; ++i)
        out[i] = static_cast<std::uint8_t>(Divide255(a[i] * weight[i] +
                                                   b[i] * (255 - weight[i])));
    return out;
#endif
}
} // namespace Common::ArmArithmetic
