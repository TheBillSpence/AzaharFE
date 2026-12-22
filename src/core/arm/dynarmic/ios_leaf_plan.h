// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once

#include <cstdint>

namespace Core::NativeLeaf {
using Word = std::uint32_t;
constexpr unsigned MaxWords = 12;
enum class Op { None, Add, Bits, SignedByte, SignedHalf, Constant };

struct Plan {
    Op op{};
    Word mask = ~Word{0};
    Word value{};
    unsigned words{};
};

// Only unconditional, non-S A32 operations writing R0, followed by BX LR.
// No other register, flags, memory access or intermediate exit may be observable.
inline Plan Decode(const Word* code, unsigned count, bool prepared = false) {
    Plan p;
    for (unsigned i = 0; i < count && i < MaxWords; ++i) {
        const Word w = code[i];
        if (w == 0xe12fff1e) {
            if (!i || (!prepared && i < 2))
                return {};
            if (p.op == Op::Bits && p.mask == 0)
                p.op = Op::Constant;
            if (!prepared && p.op == Op::Bits && p.mask != ~Word{0} && p.value && i < 3)
                return {};
            p.words = i + 1;
            return p;
        }
        // A pair of immediate shifts can be a single signed/unsigned extension.
        if (i == 0 && (w == 0xe1a00c00 || w == 0xe1a00800) && count >= 3) {
            if (code[2] != 0xe12fff1e)
                return {};
            const bool byte = w == 0xe1a00c00;
            if (code[1] == (w | 0x40)) {
                return {byte ? Op::SignedByte : Op::SignedHalf, 0, 0, 3};
            }
            if (code[1] == (w | 0x20))
                return {Op::Bits, byte ? 255u : 65535u, 0, 3};
            return {};
        }

        const Word opcode = w & 0xfffff000u;
        const Word byte = w & 255;
        const unsigned shift = ((w >> 8) & 15) * 2;
        const Word k = shift ? (byte >> shift) | (byte << (32 - shift)) : byte;
        if (i == 0 && (opcode == 0xe3a00000 || opcode == 0xe3e00000)) {
            p.op = Op::Constant;
            p.value = opcode == 0xe3a00000 ? k : ~k;
            continue;
        }
        if (opcode == 0xe2800000 || opcode == 0xe2400000) {
            if (p.op == Op::Bits)
                return {};
            if (p.op == Op::None)
                p.op = Op::Add;
            p.value += opcode == 0xe2800000 ? k : 0u - k;
            continue;
        }
        if (p.op == Op::Add)
            return {};
        if (p.op == Op::None)
            p.op = Op::Bits;
        // Compose y = (x & mask) ^ value. Arithmetic wraps modulo 2^32.
        switch (opcode) {
        case 0xe2000000:
            p.mask &= k;
            p.value &= k;
            break;
        case 0xe2200000:
            p.value ^= k;
            break;
        case 0xe3800000:
            p.mask &= ~k;
            p.value |= k;
            break;
        case 0xe3c00000:
            p.mask &= ~k;
            p.value &= ~k;
            break;
        default:
            return {};
        }
    }
    return {};
}
} // namespace Core::NativeLeaf
