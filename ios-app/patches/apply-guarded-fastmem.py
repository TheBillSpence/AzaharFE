#!/usr/bin/env python3
"""Patch the pinned ARM64 backend for checked native fastmem, without intentional faults."""
from pathlib import Path
root = Path("externals/dynarmic/src/dynarmic")

def edit(path, before, after, count=1):
    file = root / path
    data = file.read_text()
    if data.count(before) != count:
        raise SystemExit(f"{path}: expected {count} instances of {before!r}, got {data.count(before)}")
    file.write_text(data.replace(before, after))

edit("interface/A32/config.h",
     "    std::optional<uintptr_t> fastmem_pointer = std::nullopt;",
     "    std::optional<uintptr_t> fastmem_pointer = std::nullopt;\n"
     "    uintptr_t guarded_fastmem_table = 0;")
edit("backend/arm64/emit_arm64.h",
     "    std::optional<u64> fastmem_pointer;",
     "    std::optional<u64> fastmem_pointer;\n    u64 guarded_fastmem_table = 0;")
edit("backend/arm64/a32_address_space.cpp",
     "        .fastmem_pointer = conf.fastmem_pointer,",
     "        .fastmem_pointer = conf.fastmem_pointer,\n"
     "        .guarded_fastmem_table = conf.guarded_fastmem_table,")
edit("backend/arm64/a32_address_space.cpp",
     "        if (conf.page_table) {\n            code.MOV(Xpagetable, mcl::bit_cast<u64>(conf.page_table));\n        }",
     "        if (conf.guarded_fastmem_table) {\n"
     "            code.MOV(Xpagetable, conf.guarded_fastmem_table);\n"
     "        } else if (conf.page_table) {\n"
     "            code.MOV(Xpagetable, mcl::bit_cast<u64>(conf.page_table));\n        }", 2)
edit("backend/arm64/emit_arm64_memory.cpp",
     "    if (!ctx.conf.fastmem_pointer || !ctx.fastmem.SupportsFastmem()) {",
     "    if (ctx.conf.fastmem_pointer && ctx.conf.guarded_fastmem_table) {\n"
     "        return std::make_tuple(ctx.block.Location(), inst->GetName());\n"
     "    }\n"
     "    if (!ctx.conf.fastmem_pointer || !ctx.fastmem.SupportsFastmem()) {")
edit("backend/arm64/emit_arm64_memory.cpp",
     "    if (ctx.conf.fastmem_address_space_bits == 64 || ShouldExt32(ctx)) {",
     """    if (ctx.conf.guarded_fastmem_table) {
        if constexpr (bitsize > 8) {
            if (ordered) {
                // LDAR/STLR require natural alignment; aligned accesses cannot
                // straddle a 16 KiB group.
                code.TST(Xaddr, bitsize / 8 - 1);
                code.B(NE, *fallback);
            } else {
                // A <=16-byte access crosses a group iff bit 14 flips.
                code.ADD(Xscratch0, Xaddr, bitsize / 8 - 1);
                code.EOR(Xscratch0, Xscratch0, Xaddr);
                // Use a local short branch; the deferred fallback may be far away.
                oaknut::Label within;
                code.TBZ(Xscratch0, 14, within);
                code.B(*fallback);
                code.l(within);
            }
        }
        code.UBFX(Xscratch0, Xaddr, 14, 18);
        code.ADD(Xscratch0, Xpagetable, Xscratch0);
        code.LDARB(Wscratch0, Xscratch0);
        code.CBZ(Wscratch0, *fallback);
        return std::make_pair(Xfastmem, Xaddr);
    }
    if (ctx.conf.fastmem_address_space_bits == 64 || ShouldExt32(ctx)) {""")
edit("backend/arm64/emit_arm64_memory.cpp",
     "FastmemEmitVAddrLookup(oaknut::CodeGenerator& code, EmitContext& ctx, oaknut::XReg Xaddr, const SharedLabel& fallback)",
     "FastmemEmitVAddrLookup(oaknut::CodeGenerator& code, EmitContext& ctx, oaknut::XReg Xaddr, const SharedLabel& fallback, bool ordered)")
edit("backend/arm64/emit_arm64_memory.cpp",
     "FastmemEmitVAddrLookup<bitsize>(code, ctx, Xaddr, fallback)",
     "FastmemEmitVAddrLookup<bitsize>(code, ctx, Xaddr, fallback, ordered)", 2)
print("Patched ARM64 guarded fastmem.")

