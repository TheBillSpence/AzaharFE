// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version

#pragma once

#include <array>
#include "video_core/pica/regs_internal.h"
#include "video_core/shader/generator/tev_operand_count.h"

namespace Vulkan {

// Trace a *particular* framebuffer sampler back from the observable fragment
// outputs. Bit 0 = R, bit 1 = G, bit 2 = B, bit 3 = A. Unlike a shader key,
// this depends on the live color mask and constants of this draw.
inline u32 FeedbackReads(const Pica::RegsInternal& regs, u32 unit, u32 writes) {
    using Stage = Pica::TexturingRegs::TevStageConfig;
    using Op = Stage::Operation;
    using Source = Stage::Source;
    using FB = Pica::FramebufferRegs;
    using Factor = FB::BlendFactor;
    constexpr u32 rgb = 7, alpha = 8, all = 15;
    const auto& tex = regs.texturing;
    const auto& light = regs.lighting;
    const auto& merger = regs.framebuffer.output_merger;
    const auto& blend = merger.alpha_blending;

    // Lighting can mix components independently of the six combiner stages.
    if (unit >= 3 || merger.fragment_operation_mode != FB::FragmentOperationMode::Default ||
        tex.fog_mode == Pica::TexturingRegs::FogMode::Gas ||
        (unit == 0 && tex.texture0.type != Pica::TexturingRegs::TextureConfig::Texture2D) ||
        (!light.disable &&
         ((light.config0.bump_mode != Pica::LightingRegs::LightingBumpMode::None &&
           light.config0.bump_selector == unit) ||
          (light.config0.enable_shadow && light.config0.shadow_selector == unit)))) {
        return all;
    }

    std::array<u32, 6> needed{};
    needed.back() = writes & all;
    if (merger.alpha_test.enable && merger.alpha_test.func != FB::CompareFunc::Always) {
        needed.back() |= alpha; // discard also controls depth and stencil
    }
    if (merger.alphablend_enable) {
        // A blend may use the same copy view as the guest sampler.
        if (blend.blend_equation_rgb >= FB::BlendEquation::Min ||
            blend.blend_equation_a >= FB::BlendEquation::Min) {
            return all;
        }
        const auto uses_alpha = [](Factor factor) {
            return factor == Factor::SourceAlpha || factor == Factor::OneMinusSourceAlpha ||
                   factor >= Factor::SourceAlphaSaturate;
        };
        if ((writes & rgb) && (uses_alpha(blend.factor_source_rgb) ||
                               uses_alpha(blend.factor_dest_rgb))) {
            needed.back() |= alpha;
        }
    }

    const auto stages = tex.GetTevStages();
    const auto& updates = tex.tev_combiner_buffer_input;
    const auto target = static_cast<Source>(static_cast<u32>(Source::Texture0) + unit);
    u32 reads = 0;
    for (int i = 5; i >= 0; --i) {
        if (!needed[i]) {
            continue;
        }
        const auto& stage = stages[i];
        const auto route = [&](Source source, u32 mask) {
            if (source == target) {
                reads |= mask;
            } else if (source == Source::Previous && i > 0) {
                needed[i - 1] |= mask;
            } else if (source == Source::PreviousBuffer) {
                // The next buffer becomes visible two stages after a write.
                // Find the most recent writer independently for RGB and A.
                for (int j = i - 2; j >= 0 && mask; --j) {
                    const u32 saved = (updates.TevStageUpdatesCombinerBufferColor(j) ? rgb : 0) |
                                      (updates.TevStageUpdatesCombinerBufferAlpha(j) ? alpha : 0);
                    needed[j] |= mask & saved;
                    mask &= ~saved;
                }
            }
        };

        const auto trace = [&](bool is_alpha, Op op, u32 lanes) {
            if (!lanes) {
                return;
            }
            if (op > Op::AddThenMultiply ||
                (is_alpha && (op == Op::Dot3_RGB || op == Op::Dot3_RGBA))) {
                reads = all;
                return;
            }
            const u32 sources = stage.sources_raw >> (is_alpha ? 16 : 0);
            const u32 mods = stage.modifiers_raw >> (is_alpha ? 12 : 0);
            const u32 count = Pica::Shader::Generator::TevOperandCount(op);
            std::array<Source, 3> inputs{};
            std::array<u32, 3> masks{};
            u32 zero = 0;
            for (u32 k = 0; k < count; ++k) {
                auto src = static_cast<Source>((sources >> (4 * k)) & 15);
                if (i == 0 && src == Source::Previous) {
                    src = static_cast<Source>((sources >> 8) & 15);
                }
                inputs[k] = src;
                const u32 mod = (mods >> (4 * k)) & (is_alpha ? 7 : 15);
                // SourceColor is component-wise. Other modifiers broadcast a
                // single channel, with bit zero selecting its complement.
                constexpr u32 color_masks[] = {0, alpha, 1, 0, 2, 0, 4, 0};
                constexpr u32 alpha_masks[] = {alpha, 1, 2, 4};
                const u32 m = is_alpha ? alpha_masks[mod / 2] : color_masks[mod / 2];
                if (!m && mod >= 2) {
                    reads = all;
                    return;
                }
                masks[k] = m ? m : lanes;
                if (op == Op::Modulate && src == Source::Constant) {
                    // Only suppress a direct normalized texture operand. Do
                    // not assume arbitrary earlier arithmetic is finite.
                    const u32 c = stage.const_color ^ ((mod & 1) ? 0xffffffffu : 0u);
                    u32 zeros = 0;
                    for (u32 channel = 0; channel < 4; ++channel) {
                        if (((c >> (8 * channel)) & 255) == 0) {
                            zeros |= 1u << channel;
                        }
                    }
                    zero |= m ? ((zeros & m) ? lanes : 0) : zeros;
                }
            }
            for (u32 k = 0; k < count; ++k) {
                if (inputs[k] == target && zero) {
                    const bool broadcast = is_alpha || ((mods >> (4 * k)) & 14);
                    if (!(lanes & ~zero)) {
                        continue;
                    }
                    if (!broadcast) {
                        masks[k] &= ~zero;
                    }
                }
                route(inputs[k], masks[k]);
            }
        };
        const auto color = stage.color_op.Value();
        const bool dot_alpha = color == Op::Dot3_RGBA;
        const bool dot = color == Op::Dot3_RGB || dot_alpha;
        const u32 lanes = needed[i] & (dot_alpha ? all : rgb);
        trace(false, color, dot && lanes ? rgb : lanes);
        if (!dot_alpha) {
            trace(true, stage.alpha_op.Value(), needed[i] & alpha);
        }
    }
    return reads;
}

} // namespace Vulkan
