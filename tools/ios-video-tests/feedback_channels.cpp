// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <random>
#include "video_core/renderer_vulkan/ios_draw_reduction.h"
#include "video_core/renderer_vulkan/feedback_channels.h"
#include "video_core/renderer_vulkan/feedback_snapshot.h"

using Stage = Pica::TexturingRegs::TevStageConfig;
using Source = Stage::Source;
using Op = Stage::Operation;
using FB = Pica::FramebufferRegs;
using Vulkan::FeedbackReads;
using Vulkan::FeedbackCopy;
using History = Vulkan::FeedbackSnapshot;
using Rect = History::Rect;
using Color = std::array<float, 4>;

static void Directed() {
    Pica::RegsInternal r{};
    auto& t = r.texturing;
    auto& m = r.framebuffer.output_merger;
    auto& s = t.tev_stage5;
    s.color_source1.Assign(Source::Texture0);
    s.alpha_source1.Assign(Source::Texture1);
    assert(FeedbackReads(r, 0, 5) == 5 && FeedbackReads(r, 1, 5) == 0);
    m.alpha_test.enable.Assign(1);
    m.alpha_test.func.Assign(FB::CompareFunc::GreaterThan);
    assert(FeedbackReads(r, 1, 0) == 8);
    m.alpha_test.enable.Assign(0);
    m.alphablend_enable.Assign(1);
    m.alpha_blending.factor_dest_rgb.Assign(FB::BlendFactor::OneMinusSourceAlpha);
    assert(FeedbackReads(r, 1, 7) == 8);
    m.alpha_blending.blend_equation_rgb.Assign(FB::BlendEquation::Max);
    assert(FeedbackReads(r, 0, 7) == 15);
    m.alphablend_enable.Assign(0);
    s.color_op.Assign(Op::Dot3_RGBA);
    assert(FeedbackReads(r, 0, 8) == 7 && FeedbackReads(r, 1, 8) == 0);
    s.color_op.Assign(Op::Modulate);
    s.color_source2.Assign(Source::Constant);
    s.const_color = 0x00ff0033;
    assert(FeedbackReads(r, 0, 7) == 5);
    s.color_modifier2.Assign(Stage::ColorModifier::OneMinusSourceColor);
    assert(FeedbackReads(r, 0, 7) == 3);
    s.color_modifier1.Assign(Stage::ColorModifier::SourceAlpha);
    assert(FeedbackReads(r, 0, 7) == 8 && FeedbackReads(r, 0, 4) == 0);
    s = {};
    s.color_source1.Assign(Source::PreviousBuffer);
    s.alpha_source1.Assign(Source::PreviousBuffer);
    t.tev_stage0.color_source1.Assign(Source::Previous);
    t.tev_stage0.color_source3.Assign(Source::Texture0);
    t.tev_stage0.color_modifier1.Assign(Stage::ColorModifier::SourceGreen);
    t.tev_stage2.alpha_source1.Assign(Source::Texture2);
    t.tev_stage2.alpha_modifier1.Assign(Stage::AlphaModifier::SourceBlue);
    t.tev_combiner_buffer_input.update_mask_rgb.Assign(1);
    t.tev_combiner_buffer_input.update_mask_a.Assign(4);
    assert(FeedbackReads(r, 0, 15) == 2 && FeedbackReads(r, 2, 15) == 4);
    t.tev_combiner_buffer_input.update_mask_rgb.Assign(9); // stage 3 replaces stage 0
    assert(FeedbackReads(r, 0, 15) == 0);
    r.lighting.config0.enable_shadow.Assign(1);
    assert(FeedbackReads(r, 0, 15) == 15);
    r.lighting.disable.Assign(1);
    t.texture0.type.Assign(Pica::TexturingRegs::TextureConfig::Projection2D);
    assert(FeedbackReads(r, 0, 15) == 15);
    m.fragment_operation_mode.Assign(FB::FragmentOperationMode::Shadow);
    assert(FeedbackReads(r, 2, 15) == 15);
}

