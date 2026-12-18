// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#include "ios_leaf_ir.h"
#include "ios_leaf_plan.h"
#include "../ios_native_preview.h"

#include <algorithm>
#include <cstring>
#include <dynarmic/frontend/A32/a32_ir_emitter.h>
#include <dynarmic/frontend/A32/a32_types.h>
#include <dynarmic/interface/A32/config.h>

namespace Core::NativeLeaf {
unsigned Emit(Dynarmic::A32::IREmitter& ir, Dynarmic::A32::UserCallbacks& callbacks,
              Word pc, const std::uint8_t* page) {
    using Dynarmic::A32::Reg;
    using Dynarmic::IR::U32;
    if (!page || (pc & 3) || ir.current_location.SingleStepping() || ir.block.CycleCount() ||
        ir.current_location.PC() != pc || pc > 0xffffffffu - 4 * MaxWords) {
        return 0;
    }
    // Restrict speculative reads to ordinary RAM in the current page. Never
    // keep a guest pointer or an alternate code cache past translation.
    const unsigned offset = pc & 4095;
    const unsigned count = std::min(MaxWords, (4096 - offset) / 4);
    Word words[MaxWords];
    std::memcpy(words, page + offset, count * sizeof(Word));
    const auto kernel = NativePreview::Lookup(pc, page);
    const bool prepared = kernel.plan.words != 0;
    const Plan plan = prepared ? kernel.plan : Decode(words, count);
    if (!plan.words) return 0;

    U32 result = plan.op == Op::Constant ? ir.Imm32(plan.value) : ir.GetRegister(static_cast<Reg>(kernel.source));
    switch (plan.op) {
    case Op::Add:
        if (plan.value) result = U32{ir.Add(result, ir.Imm32(plan.value))};
        break;
    case Op::Bits:
        if (plan.mask != ~Word{0}) result = U32{ir.And(result, ir.Imm32(plan.mask))};
        if (plan.value) result = U32{ir.Eor(result, ir.Imm32(plan.value))};
        break;
    case Op::SignedByte: result = ir.SignExtendByteToWord(ir.LeastSignificantByte(result)); break;
    case Op::SignedHalf: result = ir.SignExtendHalfToWord(ir.LeastSignificantHalf(result)); break;
    case Op::Constant: break;
    case Op::None: return 0;
    }
    ir.SetRegister(Reg::R0, result);
    ir.BXWritePC(ir.GetRegister(Reg::LR));
    ir.SetTerm(Dynarmic::IR::Term::PopRSBHint{});
    for (unsigned i = 0; i < plan.words; ++i) {
        ir.block.CycleCount() += callbacks.GetTicksForCode(false, pc + 4 * i, words[i]);
    }
    // The backend uses the end PC for invalidation, including the BX instruction.
    ir.current_location = ir.current_location.AdvancePC(4 * plan.words);
    if (prepared) NativePreview::jit_hits.fetch_add(1, std::memory_order_relaxed);
    return plan.words;
}
} // namespace Core::NativeLeaf
