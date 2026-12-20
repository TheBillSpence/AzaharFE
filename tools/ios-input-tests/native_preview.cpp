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

static void TestTransfers() {
    const Word valid[] = {0xe5920004, 0xe5d21004, 0xe1d210b2, 0xe5820004, 0xe5c21004, 0xe1c210b2};
    const Opcode decoded[] = {Opcode::LdrImm, Opcode::LdrBImm, Opcode::LdrHImm,
                              Opcode::StrImm, Opcode::StrBImm, Opcode::StrHImm};
    const Opcode fused[] = {Opcode::Read32Return, Opcode::Read8Return, Opcode::Read16Return,
                            Opcode::Write32Return, Opcode::Write8Return, Opcode::Write16Return};
    for (unsigned i = 0; i < 6; ++i) {
        std::array<Word, 1024> data{0xebffffff, valid[i], BX};
        auto page = reinterpret_cast<const u8*>(data.data());
        auto m = Scan(USA, 0x100000, page, sizeof(data));
        assert(m.entries.size() == 1 && m.reads == (i < 3) && m.writes == (i >= 3));
        Publish(std::move(m));
        BasicBlock b{};
        b.start_pc = 0x100004;
        b.end_pc = b.start_pc + 8;
        b.inst_count = 2;
        auto& op = b.instructions[0];
        op.opcode = decoded[i];
        op.cond = 14;
        op.rd = i % 3 == 0 ? 0 : 1;
        op.ls.rn = 2;
        op.ls.offset = i % 3 == 2 ? 2 : 4;
        op.inst_size = 4;
        op.ticks = 3;
        auto& ret = b.instructions[1];
        ret.opcode = Opcode::Bx;
        ret.cond = 14;
        ret.branch.rm = 14;
        ret.inst_size = 4;
        ret.ticks = 2;
        data[1] ^= 1;
        assert(!BindNative(b, page));
        data[1] ^= 1;
        data[2] ^= 1;
        assert(!BindNative(b, page));
        data[2] ^= 1;
        op.ls.rn = 3;
        assert(!BindNative(b, page));
        op.ls.rn = 2;
        assert(BindNative(b, page) && op.opcode == fused[i] && op.ticks == 5);
        assert(b.inst_count == 2 && b.end_pc == b.start_pc + 8);
        Reset();
    }
    for (Word invalid : {0x05920004u, 0xe592f000u, 0xe59f0000u, 0xe59d0000u, 0xe52d0004u,
                         0xe4920004u, 0xe5b20004u, 0xe7920001u, 0xe1c200d2u, 0xe1c200f2u,
                         0xe12fff11u, 0xe2900001u, 0xe8bd8010u, 0xe1a0000fu, 0xef000000u}) {
        const Word code[] = {0xe5920000, invalid, BX};
        assert(!PrepareMemory(code, 3).count);
    }
    const Word no_return[] = {0xe5920000, 0xe2800001};
    assert(!PrepareMemory(no_return, 2).count);
    std::mt19937 rng(418);
    for (unsigned i = 0; i < 100000; ++i) {
        const Word d = rng() % 13, n = rng() % 13, off = rng() & 4095;
        const Word code[] = {(i & 1 ? 0xe5100000u : 0xe5800000u) |
                             (n << 16) | (d << 12) | off, BX};
        auto m = PrepareMemory(code, 2);
        assert(m.count == 1 && m.writes == !(i & 1));
        assert(m.ops[0].base == n && m.ops[0].dest == d);
        assert(m.ops[0].value == (i & 1 ? 0u - off : off));
    }
}

int main() {
    TestTransfers();
    assert(Supported(USA) && Supported(0x0004000000082400ULL) &&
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
    unsigned titles = 0;
    static_assert(std::size(LibRetro::IOSGame::profiles) == 10);
    for (const auto& profile : LibRetro::IOSGame::profiles) {
        for (auto low : profile.titles) {
            if (!low) continue;
            const auto id = 0x0004000000000000ULL | low;
            assert(Supported(id) && LibRetro::IOSGame::Find(id) == &profile);
            const auto candidate = Scan(id, base, page, sizeof(text));
            assert(candidate.entries.size() == 1);
            assert(candidate.Match(pc, page).Apply(40) == 42);
            text[4] ^= 1;
            assert(!candidate.Match(pc, page).plan.words);
            text[4] ^= 1;
            assert(!Supported(0x0004000E00000000ULL | low));
            assert(LibRetro::IOSGame::Select(id, 4, true, true, false).paths != 0);
            assert(!LibRetro::IOSGame::Select(id, 4, true, true, true).paths);
            assert(!LibRetro::IOSGame::Select(id, 4, false, true, false).paths);
            ++titles;
        }
    }
    std::printf("Verified ten profiles and %u regional program IDs\n", titles);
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
    std::puts("PASS native preview: 100000 transfers, 100000 generated routines, bounds, fallback, ticks, invalidation");
}