// Independent forward scalar evaluation. Overwrite all the omitted channels
// simultaneously, then compare the observable components after all six stages.
static Color Evaluate(const Pica::RegsInternal& r, std::array<Color, 16> data) {
    Color next = data[13];
    data[13] = {};
    data[15] = {};
    const auto& t = r.texturing;
    unsigned i = 0;
    for (const auto& s : t.GetTevStages()) {
        for (int c = 0; c < 4; ++c) {
            data[14][c] = ((s.const_color >> (8 * c)) & 255) / 255.f;
        }
        const Source rgb[]{s.color_source1, s.color_source2, s.color_source3};
        const Source a[]{s.alpha_source1, s.alpha_source2, s.alpha_source3};
        const Stage::ColorModifier cm[]{s.color_modifier1, s.color_modifier2, s.color_modifier3};
        const Stage::AlphaModifier am[]{s.alpha_modifier1, s.alpha_modifier2, s.alpha_modifier3};
        const auto val = [&](int c, int k) {
            const auto* source = c == 3 ? a : rgb;
            const auto which = i == 0 && source[k] == Source::Previous ? source[2] : source[k];
            const Color& v = data[static_cast<u32>(which)];
            const auto mod = c == 3 ? static_cast<u32>(am[k]) : static_cast<u32>(cm[k]);
            const int ac[]{3, 0, 1, 2};
            const int cc[]{c, 3, 0, -1, 1, -1, 2};
            const float x = v[c == 3 ? ac[mod / 2] : cc[mod / 2]];
            return mod % 2 ? 1.f - x : x;
        };
        const auto combine = [&](int c, Op op) {
            const float x = val(c, 0), y = val(c, 1), z = val(c, 2);
            switch (op) {
            case Op::Replace: return x;
            case Op::Modulate: return x * y;
            case Op::Add: return x + y;
            case Op::AddSigned: return x + y - .5f;
            case Op::Lerp: return x * z + y * (1 - z);
            case Op::Subtract: return x - y;
            case Op::MultiplyThenAdd: return x * y + z;
            case Op::AddThenMultiply: return std::min(x + y, 1.f) * z;
            default:
                float dot = 0;
                for (int j = 0; j < 3; ++j) {
                    dot += (2 * val(j, 0) - 1) * (2 * val(j, 1) - 1);
                }
                return dot;
            }
        };
        Color out{};
        for (int c = 0; c < 4; ++c) {
            const bool use_a = c == 3 && s.color_op != Op::Dot3_RGBA;
            float x = combine(use_a ? 3 : c % 3, use_a ? s.alpha_op.Value() : s.color_op.Value());
            x = std::round(std::clamp(x, 0.f, 1.f) * 255) / 255;
            out[c] = std::min(1.f, x * (c == 3 ? s.GetAlphaMultiplier() : s.GetColorMultiplier()));
        }
        data[15] = out;
        data[13] = next;
        if (t.tev_combiner_buffer_input.update_mask_rgb & (1u << i)) {
            std::copy_n(out.begin(), 3, next.begin());
        }
        if (t.tev_combiner_buffer_input.update_mask_a & (1u << i)) {
            next[3] = out[3];
        }
        ++i;
    }
    return data[15];
}

