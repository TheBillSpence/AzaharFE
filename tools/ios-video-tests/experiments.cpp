// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#include <array>
#include <bit>
#include <cassert>
#include <cstdio>
#include <random>
#include "core/arm/dynarmic/ios_leaf_plan.h"
#include "video_core/pica/ios_command_plan.h"
#include "video_core/pica/ordinary_register_write.h"
#include "video_core/renderer_vulkan/ios_frame_pair.h"
#include "video_core/renderer_vulkan/ios_transfer_history.h"

using Word = std::uint32_t;

static void TestLeaves() {
    using namespace Core::NativeLeaf;
    std::mt19937 random{6242};
    const Word ops[] = {0xe2000000, 0xe2200000, 0xe3800000, 0xe3c00000,
                        0xe2800000, 0xe2400000, 0xe3a00000, 0xe3e00000};
    for (unsigned test = 0; test < 50000; ++test) {
        const Word x = random();
        Word y = x;
        Word words[MaxWords]{};
        const unsigned n = 3 + random() % (MaxWords - 3);
        for (unsigned i = 0; i < n; ++i) {
            const auto op = test % 3 == 0 ? random() % 4 : test % 3 == 1 ? 4 + random() % 2 :
                            i == 0 ? 6 + random() % 2 : random() % 6;
            words[i] = ops[op] | (random() & 4095);
            const Word k = std::rotr(words[i] & 255u, int((words[i] >> 8) & 15) * 2);
            switch (op) {
            case 0: y &= k; break;
            case 1: y ^= k; break;
            case 2: y |= k; break;
            case 3: y &= ~k; break;
            case 4: y += k; break;
            case 5: y -= k; break;
            case 6: y = k; break;
            case 7: y = ~k; break;
            }
        }
        words[n] = 0xe12fff1e;
        const auto p = Decode(words, n + 1);
        assert(p.words == n + 1);
        assert(y == (p.op == Op::Constant ? p.value : p.op == Op::Add ? x + p.value :
                     (x & p.mask) ^ p.value));
        assert(!Decode(words, n).words);
        words[1] |= 1 << 20; // S bit
        assert(!Decode(words, n + 1).words);
    }
    for (const Word invalid : {0xe5900000u, 0xe5800000u, 0xe2810000u, 0xe2801000u,
                               0x12800000u, 0xe280f000u, 0xef000000u}) {
        const Word words[] = {0xe2800001, invalid, 0xe12fff1e};
        assert(!Decode(words, 3).words);
    }
    Word ext[] = {0xe1a00c00, 0xe1a00c40, 0xe12fff1e};
    assert(Decode(ext, 3).op == Op::SignedByte);
    assert(!Decode(ext, 2).words);
    ext[2] = 0xe12fff10;
    assert(!Decode(ext, 3).words);
}

