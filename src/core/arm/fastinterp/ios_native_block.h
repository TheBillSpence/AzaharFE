// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once
#include "fastinterp_types.h"
#include "../ios_native_preview.h"

namespace Core::FastInterp {
// Keep BX as a separate instruction so that ARM/Thumb interworking, block
// chaining, single-step detection and cache invalidation all remain unchanged.
inline bool BindNative(BasicBlock& block, const u8* page) {
    if (block.IsThumb() || block.inst_count < 2) return false;
    const auto kernel = NativePreview::Lookup(block.start_pc, page);
    const auto& p = kernel.plan;
    if (!p.words || block.inst_count != p.words ||
        block.end_pc != block.start_pc + 4 * p.words) return false;
    auto& ops = block.instructions;
    const auto ret = ops[p.words - 1];
    if (ret.opcode != Opcode::Bx || ret.cond != 14 || ret.branch.rm != 14) return false;
    unsigned ticks = 0;
    for (unsigned i = 0; i + 1 < p.words; ++i) {
        if (ops[i].inst_size != 4 || ops[i].cond != 14) return false;
        ticks += ops[i].ticks;
    }
    if (ticks > 255) return false;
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
    const NativePreview::Kernel kernel{{static_cast<NativeLeaf::Op>(n.kind), n.mask, n.value, 0}, n.source};
    return kernel.Apply(x);
}
} // namespace Core::FastInterp
