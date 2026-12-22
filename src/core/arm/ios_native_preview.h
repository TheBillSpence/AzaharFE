// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <utility>
#include <vector>
#include "../../citra_libretro/ios_game_profile.h"
#include "dynarmic/ios_leaf_plan.h"
#include "ios_memory_plan.h"

// A limited static translator. Bind direct A32 call targets to native arithmetic
// kernels before guest execution. No executable pages, dynamic libraries or file cache.
namespace Core::NativePreview {
using namespace NativeLeaf;
constexpr unsigned Capacity = 4096;
constexpr unsigned MaxText = 32 * 1024 * 1024;

constexpr bool Supported(std::uint64_t id) {
    return LibRetro::IOSGame::Find(id) != nullptr;
}

struct Kernel {
    Plan plan{};
    unsigned source{};
    Word Apply(Word x) const {
        switch (plan.op) {
        case Op::Constant:
            return plan.value;
        case Op::Add:
            return x + plan.value;
        case Op::Bits:
            return (x & plan.mask) ^ plan.value;
        case Op::SignedByte:
            return ((x & 255u) ^ 128u) - 128u;
        case Op::SignedHalf:
            return ((x & 65535u) ^ 32768u) - 32768u;
        default:
            return x;
        }
    }
};

inline Kernel Compile(const Word* input, unsigned count) {
    if (count < 2)
        return {};
    std::array<Word, MaxWords> code{};
    count = std::min(count, MaxWords);
    std::copy_n(input, count, code.begin());
    const Word first = code[0];
    unsigned source = 0;
    // Only the first operation may use a different input. All writes
    // must be to r0. Reject SP, LR, PC, predicates, memory and flag writes.
    if ((first & 0xfffffff0u) == 0xe1a00000u) { // MOV r0, rm
        source = first & 15;
        code[0] = 0xe2800000; // ADD r0, r0, #0
        if (count > 2 && (input[1] & 0xfff00000u) != 0xe2800000u &&
            (input[1] & 0xfff00000u) != 0xe2400000u)
            code[0] = 0xe2200000; // EOR r0, r0, #0
    } else {
        switch (first & 0xfff0f000u) {
        case 0xe2800000:
        case 0xe2400000:
        case 0xe2000000:
        case 0xe2200000:
        case 0xe3800000:
        case 0xe3c00000:
            source = (first >> 16) & 15;
            code[0] &= ~0xf0000u;
            break;
        default:
            break;
        }
    }
    if (source > 12)
        return {};
    return {Decode(code.data(), count, true), source};
}

struct Entry {
    Word pc;
    Kernel kernel;
    std::array<Word, MaxWords> original;
    MemoryPlan memory{};
    unsigned Words() const {
        return memory.count ? memory.count + 1 : kernel.plan.words;
    }
};
struct Image {
    std::vector<Entry> entries;
    unsigned targets{}, reads{}, writes{};
    bool truncated{};

    Kernel Match(Word pc, const std::uint8_t* page, MemoryPlan* memory = nullptr) const {
        if (!page || (pc & 3))
            return {};
        const auto it = std::lower_bound(entries.begin(), entries.end(), pc,
                                         [](const Entry& e, Word addr) { return e.pc < addr; });
        if (it == entries.end() || it->pc != pc ||
            std::memcmp(page + (pc & 4095), it->original.data(), 4 * it->Words()))
            return {};
        if (memory)
            *memory = it->memory;
        return it->kernel;
    }
};

// Input is the loader's final, patched .text. Supported hosts are little endian.
// Every entry is within one 4 KiB page. Never retain a pointer into guest RAM.
inline Image Scan(std::uint64_t id, Word base, const std::uint8_t* text, std::size_t size) {
    Image out;
    if (!Supported(id) || !text || (base & 3) || size < 8 || size > MaxText || (size & 3) ||
        base > 0xffffffffu - size)
        return out;
    std::vector<bool> called(size / 4);
    for (unsigned i = 0; i < size; i += 4) {
        Word op;
        std::memcpy(&op, text + i, 4);
        if ((op & 0x0f000000u) != 0x0b000000u || op >> 28 == 15)
            continue;
        const Word delta = ((op & 0xffffff) ^ 0x800000u) - 0x800000u;
        const Word offset = i + 8u + 4u * delta;
        if (offset < size)
            called[offset / 4] = true;
    }
    for (unsigned i = 0; i < size; i += 4) {
        if (!called[i / 4])
            continue;
        ++out.targets;
        const Word pc = base + i;
        const unsigned n =
            std::min({MaxWords, unsigned((size - i) / 4), (4096u - (pc & 4095)) / 4});
        Entry entry{pc, {}, {}};
        std::memcpy(entry.original.data(), text + i, n * 4);
        entry.kernel = Compile(entry.original.data(), n);
        if (!entry.kernel.plan.words)
            entry.memory = PrepareMemory(entry.original.data(), n);
        if (!entry.Words())
            continue;
        if (out.entries.size() == Capacity) {
            out.truncated = true;
            break;
        }
        if (entry.memory.count) {
            if (entry.memory.writes)
                ++out.writes;
            else
                ++out.reads;
        }
        out.entries.push_back(entry);
    }
    return out;
}

// One active libretro game. Readers only run at translation or block decode.
// The disabled path avoids locking and all scan allocations.
inline Image image;
inline std::mutex image_mutex;
inline std::atomic<bool> active{};
inline std::atomic<unsigned> jit_hits{}, interp_hits{};
inline std::atomic<bool> measure{};
inline std::atomic<unsigned> memory_jit{}, memory_interp{}, frames{};
inline std::atomic<std::uint64_t> read_runs{}, write_runs{};
inline void CountRead() {
    read_runs.fetch_add(1, std::memory_order_relaxed);
}
inline void CountWrite() {
    write_runs.fetch_add(1, std::memory_order_relaxed);
}
inline void Reset() {
    std::lock_guard lock(image_mutex);
    active.store(false);
    image = {};
    jit_hits.store(0);
    interp_hits.store(0);
    memory_jit.store(0);
    memory_interp.store(0);
    read_runs.store(0);
    write_runs.store(0);
    measure.store(false);
    frames.store(0);
}
inline void Publish(Image data) {
    const bool enabled = !data.entries.empty();
    std::lock_guard lock(image_mutex);
    image = std::move(data);
    active.store(enabled);
}
inline Kernel Lookup(Word pc, const std::uint8_t* page, MemoryPlan* memory = nullptr) {
    if (memory)
        memory->count = 0;
    if (!active.load(std::memory_order_relaxed))
        return {};
    std::lock_guard lock(image_mutex);
    return image.Match(pc, page, memory);
}
} // namespace Core::NativePreview
