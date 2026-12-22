// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once
namespace Pica::Shader {
// For min/max emulation on ordinary normalized color attachments only.
// With a zero destination factor, the destination product is zero. The
// source product must also be independent of destination color/alpha.
template <typename Factor>
constexpr bool IsSourceOnlyMinMax(Factor src, Factor dst) {
    if (dst != Factor::Zero)
        return false;
    switch (src) {
    case Factor::Zero:
    case Factor::One:
    case Factor::SourceColor:
    case Factor::OneMinusSourceColor:
    case Factor::SourceAlpha:
    case Factor::OneMinusSourceAlpha:
    case Factor::ConstantColor:
    case Factor::OneMinusConstantColor:
    case Factor::ConstantAlpha:
    case Factor::OneMinusConstantAlpha:
        return true;
    default:
        return false;
    }
}
} // namespace Pica::Shader