static void TestCommands() {
    Pica::CommandPlans cache;
    std::array<Word, 16> masks{};
    for (unsigned i = 0; i < 16; ++i) {
        for (unsigned j = 0; j < 4; ++j) {
            if (i & (1 << j)) masks[i] |= 255u << (8 * j);
        }
    }
    Word regs[32]{};
    unsigned writes = 0;
    const auto ordinary = [](Word id) { return id < 32 && id != 17; };
    const auto write = [&](Word id, Word value, Word mask) {
        assert(ordinary(id));
        Pica::UpdateOrdinaryRegister(regs[id], value, mask);
        ++writes;
    };
    Word list[] = {1, 0x000f0001, 2, 0x803f0002, 3, 4, 5, 999,
                   0xffff00fe, 0x00010001, 7, 0x000f0011};
    assert(!cache.Run(list, 12, masks, ordinary, write).words && !writes);
    auto result = cache.Run(list, 12, masks, ordinary, write);
    assert(result.writes == 6 && result.words == 10 && !result.reused);
    assert(regs[1] == 254 && regs[2] == 2 && regs[5] == 5 && !regs[6]);
    list[0] = 0x12345678;
    list[5] = 200;
    result = cache.Run(list, 12, masks, ordinary, write);
    assert(result.reused && regs[1] == 0x123456fe && regs[4] == 200 && writes == 12);
    // A changed trigger in the middle, a short buffer, repeated stream data,
    // and a sequential range crossing a trigger must fall back before any write.
    for (Word header : {0x000f0011u, 0x803f000fu, 0x003f0002u, 0x803f001fu, 0x800fffffu}) {
        list[3] = header;
        assert(!cache.Run(list, 12, masks, ordinary, write).words);
        assert(!cache.Run(list, 12, masks, ordinary, write).words);
        assert(writes == 12);
    }
    list[3] = 0x803f0002;
    for (unsigned n = 0; n < 8; ++n) {
        assert(!cache.Run(list, n, masks, ordinary, write).words);
        assert(writes == 12);
    }
    // Compare replay to an independent walker, with changing masks and payloads.
    std::mt19937 random{240};
    Word expected[32]{};
    for (int i = 0; i < 32; ++i) expected[i] = regs[i];
    std::array<Word, 64> batch{};
    for (int pass = 0; pass < 10000; ++pass) {
        for (int i = 0; i < 64; i += 2) {
            if (!(pass % 4)) batch[i + 1] = (random() % 16) | ((random() % 16) << 16);
            batch[i] = random();
            auto& reg = expected[batch[i + 1] & 65535];
            const auto mask = masks[batch[i + 1] >> 16];
            reg = (reg & ~mask) | (batch[i] & mask);
        }
        result = cache.Run(batch.data(), batch.size(), masks, ordinary, write);
        if (!result.words) {
            assert(!(pass % 4));
            result = cache.Run(batch.data(), batch.size(), masks, ordinary, write);
        }
        assert(result.words == 64 && result.writes == 32);
        if (pass % 4) assert(result.reused);
        for (int i = 0; i < 32; ++i) assert(expected[i] == regs[i]);
    }
}

static void TestGraphics() {
    struct Rect { int left, top, right, bottom; };
    struct Layout {
        Rect top_screen, bottom_screen;
        bool top_screen_enabled = true, bottom_screen_enabled = true, additional_screen_enabled = false;
        float top_opacity = 1, bottom_opacity = 1;
    };
    Layout layout{{0, 0, 400, 240}, {40, 240, 360, 480}};
    assert(Vulkan::CanPairScreens(layout));
    layout.bottom_screen.top--;
    assert(!Vulkan::CanPairScreens(layout));
    layout.bottom_screen = {400, 0, 720, 240};
    assert(Vulkan::CanPairScreens(layout));
    layout.bottom_opacity = 0.5f;
    assert(!Vulkan::CanPairScreens(layout));
    layout.bottom_opacity = 1;
    layout.additional_screen_enabled = true;
    assert(!Vulkan::CanPairScreens(layout));
    layout.additional_screen_enabled = false;
    layout.top_screen_enabled = false;
    assert(!Vulkan::CanPairScreens(layout));

    Vulkan::TransferHistory history;
    const Vulkan::TransferHistory::Input input{11, 32, 0, 240, 400, 0, false};
    assert(!history.Matches(input, 1, 3));
    history.Remember(input, 1, 3);
    assert(!history.Matches(input, 2, 3));
    assert(history.Matches(input, 2, 4));
    assert(!history.Matches(input, 3, 4));
    for (unsigned i = 0; i < 5; ++i) {
        auto changed = input;
        if (i == 0) ++changed.source;
        if (i == 1) ++changed.revision;
        if (i == 2) std::swap(changed.top, changed.bottom);
        if (i == 3) ++changed.left;
        if (i == 4) changed.copy = true;
        assert(!history.Matches(changed, 2, 4));
    }
    history.Remember(input, 2, 4);
    assert(history.Matches(input, 3, 5));
    history = {};
    assert(!history.Matches(input, 3, 6));
}

static void TestReuseGate() {
    Vulkan::ReuseGate gate;
    unsigned probes = 0;
    for (unsigned i = 0; i < 13636; ++i) {
        probes += gate.Probing();
        gate.Record(false);
    }
    assert(probes == 2816);
    for (unsigned i = 0; i < Vulkan::ReuseGate::Cooldown; ++i)
        gate.Record(gate.Probing());
    assert(gate.Probing());
    for (unsigned i = 0; i < 2048; ++i) {
        assert(gate.Probing());
        gate.Record(i % 100 == 0);
    }
}

int main() {
    TestReuseGate();
    TestLeaves();
    TestCommands();
    TestGraphics();
    std::puts("PASS 50,000 ARM leaves, 320,000 dynamic writes, screen pairing and reuse guards");
}
