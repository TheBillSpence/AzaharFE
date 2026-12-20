// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cmath>
#include <random>
#include "video_core/renderer_vulkan/ios_draw_reduction.h"
#include "video_core/renderer_vulkan/ios_fragment_programs.h"
#include "video_core/shader/generator/pica_fs_config.h"

using namespace Pica;
using Stage = TexturingRegs::TevStageConfig;
using Source = Stage::Source;
using Operation = Stage::Operation;
using Shader::FSConfig;

// Independent counts for every four-bit opcode, including the diagnostic
// fallback.
constexpr std::array<unsigned, 16> counts{1, 2, 2, 2, 3, 2, 2, 2, 3, 3, 3, 3, 3, 3, 3, 3};

static u32 CheckStage(const Stage& before, const Stage& after, unsigned index) {
    assert(before.ops_raw == after.ops_raw && before.scales_raw == after.scales_raw);
    u32 mask = 0;
    auto check = [&](Source source, Source actual, Source third, Source actual_third, auto modifier,
                     auto actual_modifier) {
        assert(source == actual && modifier == actual_modifier);
        if (index == 0 && source == Source::Previous) {
            assert(third == actual_third);
            source = third;
        }
        if (source >= Source::Texture0 && source <= Source::Texture3)
            mask |= 1u << (static_cast<u32>(source) - static_cast<u32>(Source::Texture0));
    };
    const auto rgb = counts[static_cast<u32>(before.color_op.Value())];
    const auto alpha = before.color_op == Operation::Dot3_RGBA
                           ? 0u
                           : counts[static_cast<u32>(before.alpha_op.Value())];
    check(before.color_source1, after.color_source1, before.color_source3, after.color_source3,
          before.color_modifier1.Value(), after.color_modifier1.Value());
    if (rgb >= 2)
        check(before.color_source2, after.color_source2, before.color_source3, after.color_source3,
              before.color_modifier2.Value(), after.color_modifier2.Value());
    if (rgb == 3)
        check(before.color_source3, after.color_source3, before.color_source3, after.color_source3,
              before.color_modifier3.Value(), after.color_modifier3.Value());
    if (alpha >= 1)
        check(before.alpha_source1, after.alpha_source1, before.alpha_source3, after.alpha_source3,
              before.alpha_modifier1.Value(), after.alpha_modifier1.Value());
    if (alpha >= 2)
        check(before.alpha_source2, after.alpha_source2, before.alpha_source3, after.alpha_source3,
              before.alpha_modifier2.Value(), after.alpha_modifier2.Value());
    if (alpha == 3)
        check(before.alpha_source3, after.alpha_source3, before.alpha_source3, after.alpha_source3,
              before.alpha_modifier3.Value(), after.alpha_modifier3.Value());
    return mask;
}

static void TestDrawPaths() {
    using namespace Vulkan::IOSDraw;
    RegsInternal r{};
    auto& test = r.framebuffer.output_merger.alpha_test;
    auto& stage = r.texturing.tev_stage5;
    stage.alpha_source1.Assign(Source::Constant);
    test.enable.Assign(1);
    for (u32 i = 0; i < 8; ++i) {
        test.func.Assign(static_cast<Compare>(i));
        for (u32 ref = 0; ref < 256; ++ref) {
            test.ref.Assign(ref);
            for (u32 alpha = 0; alpha < 256; ++alpha) {
                stage.const_a.Assign(alpha);
                const bool pass[] = {false, true, alpha == ref, alpha != ref, alpha < ref,
                                     alpha <= ref, alpha > ref, alpha >= ref};
                const auto decision = AlphaTest(r);
                assert(decision == test.func.Value() ||
                       decision == (pass[i] ? Compare::Always : Compare::Never));
            }
        }
    }
    test.func.Assign(Compare::GreaterThan);
    test.ref.Assign(64);
    stage.const_a.Assign(255);
    assert(AlphaTest(r) == Compare::Always);
    stage.color_op.Assign(Operation::Dot3_RGBA);
    assert(AlphaTest(r) == Compare::GreaterThan);
    stage.color_op.Assign(Operation::Replace);
    stage.alpha_source1.Assign(Source::Texture0);
    assert(AlphaTest(r) == Compare::GreaterThan);
    test.enable.Assign(0);
    r.texturing.tev_stage1.color_source1.Assign(Source::Texture2);
    r.texturing.tev_stage2.color_source1.Assign(Source::PrimaryFragmentColor);
    FSConfig config{r};
    auto original = config;
    Materials materials;
    auto result = materials.Apply(config);
    assert(result.removed == 5 && result.unlit && !result.cached);
    assert(original.PrepareVulkanTextures() & 4);
    assert(config.PrepareVulkanTextures() == 1);
    auto again = FSConfig{r};
    assert(materials.Apply(again).cached);
    r.texturing.tev_stage5.color_source1.Assign(Source::PreviousBuffer);
    r.texturing.tev_combiner_buffer_input.update_mask_rgb.Assign(4);
    auto lit = FSConfig{r};
    auto changed = materials.Apply(lit);
    assert(!changed.cached && !changed.unlit && lit.lighting.enable);

    const u8 sequence[] = {0, 253, 254, 255, 0};
    assert(Linear(sequence + 1, false, 3, 253, 255));
    assert(!Linear(sequence + 1, false, 3, 252, 255));
    const u8 wide[] = {0, 255, 0, 0, 1, 1, 1};
    assert(Linear(wide + 1, true, 3, 255, 257));
    assert(!Linear(wide + 1, true, 3, 0, 2));
    u8 mesh[] = {1, 2, 3, 3, 2, 4};
    assert(!Linear(mesh, false, 6, 1, 6));
    Upload<6> saved;
    saved.Remember(mesh, 6, 2, 12, 34, 5678);
    assert(saved.Matches(mesh, 6, 2, 12, 34) && saved.offset == 5678);
    assert(!saved.Matches(mesh, 5, 2, 12, 34));
    assert(!saved.Matches(mesh, 6, 3, 12, 34));
    assert(!saved.Matches(mesh, 6, 2, 13, 34));
    assert(!saved.Matches(mesh, 6, 2, 12, 35));
    for (auto& index : mesh) {
        index ^= 1;
        assert(!saved.Matches(mesh, 6, 2, 12, 34));
        index ^= 1;
    }
    saved.Remember(wide, 7, 2, 12, 34, 1234);
    assert(!saved.Matches(wide, 7, 2, 12, 34));
}