# Guard misses can still refer to valid ordinary 4 KiB RAM pages which
# cannot be mapped as a complete 16 KiB iOS host page. Execute a native
# page-table lookup only on the deferred path, leaving alias hits unchanged.
# A null entry, cross-page access or misaligned ordered access still calls
# the real memory callback (MMIO, rasterizer coherency, watchpoints, etc).
edit("backend/arm64/emit_arm64_memory.cpp",
     "template<size_t bitsize>\nvoid FastmemEmitReadMemory(",
     """template<size_t bitsize>
void EmitGuardMissPageLookup(oaknut::CodeGenerator& code, EmitContext& ctx,
                            oaknut::XReg Xaddr, const SharedLabel& callback, bool ordered) {
    static_assert(bitsize == 8 || bitsize == 16 || bitsize == 32 ||
                  bitsize == 64 || bitsize == 128);
    if constexpr (bitsize > 8) {
        if (ordered) {
            code.TST(Xaddr, bitsize / 8 - 1);
            code.B(NE, *callback);
        } else {
            code.AND(Xscratch0, Xaddr, 0xfff);
            code.CMP(Xscratch0, 4096 - bitsize / 8);
            code.B(HI, *callback);
        }
    }
    code.MOV(Xscratch1, ctx.conf.page_table_pointer);
    code.UBFX(Xscratch0, Xaddr, 12, 20);
    code.LDR(Xscratch0, Xscratch1, Xscratch0, LSL, 3);
    code.CBZ(Xscratch0, *callback);
    code.AND(Xscratch1, Xaddr, 0xfff);
}

inline bool CanUseGuardMissPageTable(const EmitContext& ctx) {
    return ctx.conf.guarded_fastmem_table && ctx.conf.page_table_pointer &&
           ctx.conf.page_table_address_space_bits == 32 &&
           !ctx.conf.absolute_offset_page_table && !ctx.conf.page_table_pointer_mask_bits;
}

template<size_t bitsize>
void FastmemEmitReadMemory(""")
edit("backend/arm64/emit_arm64_memory.cpp",
     "            });\n\n        code.l(*fallback);\n        code.MOV(Xscratch0, Xaddr);",
     """            });

        code.l(*fallback);
        if (CanUseGuardMissPageTable(ctx)) {
            const auto callback = GenSharedLabel();
            EmitGuardMissPageLookup<bitsize>(code, ctx, Xaddr, callback, ordered);
            EmitMemoryLdr<bitsize>(code, Rvalue.index(), Xscratch0, Xscratch1, ordered);
            code.B(*end);
            code.l(*callback);
        }
        code.MOV(Xscratch0, Xaddr);""")
edit("backend/arm64/emit_arm64_memory.cpp",
     "            });\n\n        code.l(*fallback);\n        if constexpr (bitsize == 128) {",
     """            });

        code.l(*fallback);
        if (CanUseGuardMissPageTable(ctx)) {
            const auto callback = GenSharedLabel();
            EmitGuardMissPageLookup<bitsize>(code, ctx, Xaddr, callback, ordered);
            EmitMemoryStr<bitsize>(code, Rvalue.index(), Xscratch0, Xscratch1, ordered);
            code.B(*end);
            code.l(*callback);
        }
        if constexpr (bitsize == 128) {""")
print("Patched native 4 KiB fastmem guard-miss path.")


# A32 cache generation and direct dispatch cache. Keep invalidated/recycled
# host addresses out of both the dispatcher and the return stack.
edit("interface/A32/config.h",
     "    uintptr_t guarded_fastmem_table = 0;",
     "    uintptr_t guarded_fastmem_table = 0;\n"
     "    void (*azahar_cache_event)(size_t used, size_t capacity, bool cleared) = nullptr;")
edit("backend/arm64/address_space.h", "#include <map>", "#include <array>\n#include <map>")
edit("backend/arm64/address_space.h", "    void ClearCache();", "    virtual void ClearCache();")
edit("backend/arm64/address_space.h", "    const size_t code_cache_size;",
     """    // Generation protects cached host addresses from reuse after invalidation.
    struct DispatchEntry {
        u64 descriptor = 0;
        u64 generation = 0;
        CodePtr entry = nullptr;
    };
    std::array<DispatchEntry, 1024> dispatch_cache{};
    u64 cache_generation = 1;
    bool use_fast_dispatch = false;
    void (*cache_event)(size_t, size_t, bool) = nullptr;

    const size_t code_cache_size;""")