static void Programs() {
    std::mt19937 gen{186};
    Pica::RegsInternal r{};
    auto& t = r.texturing;
    constexpr unsigned sources[]{0, 1, 2, 3, 4, 5, 6, 13, 14, 15, 15, 15};
    constexpr unsigned mods[]{0, 1, 2, 3, 4, 5, 8, 9, 12, 13};
    constexpr unsigned alpha_ops[]{0, 1, 2, 3, 4, 5, 8, 9};
    for (int trial = 0; trial < 100000; ++trial) {
        for (auto* s : {&t.tev_stage0, &t.tev_stage1, &t.tev_stage2, &t.tev_stage3,
                        &t.tev_stage4, &t.tev_stage5}) {
            s->sources_raw = s->modifiers_raw = 0;
            for (int k = 0; k < 3; ++k) {
                s->sources_raw |= sources[gen() % 12] << (4 * k);
                s->sources_raw |= sources[gen() % 12] << (16 + 4 * k);
                s->modifiers_raw |= mods[gen() % 10] << (4 * k);
                s->modifiers_raw |= (gen() % 8) << (12 + 4 * k);
            }
            s->ops_raw = gen() % 10 | (alpha_ops[gen() % 8] << 16);
            s->scales_raw = gen();
            s->const_color = trial % 3 ? gen() : 0xff00ff00;
        }
        t.tev_combiner_buffer_input.update_mask_rgb.Assign(gen() % 16);
        t.tev_combiner_buffer_input.update_mask_a.Assign(gen() % 16);
        std::array<Color, 16> data{};
        for (auto& v : data) {
            for (auto& x : v) {
                x = (gen() % 256) / 255.f;
            }
        }
        const u32 visible = 1 + gen() % 15;
        const auto expected = Evaluate(r, data);
        // Check all four lanes against the independent forward evaluator.
        // Remove skipped stages and perturb the eliminated lighting inputs.
        Vulkan::IOSDraw::Stages raw{};
        const auto stages = t.GetTevStages();
        for (unsigned i = 0; i < 6; ++i) {
            const auto& s = stages[i];
            raw[i] = {s.sources_raw, s.modifiers_raw, s.ops_raw, s.scales_raw};
        }
        const auto plan = Vulkan::IOSDraw::Analyze(raw,
            t.tev_combiner_buffer_input.update_mask_rgb |
            (t.tev_combiner_buffer_input.update_mask_a << 4));
        auto reduced = r;
        auto& tex = reduced.texturing;
        unsigned i = 0;
        for (auto* s : {&tex.tev_stage0, &tex.tev_stage1, &tex.tev_stage2,
                        &tex.tev_stage3, &tex.tev_stage4, &tex.tev_stage5}) {
            if (plan.dead & (1u << i)) {
                *s = {};
                s->color_source1.Assign(Source::Previous);
                s->alpha_source1.Assign(Source::Previous);
            }
            ++i;
        }
        auto inputs = data;
        if (!plan.uses_lighting) inputs[1] = inputs[2] = {};
        assert(Evaluate(reduced, inputs) == expected);
        for (int unit = 0; unit < 3; ++unit) {
            const u32 mask = FeedbackReads(r, unit, visible);
            for (int c = 0; c < 4; ++c) {
                if (!(mask & (1u << c))) {
                    data[3 + unit][c] = 1 - data[3 + unit][c];
                }
            }
        }
        const auto actual = Evaluate(r, data);
        for (int c = 0; c < 4; ++c) {
            assert(!(visible & (1u << c)) || expected[c] == actual[c]);
        }
    }
}

