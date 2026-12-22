// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once

#include <array>
#include <cstring>
#include "citra_libretro/ios_game_profile.h"
#include "video_core/shader/generator/pica_fs_config.h"
#include "video_core/shader/generator/tev_operand_count.h"

namespace Vulkan::IOSDraw {

using Stage = Pica::TexturingRegs::TevStageConfig;
using Op = Stage::Operation;
using Source = Stage::Source;
using Compare = Pica::FramebufferRegs::CompareFunc;
using Config = Pica::Shader::FSConfig;
using Stages = std::array<Pica::Shader::TevStageConfigRaw, 6>;

// Only byte endpoints are folded. Other constants can round differently when
// converted to shader floats and then truncated to an integer for the test.
inline Compare AlphaTest(const Pica::RegsInternal& regs) {
    const auto& test = regs.framebuffer.output_merger.alpha_test;
    const Compare func = test.func.Value();
    if (!test.enable || func == Compare::Always)
        return Compare::Always;
    if (func == Compare::Never)
        return Compare::Never;
    const u32 ref = test.ref;
    if ((func == Compare::LessThan && ref == 0) || (func == Compare::GreaterThan && ref == 255))
        return Compare::Never;
    if ((func == Compare::GreaterThanOrEqual && ref == 0) ||
        (func == Compare::LessThanOrEqual && ref == 255))
        return Compare::Always;

    const auto stages = regs.texturing.GetTevStages();
    for (int i = 5; i >= 0; --i) {
        const auto& s = stages[i];
        if (s.color_op == Op::Dot3_RGBA || s.alpha_op != Op::Replace ||
            s.alpha_modifier1 != Stage::AlphaModifier::SourceAlpha || s.alpha_scale != 0)
            return func;
        if (s.alpha_source1 == Source::Previous)
            continue;
        if (s.alpha_source1 != Source::Constant)
            return func;
        const u32 a = s.const_a;
        if (a != 0 && a != 255)
            return func;
        const bool pass = func == Compare::Equal                ? a == ref
                          : func == Compare::NotEqual           ? a != ref
                          : func == Compare::GreaterThan        ? a > ref
                          : func == Compare::LessThan           ? a < ref
                          : func == Compare::GreaterThanOrEqual ? a >= ref
                                                                : a <= ref;
        return pass ? Compare::Always : Compare::Never;
    }
    return func;
}

struct Material {
    unsigned dead{};
    bool uses_lighting{};
};

// Keep both color and alpha whenever either result of a stage is needed.
// This includes Dot3_RGBA, cross-channel modifiers and blending. Delayed
// combiner-buffer reads may source RGB and alpha from different writers.
inline Material Analyze(const Stages& stages, unsigned updates) {
    unsigned live = 1u << 5;
    bool lighting = false;
    for (int i = 5; i >= 0; --i) {
        if (!(live & (1u << i)))
            continue;
        const Stage stage = stages[i];
        if (stage.color_op > Op::AddThenMultiply || stage.alpha_op > Op::AddThenMultiply)
            return {0, true};
        const auto trace = [&](unsigned bits, Op op) {
            const auto n = Pica::Shader::Generator::TevOperandCount(op);
            for (unsigned k = 0; k < n; ++k) {
                Source source = static_cast<Source>((bits >> (k * 4)) & 15);
                if (!i && source == Source::Previous)
                    source = static_cast<Source>((bits >> 8) & 15);
                if (source == Source::Previous && i) {
                    live |= 1u << (i - 1);
                } else if (source == Source::PreviousBuffer) {
                    unsigned needed = 0x11;
                    for (int j = i - 2; j >= 0 && needed; --j) {
                        const unsigned saved = (updates >> j) & needed;
                        if (saved)
                            live |= 1u << j;
                        needed &= ~saved;
                    }
                } else if (source == Source::PrimaryFragmentColor ||
                           source == Source::SecondaryFragmentColor) {
                    lighting = true;
                }
            }
        };
        trace(stage.sources_raw, stage.color_op.Value());
        if (stage.color_op != Op::Dot3_RGBA)
            trace(stage.sources_raw >> 16, stage.alpha_op.Value());
    }
    return {0x3fu & ~live, lighting};
}

struct Reduction {
    unsigned removed{};
    bool unlit{};
    bool cached{};
};

class Materials {
    struct Entry {
        Stages stages{};
        unsigned updates = 256;
        Material plan{};
    };
    std::array<Entry, 64> entries{};

public:
    Reduction Apply(Config& config) {
        auto& stages = config.texture.tev_stages;
        const unsigned updates = config.texture.combiner_buffer_input;
        // Hash is just a slot hint. All operation bits are checked on every hit.
        unsigned hint = updates;
        for (const auto& stage : stages)
            hint = (hint * 16777619u) ^ stage.sources_raw ^ (stage.ops_raw << 8);
        auto& entry = entries[(hint ^ (hint >> 16)) & 63];
        const bool hit = entry.updates == updates &&
                         !std::memcmp(entry.stages.data(), stages.data(), sizeof(stages));
        if (!hit)
            entry = {stages, updates, Analyze(stages, updates)};
        Reduction result{0, false, hit};
        // Both shader generators emit no arithmetic for this exact passthrough.
        // Retain the stage index and buffer timing, including stage zero.
        constexpr Pica::Shader::TevStageConfigRaw pass{0x000f000f, 0, 0, 0};
        for (unsigned i = 0; i < stages.size(); ++i) {
            if (!(entry.plan.dead & (1u << i)))
                continue;
            if (std::memcmp(&stages[i], &pass, sizeof(pass))) {
                stages[i] = pass;
                ++result.removed;
            }
        }
        if (!entry.plan.uses_lighting && config.lighting.enable) {
            config.lighting.enable.Assign(0);
            result.unlit = true;
        }
        return result;
    }
};

// Retain only caller-owned copies of source bytes. A ring wrap or a new
// submission invalidates every result even when the guest address is reused.
template <std::size_t Capacity>
struct Upload {
    std::array<u8, Capacity> bytes{};
    u64 generation{}, tick{};
    u32 format{}, size{}, offset{};

    bool Matches(const u8* src, u32 length, u32 type, u64 epoch, u64 now) const {
        return length && length <= bytes.size() && size == length && format == type &&
               generation == epoch && tick == now && !std::memcmp(src, bytes.data(), length);
    }
    void Remember(const u8* src, u32 length, u32 type, u64 epoch, u64 now, u32 location) {
        size = 0;
        if (!length || length > bytes.size())
            return;
        std::memcpy(bytes.data(), src, length);
        size = length;
        format = type;
        generation = epoch;
        tick = now;
        offset = location;
    }
};

// Draw without the index buffer only if the original vertex sequence exactly
// equals the linear sequence after applying the Vulkan base-vertex bias.
inline bool Linear(const u8* src, bool wide, u32 count, u32 minimum, u32 maximum) {
    if (!count || count > 4096 || maximum < minimum || maximum - minimum != count - 1)
        return false;
    for (u32 i = 0; i < count; ++i) {
        const u32 index = wide ? src[2 * i] | (u32{src[2 * i + 1]} << 8) : src[i];
        if (index != minimum + i)
            return false;
    }
    return true;
}
} // namespace Vulkan::IOSDraw
