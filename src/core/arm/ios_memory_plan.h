// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once

#include <array>
#include <cstdint>
#include "dynarmic/ios_leaf_plan.h"

namespace Core::NativePreview {
using NativeLeaf::Word;
enum class Action : std::uint8_t {
    Load8,
    Load16,
    Load32,
    Signed8,
    Signed16,
    Store8,
    Store16,
    Store32,
    Move,
    Add,
    Sub,
    And,
    Or,
    Xor,
    Clear,
    Invalid
};
struct Step {
    Action action{Action::Invalid};
    std::uint8_t base{}, dest{}, operand{255};
    Word value{};
    constexpr bool Transfer() const {
        return action <= Action::Store32;
    }
    constexpr bool Store() const {
        return action >= Action::Store8 && Transfer();
    }
};
struct MemoryPlan {
    std::array<Step, NativeLeaf::MaxWords - 1> ops{};
    unsigned count{};
    bool writes{};
};

// A32 unconditional, scalar immediates, offset addressing only. Reject writeback,
// flags, control flow, SP, LR, PC, unprivileged and doubleword encodings.
inline Step DecodeStep(Word w) {
    const auto base = static_cast<std::uint8_t>((w >> 16) & 15);
    const auto dest = static_cast<std::uint8_t>((w >> 12) & 15);
    if ((w >> 28) != 14 || base > 12 || dest > 12)
        return {};
    const bool read = w & 0x00100000;
    const auto offset = [w](Word k) { return (w & 0x00800000) ? k : 0u - k; };
    if ((w & 0x0f200000) == 0x05000000) {
        const bool byte = w & 0x00400000;
        const auto action = read ? (byte ? Action::Load8 : Action::Load32)
                                 : (byte ? Action::Store8 : Action::Store32);
        return {action, base, dest, 255, offset(w & 4095)};
    }
    if ((w & 0x0f600090) == 0x01400090) {
        Action action;
        switch (w & 0x60) {
        case 0x20:
            action = read ? Action::Load16 : Action::Store16;
            break;
        case 0x40:
            if (!read)
                return {};
            action = Action::Signed8;
            break;
        case 0x60:
            if (!read)
                return {};
            action = Action::Signed16;
            break;
        default:
            return {};
        }
        return {action, base, dest, 255, offset(((w >> 4) & 240) | (w & 15))};
    }
    // Plain register or rotated immediate, no shift-by-register or flag update.
    if ((w & 0x0c100000) || (!(w & 0x02000000) && (w & 0xff0)))
        return {};
    Action op;
    switch ((w >> 21) & 15) {
    case 0:
        op = Action::And;
        break;
    case 1:
        op = Action::Xor;
        break;
    case 2:
        op = Action::Sub;
        break;
    case 4:
        op = Action::Add;
        break;
    case 12:
        op = Action::Or;
        break;
    case 13:
        if (base)
            return {};
        op = Action::Move;
        break;
    case 14:
        op = Action::Clear;
        break;
    default:
        return {};
    }
    if (!(w & 0x02000000)) {
        const auto rm = static_cast<std::uint8_t>(w & 15);
        if (rm > 12)
            return {};
        return {op, base, dest, rm, 0};
    }
    const unsigned bits = 2 * ((w >> 8) & 15);
    const Word k = w & 255;
    return {op, base, dest, 255, bits ? (k >> bits) | (k << (32 - bits)) : k};
}
inline MemoryPlan PrepareMemory(const Word* code, unsigned n) {
    MemoryPlan result;
    bool memory = false;
    for (unsigned i = 0; i < n && i < NativeLeaf::MaxWords; ++i) {
        if (code[i] == 0xe12fff1e) {
            if (!memory)
                return {};
            result.count = i;
            return result;
        }
        if (i == result.ops.size())
            return {};
        auto& step = result.ops[i];
        step = DecodeStep(code[i]);
        if (step.action == Action::Invalid)
            return {};
        memory |= step.Transfer();
        result.writes |= step.Store();
    }
    return {};
}
} // namespace Core::NativePreview