static void DrawSequences(bool split) {
    constexpr u32 w = 24, h = 12;
    constexpr Rect full{0, h, w, 0};
    History history, control;
    u64 version = 1;
    std::array<std::array<u8, 4>, w * h> live{}, saved{};
    auto draw = [&](Rect rect, u32 writes) {
        for (u32 y = rect.bottom; y < rect.top; ++y) {
            for (u32 x = rect.left; x < rect.right; ++x) {
                for (u32 c = 0; c < 4; ++c) {
                    if (writes & (1u << c)) {
                        ++live[y * w + x][c];
                    }
                }
            }
        }
        ++version;
        history.AfterDraw(version - 1, version, rect, writes);
        control.AfterDraw(version - 1, version, rect);
    };
    u64 old_pixels = 0, new_pixels = 0, old_copies = 0, new_copies = 0;
    auto read = [&](u32 mask) {
        const Rect baseline = control.RefreshArea(version, full);
        assert(history.RefreshArea(version, full) == baseline);
        control.Copied(version);
        const auto plan = history.Request(version, full, mask, split);
        old_pixels += FeedbackCopy::Area(baseline);
        new_pixels += plan.Pixels();
        old_copies += FeedbackCopy::Area(baseline) != 0;
        new_copies += plan.count != 0;
        assert(new_pixels <= old_pixels && new_copies <= old_copies);
        assert(plan.count <= 3);
        std::array<bool, w * h> touched{};
        for (u32 n = 0; n < plan.count; ++n) {
            const auto rect = plan.regions[n];
            assert(rect.bottom < rect.top && rect.top <= h);
            assert(rect.left < rect.right && rect.right <= w);
            for (u32 y = rect.bottom; y < rect.top; ++y) {
                for (u32 x = rect.left; x < rect.right; ++x) {
                    assert(!touched[y * w + x]);
                    touched[y * w + x] = true;
                    saved[y * w + x] = live[y * w + x];
                }
            }
        }
        for (u32 i = 0; i < live.size(); ++i) {
            for (u32 c = 0; c < 4; ++c) {
                assert(!(mask & (1u << c)) || saved[i][c] == live[i][c]);
            }
        }
        return plan;
    };
    assert(read(8).regions[0] == full);
    const Rect left{0, h, 3, 0}, right{w - 3, h, w, 0};
    draw(left, 7);
    assert(!read(8).count);
    draw(right, 8);
    assert(read(7).regions[0] == left);
    assert(read(8).regions[0] == right);
    draw(full, 7);
    assert(!read(8).count);
    draw(left, 8);
    assert(read(8).regions[0] == left);
    assert(read(15).regions[0] == full); // outside this strip RGB still differs
    draw(left, 1);
    assert(!read(4).count);
    draw(full, 4);
    assert(read(4).regions[0] == full);
    assert(!read(1).count); // copy repaired the red channel too
    draw(left, 7);
    read(8);
    draw(right, 7);
    const auto strips = read(7);
    assert(strips.count == 2 && strips.Pixels() == 6 * h);
    draw({11, h, 13, 0}, 1);
    read(2);
    draw({0, 7, w, 5}, 2);
    const auto cross = read(3);
    assert(cross.count == 3 && cross.Pixels() == 2 * w + 2 * h - 4);
    std::mt19937 gen{88};
    for (int i = 0; i < 100000; ++i) {
        const u32 x = gen() % w, y = gen() % h;
        if (gen() % 43 == 0) {
            live.fill({1, 2, 3, 4});
            if (gen() & 1) {
                ++version; // unseen version change
            } else {
                history.Reset();
                control.Reset(); // e.g. upload, fill or a blend-only copy
            }
        } else {
            draw({x, u32(y + 1 + gen() % (h - y)), u32(x + 1 + gen() % (w - x)), y},
                 gen() % 16);
        }
        if (gen() & 1) {
            read(gen() % 16);
        }
    }
    read(15);
    history.AfterDraw(version, version + 1, {0, h + 1, w, 0}, 1);
    assert(history.Request(version + 1, full, 8).regions[0] == full);
    history.AfterDraw(version + 1, version + 3, full, 7);
    assert(!history.Tracking());
}

// Exercise both the live register analysis and the transfer planner.
// Charge the first snapshot and request a fully current image at the end.
static void Workload(const char* label, u32 writes, bool cross, u32 expected) {
    constexpr Rect full{0, 768, 1536, 0};
    Pica::RegsInternal r{};
    auto& stage = r.texturing.tev_stage5;
    stage.color_source1.Assign(Source::Texture0);
    stage.alpha_source1.Assign(Source::Texture0);
    if (cross) {
        stage.color_modifier1.Assign(Stage::ColorModifier::SourceAlpha);
        stage.alpha_modifier1.Assign(Stage::AlphaModifier::SourceRed);
    }
    History h;
    u32 copies = 0, control = 0;
    for (u64 v = 1; v <= 26; ++v) {
        if (v != 1) {
            h.AfterDraw(v - 1, v, full, writes);
        }
        control += h.RefreshArea(v, full) == full;
        const u32 reads = v == 26 ? 15 : FeedbackReads(r, 0, writes);
        copies += h.Request(v, full, reads).count != 0;
    }
    assert(control == 26 && expected == copies);
    std::printf("%s  control=%u actual=%u\n", label, control, copies);
}

int main() {
    Directed();
    Programs();
    DrawSequences(false);
    DrawSequences(true);
    Workload("RGB writes / alpha reads", 7, true, 2);
    Workload("alpha writes / red reads", 8, true, 2);
    Workload("RGB writes / RGB reads", 7, false, 26);
    Workload("RGBA writes / RGBA reads", 15, false, 26);
}
