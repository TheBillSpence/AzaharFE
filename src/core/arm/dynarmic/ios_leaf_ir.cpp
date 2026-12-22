// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#include "../ios_native_preview.h"
#include "ios_leaf_ir.h"
#include "ios_leaf_plan.h"

#include <algorithm>
#include <cstring>
#include <dynarmic/frontend/A32/a32_ir_emitter.h>
#include <dynarmic/frontend/A32/a32_types.h>
#include <dynarmic/interface/A32/config.h>

namespace Core::NativeLeaf {
// Feed the already decoded operations to the same memory IR as ordinary A32.
// Retain each load and store in order, including accesses to the same address.
// An optional host counter runs once per routine, never on the normal fast path.
static unsigned EmitMemory(Dynarmic::A32::IREmitter& ir, Dynarmic::A32::UserCallbacks& callbacks,
                           Word pc, const Word* words, const NativePreview::MemoryPlan& memory) {
    using Dynarmic::A32::Reg;
    using Dynarmic::IR::U32;
    using NativePreview::Action;
    constexpr auto normal = Dynarmic::IR::AccType::NORMAL;
    if (NativePreview::measure.load(std::memory_order_relaxed)) {
        // The pinned ARM64 backend materializes all three arguments, including
        // the empty IR values left by the shorter CallHostFunction overloads.
        ir.CallHostFunction(
            [](auto writes, auto, auto) {
                if (writes)
                    NativePreview::CountWrite();
                else
                    NativePreview::CountRead();
            },
            ir.Imm64(memory.writes ? 1 : 0), ir.Imm64(0), ir.Imm64(0));
    }
    for (unsigned i = 0; i < memory.count; ++i) {
        const auto& step = memory.ops[i];
        const Reg dest = static_cast<Reg>(step.dest);
        const U32 base = ir.GetRegister(static_cast<Reg>(step.base));
        const U32 value = step.operand == 255 ? ir.Imm32(step.value)
                                              : ir.GetRegister(static_cast<Reg>(step.operand));
        const U32 address = step.Transfer() && step.value ? U32{ir.Add(base, value)} : base;
        switch (step.action) {
        case Action::Load8:
            ir.SetRegister(dest, ir.ZeroExtendByteToWord(ir.ReadMemory8(address, normal)));
            break;
        case Action::Load16:
            ir.SetRegister(dest, ir.ZeroExtendHalfToWord(ir.ReadMemory16(address, normal)));
            break;
        case Action::Load32:
            ir.SetRegister(dest, ir.ReadMemory32(address, normal));
            break;
        case Action::Signed8:
            ir.SetRegister(dest, ir.SignExtendByteToWord(ir.ReadMemory8(address, normal)));
            break;
        case Action::Signed16:
            ir.SetRegister(dest, ir.SignExtendHalfToWord(ir.ReadMemory16(address, normal)));
            break;
        case Action::Store8:
            ir.WriteMemory8(address, ir.LeastSignificantByte(ir.GetRegister(dest)), normal);
            break;
        case Action::Store16:
            ir.WriteMemory16(address, ir.LeastSignificantHalf(ir.GetRegister(dest)), normal);
            break;
        case Action::Store32:
            ir.WriteMemory32(address, ir.GetRegister(dest), normal);
            break;
        case Action::Move:
            ir.SetRegister(dest, value);
            break;
        case Action::Add:
            ir.SetRegister(dest, U32{ir.Add(base, value)});
            break;
        case Action::Sub:
            ir.SetRegister(dest, U32{ir.Sub(base, value)});
            break;
        case Action::And:
            ir.SetRegister(dest, U32{ir.And(base, value)});
            break;
        case Action::Or:
            ir.SetRegister(dest, U32{ir.Or(base, value)});
            break;
        case Action::Xor:
            ir.SetRegister(dest, U32{ir.Eor(base, value)});
            break;
        case Action::Clear:
            ir.SetRegister(dest, U32{ir.AndNot(base, value)});
            break;
        case Action::Invalid:
            break; // rejected before publishing the plan
        }
        ir.block.CycleCount() += callbacks.GetTicksForCode(false, pc + 4 * i, words[i]);
        ir.current_location = ir.current_location.AdvancePC(4);
    }
    ir.BXWritePC(ir.GetRegister(Reg::LR));
    ir.SetTerm(Dynarmic::IR::Term::PopRSBHint{});
    ir.block.CycleCount() +=
        callbacks.GetTicksForCode(false, pc + 4 * memory.count, words[memory.count]);
    ir.current_location = ir.current_location.AdvancePC(4);
    NativePreview::memory_jit.fetch_add(1, std::memory_order_relaxed);
    return memory.count + 1;
}

unsigned Emit(Dynarmic::A32::IREmitter& ir, Dynarmic::A32::UserCallbacks& callbacks, Word pc,
              const std::uint8_t* page) {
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
    NativePreview::Kernel kernel{};
    if (NativePreview::active.load(std::memory_order_relaxed)) {
        NativePreview::MemoryPlan memory;
        kernel = NativePreview::Lookup(pc, page, &memory);
        if (memory.count)
            return EmitMemory(ir, callbacks, pc, words, memory);
    }
    const bool prepared = kernel.plan.words != 0;
    const Plan plan = prepared ? kernel.plan : Decode(words, count);
    if (!plan.words)
        return 0;

    U32 result = plan.op == Op::Constant ? ir.Imm32(plan.value)
                                         : ir.GetRegister(static_cast<Reg>(kernel.source));
    switch (plan.op) {
    case Op::Add:
        if (plan.value)
            result = U32{ir.Add(result, ir.Imm32(plan.value))};
        break;
    case Op::Bits:
        if (plan.mask != ~Word{0})
            result = U32{ir.And(result, ir.Imm32(plan.mask))};
        if (plan.value)
            result = U32{ir.Eor(result, ir.Imm32(plan.value))};
        break;
    case Op::SignedByte:
        result = ir.SignExtendByteToWord(ir.LeastSignificantByte(result));
        break;
    case Op::SignedHalf:
        result = ir.SignExtendHalfToWord(ir.LeastSignificantHalf(result));
        break;
    case Op::Constant:
        break;
    case Op::None:
        return 0;
    }
    ir.SetRegister(Reg::R0, result);
    ir.BXWritePC(ir.GetRegister(Reg::LR));
    ir.SetTerm(Dynarmic::IR::Term::PopRSBHint{});
    for (unsigned i = 0; i < plan.words; ++i) {
        ir.block.CycleCount() += callbacks.GetTicksForCode(false, pc + 4 * i, words[i]);
    }
    // The backend uses the end PC for invalidation, including the BX instruction.
    ir.current_location = ir.current_location.AdvancePC(4 * plan.words);
    if (prepared)
        NativePreview::jit_hits.fetch_add(1, std::memory_order_relaxed);
    return plan.words;
}
} // namespace Core::NativeLeaf