edit("backend/arm64/address_space.cpp",
     """    if (CodePtr block_entry = Get(descriptor)) {
        return block_entry;
    }

    IR::Block ir_block = GenerateIR(descriptor);
    const EmittedBlockInfo block_info = Emit(std::move(ir_block));
    return block_info.entry_point;""",
     """    const u64 key = descriptor.Value();
    auto& cached = dispatch_cache[((key >> 1) ^ (key >> 11) ^ (key >> 32)) & (dispatch_cache.size() - 1)];
    if (use_fast_dispatch && cached.entry && cached.generation == cache_generation &&
        cached.descriptor == key) {
        return cached.entry;
    }
    CodePtr entry = Get(descriptor);
    if (!entry) {
        IR::Block ir_block = GenerateIR(descriptor);
        entry = Emit(std::move(ir_block)).entry_point;
    }
    if (use_fast_dispatch) {
        cached = {key, cache_generation, entry};
    }
    return entry;""")
edit("backend/arm64/address_space.cpp",
     "void AddressSpace::InvalidateBasicBlocks(const tsl::robin_set<IR::LocationDescriptor>& descriptors) {\n    UnprotectCodeMemory();",
     "void AddressSpace::InvalidateBasicBlocks(const tsl::robin_set<IR::LocationDescriptor>& descriptors) {\n"
     "    if (descriptors.empty()) return;\n    ++cache_generation;\n    UnprotectCodeMemory();")
edit("backend/arm64/address_space.cpp", "void AddressSpace::ClearCache() {\n    block_entries.clear();",
     "void AddressSpace::ClearCache() {\n    ++cache_generation;\n    block_entries.clear();")
edit("backend/arm64/address_space.cpp", "    code.set_offset(prelude_info.end_of_prelude);",
     "    code.set_offset(prelude_info.end_of_prelude);\n"
     "    if (cache_event) cache_event(static_cast<size_t>(code.offset()), code_cache_size, true);")
edit("backend/arm64/address_space.cpp", "    RegisterNewBasicBlock(block, block_info);",
     "    RegisterNewBasicBlock(block, block_info);\n"
     "    if (cache_event) cache_event(static_cast<size_t>(code.offset()), code_cache_size, false);")
edit("backend/arm64/a32_address_space.h",
     "    void InvalidateCacheRanges(const boost::icl::interval_set<u32>& ranges);",
     "    void InvalidateCacheRanges(const boost::icl::interval_set<u32>& ranges);\n    void ClearCache() override;")
edit("backend/arm64/a32_address_space.cpp", "        , conf(conf) {\n    EmitPrelude();",
     "        , conf(conf) {\n"
     "    use_fast_dispatch = conf.HasOptimization(OptimizationFlag::FastDispatch);\n"
     "    cache_event = conf.azahar_cache_event;\n    EmitPrelude();")
edit("backend/arm64/a32_address_space.cpp", "void A32AddressSpace::EmitPrelude() {",
     "void A32AddressSpace::ClearCache() {\n    block_ranges.ClearCache();\n    AddressSpace::ClearCache();\n}\n\n"
     "void A32AddressSpace::EmitPrelude() {")
edit("backend/arm64/a32_address_space.cpp",
     """            code.LDR(Xscratch0, l_return_to_dispatcher);
            for (size_t i = 0; i < RSBCount; i++) {
                code.STR(Xscratch0, SP, offsetof(StackLayout, rsb) + offsetof(RSBEntry, code_ptr) + i * sizeof(RSBEntry));
            }""",
     """            code.LDR(Xscratch0, l_return_to_dispatcher);
            code.STR(WZR, SP, offsetof(StackLayout, rsb_ptr));
            for (size_t i = 0; i < RSBCount; i++) {
                code.STR(XZR, SP, offsetof(StackLayout, rsb) + offsetof(RSBEntry, target) + i * sizeof(RSBEntry));
                code.STR(Xscratch0, SP, offsetof(StackLayout, rsb) + offsetof(RSBEntry, code_ptr) + i * sizeof(RSBEntry));
            }""", 2)
edit("backend/arm64/a32_address_space.cpp",
     """        code.LDR(X0, l_this);
        code.MOV(X1, Xstate);
        code.LDR(Xscratch0, l_addr);
        code.BLR(Xscratch0);
        code.BR(X0);

        const auto fn = [](A32AddressSpace& self, A32JitState& context) -> CodePtr {
            return self.GetOrEmit(context.GetLocationDescriptor());
        };""",
     """        code.LDR(X0, l_this);
        code.MOV(X1, Xstate);
        code.ADD(X2, SP, 0);
        code.LDR(Xscratch0, l_addr);
        code.BLR(Xscratch0);
        code.BR(X0);

        const auto fn = [](A32AddressSpace& self, A32JitState& context, StackLayout& stack) -> CodePtr {
            const u64 generation = self.cache_generation;
            const auto entry = self.GetOrEmit(context.GetLocationDescriptor());
            if (generation != self.cache_generation &&
                self.conf.HasOptimization(OptimizationFlag::ReturnStackBuffer)) {
                stack.rsb_ptr = 0;
                for (auto& prediction : stack.rsb) {
                    prediction = {0, mcl::bit_cast<u64>(self.prelude_info.return_to_dispatcher)};
                }
            }
            return entry;
        };""")