int main() {
    TestDrawPaths();
    RegsInternal regs{};
    regs.lighting.disable.Assign(1);
    const FSConfig base{regs};
    std::mt19937 rng{76};
    for (unsigned trial = 0; trial < 20000; ++trial) {
        auto config = base;
        for (auto& stage : config.texture.tev_stages) {
            stage.sources_raw = rng();
            stage.modifiers_raw = rng();
            stage.ops_raw = rng();
            stage.scales_raw = rng();
        }
        const auto original = config;
        const u32 mask = config.PrepareVulkanTextures();
        u32 expected = 0;
        for (unsigned i = 0; i < config.texture.tev_stages.size(); ++i) {
            expected |= CheckStage(original.texture.tev_stages[i], config.texture.tev_stages[i], i);
        }
        assert(mask == expected);
        auto second = config;
        assert(second.PrepareVulkanTextures() == mask && second == config);
    }

    auto config = base;
    config.texture.tev_stages[0].sources_raw = 0x050F040F;
    assert(config.PrepareVulkanTextures() == 6); // stage zero Previous reads operand three
    config = base;
    config.texture.tev_stages[1].sources_raw = 0x050F040F;
    config.framebuffer.scissor_test_mode.Assign(RasterizerRegs::ScissorMode::Include);
    auto canonical = base;
    canonical.texture.tev_stages[1].sources_raw = 0x000F000F;
    assert(config.PrepareVulkanTextures() == 0 && config == canonical);
    config.framebuffer.scissor_test_mode.Assign(RasterizerRegs::ScissorMode::Exclude);
    assert(config.PrepareVulkanTextures() == 0 && config != canonical);

    config = base;
    config.lighting.enable.Assign(1);
    config.lighting.bump_mode.Assign(LightingRegs::LightingBumpMode::TangentMap);
    config.lighting.bump_selector.Assign(1);
    config.lighting.enable_shadow.Assign(1);
    config.lighting.shadow_selector.Assign(2);
    assert(config.PrepareVulkanTextures() == 6);
    config.texture.texture0_type.Assign(TexturingRegs::TextureConfig::ShadowCube);
    assert(config.PrepareVulkanTextures() == 7);

    config = base;
    config.framebuffer.alphablend_enable.Assign(1);
    config.framebuffer.requested_rgb_blend.eq = FramebufferRegs::BlendEquation::Subtract;
    config.framebuffer.requested_alpha_blend.eq = FramebufferRegs::BlendEquation::Min;
    config.framebuffer.requested_alpha_blend.dst_factor = FramebufferRegs::BlendFactor::DestColor;
    assert(config.PrepareVulkanTextures() == 0);
    assert(config.framebuffer.requested_rgb_blend.eq == FramebufferRegs::BlendEquation::Add);
    assert(config.framebuffer.requested_alpha_blend.NeedsDestinationColor());

    Vulkan::FragmentPrograms programs;
    programs.Link(10, 101);
    programs.Link(10, 102);
    programs.Link(10, 10);
    programs.Link(20, 201);
    assert(programs.Resolve(10) == 101 && programs.Resolve(101) == 101);
    assert(programs.Resolve(102) == 101 && programs.Resolve(20) == 201);
    assert(programs.Resolve(999) == 999);
    programs.Clear();
    programs.Link(10, 10);
    programs.Link(10, 101);
    assert(programs.Resolve(10) == programs.Resolve(101));
    assert(programs.Resolve(102) == 102);

    // Verify bit equality with the second SPIR-V byteround on all byte values and
    // scales.
    for (int value = 0; value <= 255; ++value) {
        for (float scale : {1.f, 2.f, 4.f}) {
            const float result = std::min(1.f, value * (1.f / 255.f) * scale);
            const float rounded = std::round(result * 255.f) * (1.f / 255.f);
            assert(std::bit_cast<u32>(result) == std::bit_cast<u32>(rounded));
        }
    }
}
