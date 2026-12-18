// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#include <bit>
#include <cassert>
#include <cstdio>
#include <random>
#include <memory>
#include "core/arm/fastinterp/ios_native_block.h"
#include "core/arm/fastinterp/fastinterp_cache.h"

using namespace Core::NativePreview;
using namespace Core::FastInterp;
constexpr std::uint64_t USA = 0x0004000000081e00ULL;
constexpr Word BX = 0xe12fff1e;

int main() {
    static_assert(Supported(USA) && Supported(0x0004000000082400ULL) &&
                  Supported(0x000400000007a000ULL) && !Supported(USA + 1));
    std::mt19937 rng(6381);
    for (unsigned trial = 0; trial < 100000; ++trial) {
        const unsigned source = rng() % 13;
        const Word x = rng();
        Word y = x;
        const unsigned n = 1 + rng() % (MaxWords - 1);
        Word code[MaxWords]{};
        const Word ops[] = {0xe2800000, 0xe2400000, 0xe2000000, 0xe2200000, 0xe3800000, 0xe3c00000};
        for (unsigned i = 0; i < n; ++i) {
            const unsigned op = trial & 1 ? rng() % 2 : 2 + rng() % 4;
            code[i] = ops[op] | (i ? 0 : source << 16) | (rng() & 4095);
            const Word k = std::rotr(code[i] & 255u, int((code[i] >> 8) & 15) * 2);
            switch (op) {
            case 0: y += k; break;
            case 1: y -= k; break;
            case 2: y &= k; break;
            case 3: y ^= k; break;
            case 4: y |= k; break;
            case 5: y &= ~k; break;
            }
        }
        code[n] = BX;
        const auto k = Compile(code, n + 1);
        assert(k.source == source && k.plan.words == n + 1 && k.Apply(x) == y);
        code[0] |= 1u << 20;
        assert(!Compile(code, n + 1).plan.words);
    }
    for (const Word op : {0xe5900000u, 0xe5800000u, 0xe28f0000u, 0xe28d0000u, 0x12800001u,
                           0xe2801000u, 0xe1a0000eu, 0xe1a0000fu, 0xe1a0000du, 0xef000000u}) {
        const Word code[] = {op, BX};
        assert(!Compile(code, 2).plan.words);
    }
    const Word mov[] = {0xe1a00003, BX};
    assert(Compile(mov, 2).source == 3 && Compile(mov, 2).Apply(0xFEDC) == 0xFEDC);
    const Word sx[] = {0xe1a00c00, 0xe1a00c40, BX};
    assert(Compile(sx, 3).Apply(128) == 0xffffff80);
    std::array<Word, 2048> text{};
    const auto page = reinterpret_cast<const u8*>(text.data());
    text[0] = 0xeb000002; // forward BL to word 4
    text[4] = 0xe2830003;
    text[5] = 0xe2400001;
    text[6] = BX;
    text[7] = 0xebfffffb; // backward BL to the same target
    text[8] = 0xfb000001; // BLX, skip
    text[11] = 0xe3a00042;
    text[12] = BX;
    text[1020] = 0xeb000001;
    text[1023] = 0xe2400001; // page crossing
    text[1024] = BX;
    constexpr Word base = 0x00100000, pc = base + 16;
    assert(Scan(USA + 1, base, page, sizeof(text)).entries.empty());
    assert(Scan(USA, base, page, MaxText + 4).entries.empty());
    assert(Scan(USA, base, page, 24).entries.empty());
    assert(Scan(USA, 0xfffffff0, page, sizeof(text)).entries.empty());
    auto image = Scan(USA, base, page, sizeof(text));
    assert(image.targets == 2 && image.entries.size() == 1);
    Publish(std::move(image));
    assert(!Lookup(pc, nullptr).plan.words && !Lookup(pc + 4, page).plan.words);
    assert(Lookup(pc, page).Apply(40) == 42);
    for (unsigned i = 4; i <= 6; ++i) {
        text[i] ^= 1;
        assert(!Lookup(pc, page).plan.words);
        text[i] ^= 1;
    }
    auto cache = std::make_unique<BlockCache>();
    bool hit;
    auto* b = cache->LookupOrAllocate(pc, hit);
    b->inst_count = 3;
    b->end_pc = pc + 12;
    for (int i = 0; i < 3; ++i) {
        auto& op = b->instructions[i];
        op = {};
        op.cond = 14;
        op.inst_size = 4;
        op.ticks = 2 + i;
    }
    b->instructions[2].opcode = Opcode::Bx;
    b->instructions[2].branch.rm = 14;
    b->SetThumb(true);
    assert(!BindNative(*b, page));
    b->SetThumb(false);
    assert(BindNative(*b, page));
    const auto& ops = b->instructions;
    assert(b->inst_count == 2 && ops[0].native.source == 3 && ops[0].inst_size == 8);
    assert(ops[0].ticks == 5 && EvaluateNative(ops[0], 40) == 42);
    assert(ops[1].opcode == Opcode::Bx && ops[1].ticks == 4 && ops[1].branch.rm == 14);
    assert(ops[2].opcode == Opcode::EndBlock);
    cache->InvalidateRange(pc + 8, 4);
    assert(!cache->Lookup(pc) && !b->inst_count);
    Reset();
    assert(!Lookup(pc, page).plan.words);
    std::puts("PASS native preview: 100000 generated routines, bounds, fallback, ticks, invalidation");
}