# Every direct branch that bypasses the normal dispatcher must observe a halt
# request. Retain the guest cycle accounting and normal PC-write fallback.
edit("backend/arm64/emit_arm64_a32.cpp",
     """        if (ctx.conf.enable_cycle_counting) {
            code.CMP(Xticks, 0);
            code.B(LE, fail);
            EmitBlockLinkRelocation(code, ctx, terminal.next, BlockRelocationType::Branch);
        } else {
            code.LDAR(Wscratch0, Xhalt);
            code.CBNZ(Wscratch0, fail);
            EmitBlockLinkRelocation(code, ctx, terminal.next, BlockRelocationType::Branch);
        }""",
     """        code.LDAR(Wscratch0, Xhalt);
        code.CBNZ(Wscratch0, fail);
        if (ctx.conf.enable_cycle_counting) {
            code.CMP(Xticks, 0);
            code.B(LE, fail);
        }
        EmitBlockLinkRelocation(code, ctx, terminal.next, BlockRelocationType::Branch);""")
edit("backend/arm64/emit_arm64_a32.cpp",
     """    if (ctx.conf.HasOptimization(OptimizationFlag::BlockLinking) && !is_single_step) {
        EmitBlockLinkRelocation(code, ctx, terminal.next, BlockRelocationType::Branch);
    }""",
     """    if (ctx.conf.HasOptimization(OptimizationFlag::BlockLinking) && !is_single_step) {
        oaknut::Label fail;
        code.LDAR(Wscratch0, Xhalt);
        code.CBNZ(Wscratch0, fail);
        if (ctx.conf.enable_cycle_counting) {
            code.CMP(Xticks, 0);
            code.B(LE, fail);
        }
        EmitBlockLinkRelocation(code, ctx, terminal.next, BlockRelocationType::Branch);
        code.l(fail);
    }""")
edit("backend/arm64/emit_arm64_a32.cpp",
     """        oaknut::Label fail;

        code.LDR(Wscratch2, SP, offsetof(StackLayout, rsb_ptr));""",
     """        oaknut::Label fail;
        code.LDAR(Wscratch0, Xhalt);
        code.CBNZ(Wscratch0, fail);
        if (ctx.conf.enable_cycle_counting) {
            code.CMP(Xticks, 0);
            code.B(LE, fail);
        }

        code.LDR(Wscratch2, SP, offsetof(StackLayout, rsb_ptr));""")
print("Patched A32 cache generation, dispatch cache, return stack and safe checkpoints.")

# Fetch the exact scheduler budget once, after translation and immediately
# before entering the generated prelude. Pass it in the native argument
# register instead of a JIT-to-C++ trampoline round-trip.
edit("backend/arm64/a32_address_space.h",
     "    friend class A32Core;",
     "    friend class A32Core;\n"
     "    using RunWithBudget = HaltReason (*)(CodePtr, void*, volatile u32*, u64);\n"
     "    RunWithBudget run_with_budget = nullptr;")
edit("backend/arm64/a32_address_space.cpp",
     "    prelude_info.run_code = code.xptr<PreludeInfo::RunCodeFuncType>();",
     "    run_with_budget = code.xptr<RunWithBudget>();")
edit("backend/arm64/a32_address_space.cpp",
     """            code.BL(prelude_info.get_ticks_remaining);
            code.MOV(Xticks, X0);
            code.STR(Xticks, SP, offsetof(StackLayout, cycles_to_run));""",
     """            code.MOV(Xticks, X3);
            code.STR(Xticks, SP, offsetof(StackLayout, cycles_to_run));""")
edit("backend/arm64/a32_core.h",
     "        return process.prelude_info.run_code(entry_point, &thread_ctx, halt_reason);",
     """        const u64 budget = process.conf.enable_cycle_counting
            ? process.conf.callbacks->GetTicksRemaining() : 0;
        return process.run_with_budget(entry_point, &thread_ctx, halt_reason, budget);""")
print("Patched direct A32 scheduler budget handoff.")
