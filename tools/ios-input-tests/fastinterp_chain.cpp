// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version

#include <cassert>
#include <cstddef>
#include <memory>
#include "core/arm/fastinterp/fastinterp_cache.h"

using namespace Core::FastInterp;

int main() {
    auto cache = std::make_unique<BlockCache>();
    auto decode = [&](u32 pc, bool thumb) {
        bool hit;
        auto* block = cache->LookupOrAllocate(pc, hit);
        assert(!hit);
        block->SetThumb(thumb);
        block->inst_count = 1;
        block->end_pc = pc + (thumb ? 2 : 4);
        return block;
    };
    auto* source = decode(0x1000, false);
    auto* a = decode(0x2000, false);
    auto* b = decode(0x3000, true);
    assert(cache->LookupChain(*source, 0x1000, false) == source);
    assert(!cache->LookupChain(*source, 0x1000, true));
    assert(!cache->LookupChain(*source, 0x4000, false));
    for (int i = 0; i < 64; ++i) {
        assert(cache->LookupChain(*source, 0x2000, false) == a);
        assert(cache->LookupChain(*source, 0x3000, true) == b);
    }
    assert(source->chain_target == b && source->alternate_target == a);
    assert(!cache->LookupChain(*source, 0x3000, false));
    assert(!cache->LookupChain(*source, 0x2000, true));

    cache->InvalidateRange(0x2001, 1);
    assert(!cache->LookupChain(*source, 0x2000, false));
    assert(cache->LookupChain(*source, 0x3000, true) == b);
    auto* c = decode(0x4000, false);
    assert(cache->LookupChain(*source, 0x4000, false) == c);
    assert(source->alternate_target == b);
    cache->InvalidateRange(0x4000, 4);
    assert(!cache->LookupChain(*source, 0x4000, false));
    assert(cache->LookupChain(*source, 0x3000, true) == b);
    // Keep a predecessor outside the cache so filling it can evict the
    // target without evicting the predecessor first.
    BasicBlock survivor{};
    survivor.start_pc = 0x800;
    survivor.inst_count = 1;
    assert(cache->LookupChain(survivor, 0x3000, true) == b);
    for (u32 i = 0; i < CACHE_SIZE * 8 && b->start_pc == 0x3000; ++i) {
        decode(0x10000 + i * 4, true);
    }
    assert(b->start_pc != 0x3000);
    assert(!cache->LookupChain(survivor, 0x3000, true));
    assert(cache->LookupChain(survivor, b->start_pc, true) == b);
    cache->Clear();
    assert(!source->chain_target && !source->alternate_target);
    assert(!cache->LookupChain(*source, 0x1000, false));
}
