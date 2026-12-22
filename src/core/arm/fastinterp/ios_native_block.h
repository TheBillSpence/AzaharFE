// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once
#include "../ios_native_preview.h"
#include "fastinterp_types.h"

namespace Core::FastInterp {
// Replace the last immediate transfer and BX LR with a single handler.
// Preserve the original code range and slot count so Step re-decodes normally.
// The earlier instructions still use FastInterp's ordinary handlers.
inline bool BindMemory(BasicBlock& block, const NativePreview::MemoryPlan& plan) {
    using NativePreview::Action;
    if (!plan.count || block.IsThumb() || block.inst_count != plan.count + 1 ||
        block.end_pc != block.start_pc + 4 * block.inst_count)
        return false;
    const auto& ret = block.instructions[plan.count];
    auto& last = block.instructions[plan.count - 1];
    if (ret.opcode != Opcode::Bx || ret.cond != 14 || ret.branch.rm != 14 || ret.inst_size != 4 ||
        last.cond != 14 || last.inst_size != 4 || last.ticks + ret.ticks > 255)
        return false;
    const auto& step = plan.ops[plan.count - 1];
    Opcode fused;
    switch (last.opcode) {
    case Opcode::LdrImm:
        if (step.action != Action::Load32)
            return false;
        fused = Opcode::Read32Return;
        break;
    case Opcode::LdrBImm:
        if (step.action != Action::Load8)
            return false;
        fused = Opcode::Read8Return;
        break;
    case Opcode::LdrHImm:
        if (step.action != Action::Load16)
            return false;
        fused = Opcode::Read16Return;
        break;
    case Opcode::StrImm:
        if (step.action != Action::Store32)
            return false;
        fused = Opcode::Write32Return;
        break;
    case Opcode::StrBImm:
        if (step.action != Action::Store8)
            return false;
        fused = Opcode::Write8Return;
        break;
    case Opcode::StrHImm:
        if (step.action != Action::Store16)
            return false;
        fused = Opcode::Write16Return;
        break;
    default:
        return false;
    }
    if (step.base != last.ls.rn || step.dest != last.rd ||
        step.value != static_cast<u32>(last.ls.offset))
        return false;
    last.opcode = fused;
    last.ticks += ret.ticks;
    last.ls.flags = plan.writes ? 1 : 0;
    block.SetReoptimized();
    NativePreview::memory_interp.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// Keep BX as a separate instruction so that ARM/Thumb interworking, block
// chaining, single-step detection and cache invalidation all remain unchanged.
inline bool BindNative(BasicBlock& block, const u8* page) {
    if (block.IsThumb() || block.inst_count < 2)
        return false;
    NativePreview::MemoryPlan memory;
    const auto kernel = NativePreview::Lookup(block.start_pc, page, &memory);
    if (memory.count)
        return BindMemory(block, memory);
    const auto& p = kernel.plan;
    if (!p.words || block.inst_count != p.words || block.end_pc != block.start_pc + 4 * p.words)
        return false;
    auto& ops = block.instructions;
    const auto ret = ops[p.words - 1];
    if (ret.opcode != Opcode::Bx || ret.cond != 14 || ret.branch.rm != 14)
        return false;
    unsigned ticks = 0;
    for (unsigned i = 0; i + 1 < p.words; ++i) {
        if (ops[i].inst_size != 4 || ops[i].cond != 14)
            return false;
        ticks += ops[i].ticks;
    }
    if (ticks > 255)
        return false;
    ops[0] = {};
    ops[0].opcode = Opcode::NativeArithmetic;
    ops[0].cond = 14;
    ops[0].inst_size = 4 * (p.words - 1);
    ops[0].ticks = static_cast<u8>(ticks);
    ops[0].native = {p.mask, p.value, static_cast<u8>(p.op), static_cast<u8>(kernel.source)};
    ops[1] = ret;
    ops[2] = {};
    ops[2].opcode = Opcode::EndBlock;
    ops[2].cond = 14;
    block.inst_count = 2;
    block.SetReoptimized();
    return true;
}
inline u32 EvaluateNative(const DecodedInst& op, u32 x) {
    const auto& n = op.native;
    const NativePreview::Kernel kernel{{static_cast<NativeLeaf::Op>(n.kind), n.mask, n.value, 0},
                                       n.source};
    return kernel.Apply(x);
}
} // namespace Core::FastInterp
