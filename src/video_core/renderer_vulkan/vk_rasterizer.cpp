// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include "common/alignment.h"
#include "common/literals.h"
#include "common/logging/log.h"
#include "common/math_util.h"
#include "common/microprofile.h"
#include "common/settings.h"
#if defined(IOS) && defined(HAVE_LIBRETRO)
#include <string>
#include <tuple>
#include "citra_libretro/environment.h"
#include "video_core/renderer_vulkan/feedback_channels.h"
#endif
#include "core/core.h"
#include "core/loader/loader.h"
#include "core/memory.h"
#include "video_core/pica/pica_core.h"
#include "video_core/renderer_vulkan/pica_to_vk.h"
#include "video_core/renderer_vulkan/renderer_vulkan.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_rewindbox_perf.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/shader/generator/pica_fs_config.h"
#include "video_core/texture/texture_decode.h"
#ifdef IOS
#include "video_core/renderer_vulkan/ios_gpu_health.h"
#include "video_core/renderer_vulkan/ios_uniform_upload.h"
#endif

namespace Vulkan {

namespace {

MICROPROFILE_DEFINE(Vulkan_VS, "Vulkan", "Vertex Shader Setup", MP_RGB(192, 128, 128));
MICROPROFILE_DEFINE(Vulkan_GS, "Vulkan", "Geometry Shader Setup", MP_RGB(128, 192, 128));
MICROPROFILE_DEFINE(Vulkan_Drawing, "Vulkan", "Drawing", MP_RGB(128, 128, 192));

using TriangleTopology = Pica::PipelineRegs::TriangleTopology;
using VideoCore::SurfaceType;

using namespace Common::Literals;
using namespace Pica::Shader::Generator;

constexpr u64 STREAM_BUFFER_SIZE = 64_MiB;
constexpr u64 UNIFORM_BUFFER_SIZE = 8_MiB;
constexpr u64 TEXTURE_BUFFER_SIZE = 2_MiB;

constexpr vk::BufferUsageFlags BUFFER_USAGE =
    vk::BufferUsageFlagBits::eVertexBuffer | vk::BufferUsageFlagBits::eIndexBuffer;

struct DrawParams {
    u32 vertex_count;
    s32 vertex_offset;
    u32 binding_count;
    std::array<u32, 16> bindings;
    bool is_indexed;
};

[[nodiscard]] u64 TextureBufferSize(const Instance& instance) {
    // Use the smallest texel size from the texel views
    // which corresponds to eR32G32Sfloat
    const u64 max_size = instance.MaxTexelBufferElements() * 8;
    return std::min(max_size, TEXTURE_BUFFER_SIZE);
}

/// RewindBox: the fragment colour is the (8-bit rounded) primary colour: the first TEV stage
/// replaces with it, the others pass the previous result through (FragmentModule::WriteTevStage).
bool TevReplacesWithPrimary(const Pica::TexturingRegs& texturing) {
    using Stage = Pica::TexturingRegs::TevStageConfig;
    const auto stages = texturing.GetTevStages();
    const auto replaces_with = [](const Stage& stage, Stage::Source source) {
        return stage.color_op == Stage::Operation::Replace &&
               stage.alpha_op == Stage::Operation::Replace && stage.color_source1 == source &&
               stage.alpha_source1 == source &&
               stage.color_modifier1 == Stage::ColorModifier::SourceColor &&
               stage.alpha_modifier1 == Stage::AlphaModifier::SourceAlpha &&
               stage.GetColorMultiplier() == 1 && stage.GetAlphaMultiplier() == 1;
    };
    if (!replaces_with(stages[0], Stage::Source::PrimaryColor)) {
        return false;
    }
    for (std::size_t i = 1; i < stages.size(); ++i) {
        if (!replaces_with(stages[i], Stage::Source::Previous)) {
            return false;
        }
    }
    return true;
}

} // Anonymous namespace

RasterizerVulkan::RasterizerVulkan(Memory::MemorySystem& memory, Pica::PicaCore& pica,
                                   VideoCore::CustomTexManager& custom_tex_manager,
                                   VideoCore::RendererBase& renderer,
                                   Frontend::EmuWindow& emu_window, const Instance& instance,
                                   Scheduler& scheduler, RenderManager& renderpass_cache,
                                   DescriptorUpdateQueue& update_queue_, u32 image_count)
    : RasterizerAccelerated{memory, pica}, instance{instance}, scheduler{scheduler},
      renderpass_cache{renderpass_cache}, update_queue{update_queue_},
      pipeline_cache{instance, scheduler, renderpass_cache, update_queue},
      runtime{instance, scheduler, renderpass_cache, update_queue, image_count},
      res_cache{memory, custom_tex_manager, runtime, regs, renderer},
      stream_buffer{instance, scheduler, BUFFER_USAGE, STREAM_BUFFER_SIZE},
      uniform_buffer{instance, scheduler, vk::BufferUsageFlagBits::eUniformBuffer,
                     UNIFORM_BUFFER_SIZE},
      texture_buffer{instance, scheduler, vk::BufferUsageFlagBits::eUniformTexelBuffer,
                     TextureBufferSize(instance)},
      texture_lf_buffer{instance, scheduler, vk::BufferUsageFlagBits::eUniformTexelBuffer,
                        TextureBufferSize(instance)},
      async_shaders{Settings::values.async_shader_compilation.GetValue()} {

#if defined(IOS) && defined(HAVE_LIBRETRO)
    runtime.reuse_transfers = LibRetro::FetchVariable("AzaharFrameReuse", "off") == "on";
    channel_reuse = instance.GetVendorID() == 0x106B &&
                    LibRetro::FetchVariable("AzaharChannelReuse", "off") == "on";
    LOG_INFO(Render_Vulkan, "Framebuffer channel reuse enabled={}", channel_reuse);
    // Opt in via the existing split presentation setting.
    async_frame_dispatch =
        LibRetro::FetchVariable("AzaharPresentation", "metal_sync") == "metal_split";
    LOG_INFO(Render_Vulkan, "Frame-end asynchronous dispatch: {}", async_frame_dispatch);
#endif
    vertex_buffers.fill(stream_buffer.Handle());

    // Query uniform buffer alignment.
    uniform_buffer_alignment = instance.UniformMinAlignment();
    uniform_size_aligned_vs_pica =
        Common::AlignUp<u32>(sizeof(VSPicaUniformData), uniform_buffer_alignment);
    uniform_size_aligned_vs = Common::AlignUp<u32>(sizeof(VSUniformData), uniform_buffer_alignment);
    uniform_size_aligned_fs = Common::AlignUp<u32>(sizeof(FSUniformData), uniform_buffer_alignment);

    // Define vertex layout for software shaders
    MakeSoftwareVertexLayout();
    pipeline_info.state.vertex_layout = software_layout;

    const vk::Device device = instance.GetDevice();
    texture_lf_view = device.createBufferViewUnique({
        .buffer = texture_lf_buffer.Handle(),
        .format = vk::Format::eR32G32Sfloat,
        .offset = 0,
        .range = VK_WHOLE_SIZE,
    });
    texture_rg_view = device.createBufferViewUnique({
        .buffer = texture_buffer.Handle(),
        .format = vk::Format::eR32G32Sfloat,
        .offset = 0,
        .range = VK_WHOLE_SIZE,
    });
    texture_rgba_view = device.createBufferViewUnique({
        .buffer = texture_buffer.Handle(),
        .format = vk::Format::eR32G32B32A32Sfloat,
        .offset = 0,
        .range = VK_WHOLE_SIZE,
    });

    scheduler.RegisterOnSubmit([&renderpass_cache] { renderpass_cache.EndRendering(); });

    // Prepare the static buffer descriptor set.
    const auto buffer_set = pipeline_cache.Acquire(DescriptorHeapType::Buffer);
    update_queue.AddBuffer(buffer_set, 0, uniform_buffer.Handle(), 0, sizeof(VSPicaUniformData));
    update_queue.AddBuffer(buffer_set, 1, uniform_buffer.Handle(), 0, sizeof(VSUniformData));
    update_queue.AddBuffer(buffer_set, 2, uniform_buffer.Handle(), 0, sizeof(FSUniformData));
    update_queue.AddTexelBuffer(buffer_set, 3, *texture_lf_view);
    update_queue.AddTexelBuffer(buffer_set, 4, *texture_rg_view);
    update_queue.AddTexelBuffer(buffer_set, 5, *texture_rgba_view);

    const auto texture_set = pipeline_cache.Acquire(DescriptorHeapType::Texture);
    Surface& null_surface = res_cache.GetSurface(VideoCore::NULL_SURFACE_ID);
    Sampler& null_sampler = res_cache.GetSampler(VideoCore::NULL_SAMPLER_ID);

    const vk::ImageView null_surface_view =
        instance.IsNullDescriptorSupported() ? vk::ImageView{} : null_surface.ImageView();
    const vk::ImageView null_surface_storage_view =
        instance.IsNullDescriptorSupported() ? vk::ImageView{} : null_surface.StorageView();

    // Prepare texture and utility descriptor sets.
    for (u32 i = 0; i < 4; i++) {
        update_queue.AddImageSampler(texture_set, i, 0, null_surface_view, null_sampler.Handle());
    }

    const auto utility_set = pipeline_cache.Acquire(DescriptorHeapType::Utility);
    update_queue.AddStorageImage(utility_set, 0, null_surface_storage_view);
    update_queue.AddImageSampler(utility_set, 1, 0, null_surface_view, null_sampler.Handle());
    update_queue.Flush();
}

RasterizerVulkan::~RasterizerVulkan() = default;

void RasterizerVulkan::TickFrame() {
    frame_counter++;
#if defined(IOS) && defined(HAVE_LIBRETRO)
    ++runtime.transfer_frame;
#endif
    if (async_frame_dispatch && !Settings::values.custom_textures.GetValue()) {
        // Submit in order; completion ticks guard cache retirement, and
        // queue/submission limits still provide bounded backpressure.
        scheduler.DispatchWork();
    } else {
        const u64 wait_start = RewindBoxPerf::NowNs();
        scheduler.WaitWorker();
        RewindBoxPerf::counters.worker_ns += RewindBoxPerf::NowNs() - wait_start;
    }
    res_cache.TickFrame();
    runtime.CollectRetired();
}

#if defined(IOS) && defined(HAVE_LIBRETRO)
void RasterizerVulkan::ConfigureDrawPaths(u64 program_id) {
    // Confirm the ID again against the loaded title. Only activate paths
    // selected by this session, never during low-memory recovery.
    draw_paths = 0;
    if (const auto* game = LibRetro::IOSGame::Find(program_id);
        game && LibRetro::FetchVariable("AzaharDrawPaths", "0") == std::to_string(game->paths)) {
        draw_paths = game->paths;
    }
    runtime.fold_partial = (draw_paths & LibRetro::IOSGame::StreamFeedback) != 0;
    fixed_upload.size = 0;
    for (auto& entry : index_uploads)
        entry.size = 0;
}
#endif

void RasterizerVulkan::LoadDefaultDiskResources(
    const std::atomic_bool& stop_loading, const VideoCore::DiskResourceLoadCallback& callback) {

    u64 program_id;
    if (Core::System::GetInstance().GetAppLoader().ReadProgramId(program_id) !=
        Loader::ResultStatus::Success) {
        program_id = 0;
    }

#if defined(IOS) && defined(HAVE_LIBRETRO)
    ConfigureDrawPaths(program_id);
#endif
    if (callback) {
        callback(VideoCore::LoadCallbackStage::Prepare, 0, 0, "");
    }

    pipeline_cache.SetAccurateMul(accurate_mul);
    bool cache_crashed = pipeline_cache.LoadCacheCrashed(program_id);
#if defined(IOS) && defined(HAVE_LIBRETRO)
    if (cache_crashed && pipeline_cache.RebuildInterruptedCache(program_id)) {
        cache_crashed = false;
    }
#endif
    if (cache_crashed) {
        LOG_WARNING(Render_Vulkan,
                    "Last load of the shader cache of title_id={:016X} crashed, not loading it",
                    program_id);
#if defined(IOS) && defined(HAVE_LIBRETRO)
        // An interrupted warmup must still leave a usable runtime cache manager.
        pipeline_cache.SetProgramID(program_id);
        pipeline_cache.LoadCache(true, callback);
#endif
    } else {
        pipeline_cache.SetProgramID(program_id);
        pipeline_cache.LoadCache(stop_loading, callback);
    }

    if (callback) {
        callback(VideoCore::LoadCallbackStage::Complete, 0, 0, "");
    }
}

void RasterizerVulkan::SyncDrawState() {
    SyncDrawUniforms();

    // SyncCullMode();
    pipeline_info.state.rasterization.cull_mode.Assign(regs.rasterizer.cull_mode);
    // If the framebuffer is flipped, request to also flip vulkan viewport
    const bool is_flipped = regs.framebuffer.framebuffer.IsFlipped();
    pipeline_info.state.rasterization.flip_viewport.Assign(is_flipped);
    // SyncBlendEnabled();
    pipeline_info.state.blending.blend_enable = regs.framebuffer.output_merger.alphablend_enable;
    // SyncBlendFuncs();
    pipeline_info.state.blending.color_blend_eq.Assign(
        regs.framebuffer.output_merger.alpha_blending.blend_equation_rgb);
    pipeline_info.state.blending.alpha_blend_eq.Assign(
        regs.framebuffer.output_merger.alpha_blending.blend_equation_a);
    pipeline_info.state.blending.src_color_blend_factor.Assign(
        regs.framebuffer.output_merger.alpha_blending.factor_source_rgb);
    pipeline_info.state.blending.dst_color_blend_factor.Assign(
        regs.framebuffer.output_merger.alpha_blending.factor_dest_rgb);
    pipeline_info.state.blending.src_alpha_blend_factor.Assign(
        regs.framebuffer.output_merger.alpha_blending.factor_source_a);
    pipeline_info.state.blending.dst_alpha_blend_factor.Assign(
        regs.framebuffer.output_merger.alpha_blending.factor_dest_a);
    // SyncBlendColor();
    const auto blend_color = PicaToVK::ColorRGBA8(regs.framebuffer.output_merger.blend_const.raw);
    if (fs_data.blend_color != blend_color) {
        fs_data.blend_color = blend_color;
        fs_data_dirty = true;
    }
    pipeline_info.dynamic_info.blend_color = regs.framebuffer.output_merger.blend_const.raw;
    // SyncLogicOp();
    // SyncColorWriteMask();
    pipeline_info.state.blending.logic_op = regs.framebuffer.output_merger.logic_op;

    const u32 color_mask = regs.framebuffer.framebuffer.allow_color_write != 0
                               ? (regs.framebuffer.output_merger.depth_color_mask >> 8) & 0xF
                               : 0;
    pipeline_info.state.blending.color_write_mask = color_mask;

    bool rgb_blend_emulation = false;
    bool alpha_blend_emulation = false;
    pipeline_cache.QueryBlendEmulation(regs, rgb_blend_emulation, alpha_blend_emulation,
                                       blend_destination_required);
    pipeline_info.state.blending.rgb_blend_emulation.Assign(rgb_blend_emulation);
    pipeline_info.state.blending.alpha_blend_emulation.Assign(alpha_blend_emulation);

    // SyncStencilTest();
    const auto& stencil_test = regs.framebuffer.output_merger.stencil_test;
    const bool test_enable = stencil_test.enable && regs.framebuffer.framebuffer.depth_format ==
                                                        Pica::FramebufferRegs::DepthFormat::D24S8;

    pipeline_info.state.depth_stencil.stencil_test_enable.Assign(test_enable);
    pipeline_info.state.depth_stencil.stencil_fail_op.Assign(stencil_test.action_stencil_fail);
    pipeline_info.state.depth_stencil.stencil_pass_op.Assign(stencil_test.action_depth_pass);
    pipeline_info.state.depth_stencil.stencil_depth_fail_op.Assign(stencil_test.action_depth_fail);
    pipeline_info.state.depth_stencil.stencil_compare_op.Assign(stencil_test.func);
    pipeline_info.dynamic_info.stencil_reference = stencil_test.reference_value;
    pipeline_info.dynamic_info.stencil_compare_mask = stencil_test.input_mask;
    // SyncStencilWriteMask();
    pipeline_info.dynamic_info.stencil_write_mask =
        (regs.framebuffer.framebuffer.allow_depth_stencil_write != 0)
            ? static_cast<u32>(regs.framebuffer.output_merger.stencil_test.write_mask)
            : 0;
    // SyncDepthTest();
    const bool test_enabled = regs.framebuffer.output_merger.depth_test_enable == 1 ||
                              regs.framebuffer.output_merger.depth_write_enable == 1;
    const auto compare_op = regs.framebuffer.output_merger.depth_test_enable == 1
                                ? regs.framebuffer.output_merger.depth_test_func.Value()
                                : Pica::FramebufferRegs::CompareFunc::Always;

    pipeline_info.state.depth_stencil.depth_test_enable.Assign(test_enabled);
    pipeline_info.state.depth_stencil.depth_compare_op.Assign(compare_op);
    // SyncDepthWriteMask();
    const bool write_enable = (regs.framebuffer.framebuffer.allow_depth_stencil_write != 0 &&
                               regs.framebuffer.output_merger.depth_write_enable);
    pipeline_info.state.depth_stencil.depth_write_enable.Assign(write_enable);
}

void RasterizerVulkan::SetupVertexArray() {
    const auto [vs_input_index_min, vs_input_index_max, vs_input_size] = vertex_info;
    auto [array_ptr, array_offset, invalidate] = stream_buffer.Map(vs_input_size, 16);

    /**
     * The Nintendo 3DS has 12 attribute loaders which are used to tell the GPU
     * how to interpret vertex data. The program firsts sets GPUREG_ATTR_BUF_BASE to the base
     * address containing the vertex array data. The data for each attribute loader (i) can be found
     * by adding GPUREG_ATTR_BUFi_OFFSET to the base address. Attribute loaders can be thought
     * as something analogous to Vulkan bindings. The user can store attributes in separate loaders
     * or interleave them in the same loader.
     **/
    const auto& vertex_attributes = regs.pipeline.vertex_attributes;
    const PAddr base_address = vertex_attributes.GetPhysicalBaseAddress(); // GPUREG_ATTR_BUF_BASE
    const u32 stride_alignment = instance.GetMinVertexStrideAlignment();

    VertexLayout& layout = pipeline_info.state.vertex_layout;
    layout.bindings = {};
    layout.binding_count = 0;
    layout.attribute_count = 16;
    enable_attributes.fill(false);

    bool reuse_fixed = false;
#if defined(IOS) && defined(HAVE_LIBRETRO)
    reuse_fixed = (draw_paths & LibRetro::IOSGame::FixedReuse) != 0;
#endif
    u32 buffer_offset = 0;
    for (const auto& loader : vertex_attributes.attribute_loaders) {
        if (loader.component_count == 0 || loader.byte_count == 0) {
            continue;
        }

        // Analyze the attribute loader by checking which attributes it provides
        u32 offset = 0;
        for (u32 comp = 0; comp < loader.component_count && comp < 12; comp++) {
            const u32 attribute_index = loader.GetComponent(comp);
            if (attribute_index >= 12) {
                // Attribute ids 12, to 15 signify 4, 8, 12 and 16-byte paddings respectively.
                offset = Common::AlignUp(offset, 4);
                offset += (attribute_index - 11) * 4;
                continue;
            }

            const u32 size = vertex_attributes.GetNumElements(attribute_index);
            if (size == 0) {
                continue;
            }

            offset =
                Common::AlignUp(offset, vertex_attributes.GetElementSizeInBytes(attribute_index));

            const u32 input_reg = regs.vs.GetRegisterForAttribute(attribute_index);
            const auto format = vertex_attributes.GetFormat(attribute_index);
#if defined(IOS) && defined(HAVE_LIBRETRO)
            // MakeVertexInputState can widen an attribute to four components.
            // Keep the trailing fixed binding in place for such overfetches.
            if (reuse_fixed && size < 4 && instance.GetTraits(format, size).needs_emulation)
                reuse_fixed = false;
#endif

            VertexAttribute& attribute = layout.attributes[input_reg];
            attribute.binding.Assign(layout.binding_count);
            attribute.location.Assign(input_reg);
            attribute.offset.Assign(offset);
            attribute.type.Assign(format);
            attribute.size.Assign(size);

            enable_attributes[input_reg] = true;
            offset += vertex_attributes.GetStride(attribute_index);
        }

        const PAddr data_addr =
            base_address + loader.data_offset + (vs_input_index_min * loader.byte_count);
        const u32 vertex_num = vs_input_index_max - vs_input_index_min + 1;
        u32 data_size = loader.byte_count * vertex_num;
        res_cache.FlushRegion(data_addr, data_size);

        const MemoryRef src_ref = memory.GetPhysicalRef(data_addr);
        if (src_ref.GetSize() < data_size) {
            LOG_ERROR(Render_Vulkan,
                      "Vertex buffer size {} exceeds available space {} at address {:#016X}",
                      data_size, src_ref.GetSize(), data_addr);
        }

        const u8* src_ptr = src_ref.GetPtr();
        u8* dst_ptr = array_ptr + buffer_offset;

        // Align stride up if required by Vulkan implementation.
        const u32 aligned_stride =
            Common::AlignUp(static_cast<u32>(loader.byte_count), stride_alignment);
        if (aligned_stride == loader.byte_count) {
            std::memcpy(dst_ptr, src_ptr, data_size);
        } else {
            for (std::size_t vertex = 0; vertex < vertex_num; vertex++) {
                std::memcpy(dst_ptr + vertex * aligned_stride, src_ptr + vertex * loader.byte_count,
                            loader.byte_count);
            }
        }

        // Create the binding associated with this loader
        VertexBinding& binding = layout.bindings[layout.binding_count];
        binding.binding.Assign(layout.binding_count);
        binding.fixed.Assign(0);
        // Will be adjusted on pipeline build, to keep the info transferable.
        binding.byte_count.Assign(loader.byte_count);

        // Keep track of the binding offsets so we can bind the vertex buffer later
        binding_offsets[layout.binding_count++] = static_cast<u32>(array_offset + buffer_offset);
        buffer_offset += Common::AlignUp(aligned_stride * vertex_num, 4);
    }

    stream_buffer.Commit(buffer_offset);

    // Assign the rest of the attributes to the last binding
    SetupFixedAttribs(reuse_fixed);
}

void RasterizerVulkan::SetupFixedAttribs([[maybe_unused]] bool reuse) {
    const auto& vertex_attributes = regs.pipeline.vertex_attributes;
    VertexLayout& layout = pipeline_info.state.vertex_layout;

    // One default and up to sixteen guest attributes. Build into scratch
    // only when comparing the finished block against a previous upload.
    constexpr auto capacity = 17 * sizeof(Common::Vec4f);
    u8* fixed_ptr;
    u32 fixed_offset{};
#if defined(IOS) && defined(HAVE_LIBRETRO)
    std::array<u8, capacity> scratch;
    if (reuse) {
        fixed_ptr = scratch.data();
    } else
#endif
    {
        std::tie(fixed_ptr, fixed_offset, std::ignore) = stream_buffer.Map(capacity, 0);
    }

    // Reserve the last binding for fixed and default attributes
    // Place the default attrib at offset zero for easy access
    static const Common::Vec4f default_attrib{0.f, 0.f, 0.f, 1.f};
    std::memcpy(fixed_ptr, default_attrib.AsArray(), sizeof(Common::Vec4f));

    // Find all fixed attributes and assign them to the last binding
    u32 offset = sizeof(Common::Vec4f);
    for (std::size_t i = 0; i < 16; i++) {
        if (vertex_attributes.IsDefaultAttribute(i)) {
            const u32 reg = regs.vs.GetRegisterForAttribute(i);
            if (!enable_attributes[reg]) {
                const auto& attr = pica.input_default_attributes[i];
                const std::array data = {attr.x.ToFloat32(), attr.y.ToFloat32(), attr.z.ToFloat32(),
                                         attr.w.ToFloat32()};

                const u32 data_size = sizeof(float) * static_cast<u32>(data.size());
                std::memcpy(fixed_ptr + offset, data.data(), data_size);

                VertexAttribute& attribute = layout.attributes[reg];
                attribute.binding.Assign(layout.binding_count);
                attribute.location.Assign(reg);
                attribute.offset.Assign(offset);
                attribute.type.Assign(Pica::PipelineRegs::VertexAttributeFormat::FLOAT);
                attribute.size.Assign(4);

                offset += data_size;
                enable_attributes[reg] = true;
            }
        }
    }

    // Loop one more time to find unused attributes and assign them to the default one
    // If the attribute is just disabled, shove the default attribute to avoid
    // errors if the shader ever decides to use it.
    for (u32 i = 0; i < 16; i++) {
        if (!enable_attributes[i]) {
            VertexAttribute& attribute = layout.attributes[i];
            attribute.binding.Assign(layout.binding_count);
            attribute.location.Assign(i);
            attribute.offset.Assign(0);
            attribute.type.Assign(Pica::PipelineRegs::VertexAttributeFormat::FLOAT);
            attribute.size.Assign(4);
        }
    }

    // Define the fixed+default binding
    VertexBinding& binding = layout.bindings[layout.binding_count];
    binding.binding.Assign(layout.binding_count++);
    binding.fixed.Assign(1);
    binding.byte_count.Assign(offset);

#if defined(IOS) && defined(HAVE_LIBRETRO)
    if (reuse) {
        if (fixed_upload.Matches(fixed_ptr, offset, 0, stream_buffer.Generation(),
                                 scheduler.CurrentTick())) {
            binding_offsets[layout.binding_count - 1] = fixed_upload.offset;
            ++RewindBoxPerf::counters.fixed_hits;
            RewindBoxPerf::counters.draw_bytes_saved += offset;
            return;
        }
        const auto mapped = stream_buffer.Map(offset, 0);
        fixed_offset = std::get<1>(mapped);
        std::memcpy(std::get<0>(mapped), fixed_ptr, offset);
        fixed_upload.Remember(fixed_ptr, offset, 0, stream_buffer.Generation(),
                              scheduler.CurrentTick(), fixed_offset);
    }
#endif
    binding_offsets[layout.binding_count - 1] = fixed_offset;
    stream_buffer.Commit(offset);
}

bool RasterizerVulkan::SetupVertexShader() {
    MICROPROFILE_SCOPE(Vulkan_VS);
    return pipeline_cache.UseProgrammableVertexShader(regs, pica.vs_setup,
                                                      pipeline_info.state.vertex_layout);
}

bool RasterizerVulkan::SetupGeometryShader() {
    MICROPROFILE_SCOPE(Vulkan_GS);

    if (regs.pipeline.use_gs != Pica::PipelineRegs::UseGS::No) {
        LOG_ERROR(Render_Vulkan, "Accelerate draw doesn't support geometry shader");
        return false;
    }

    // Enable the quaternion fix-up geometry-shader only if we are actually doing per-fragment
    // lighting and care about proper quaternions. Otherwise just use standard vertex+fragment
    // shaders. We also don't need a geometry shader if the barycentric extension is supported,
    // but that will be decided later as the GS config needs to be cached anyways.
    if (regs.lighting.disable) {
        pipeline_cache.UseTrivialGeometryShader();
        return true;
    }

    return pipeline_cache.UseFixedGeometryShader(regs);
}

bool RasterizerVulkan::AccelerateDrawBatch(bool is_indexed) {
    pending_cover = std::exchange(draw_cover, {});
    if (regs.pipeline.use_gs != Pica::PipelineRegs::UseGS::No) {
        if (regs.pipeline.gs_config.mode != Pica::PipelineRegs::GSMode::Point) {
            return false;
        }
        if (regs.pipeline.triangle_topology != Pica::PipelineRegs::TriangleTopology::Shader) {
            return false;
        }
    }

    pipeline_info.state.rasterization.topology.Assign(regs.pipeline.triangle_topology);
    if (regs.pipeline.triangle_topology == TriangleTopology::Fan &&
        !instance.IsTriangleFanSupported()) {
        LOG_DEBUG(Render_Vulkan,
                  "Skipping accelerated draw with unsupported triangle fan topology");
        return false;
    }

    // Vertex data setup might involve scheduler flushes so perform it
    // early to avoid invalidating our state in the middle of the draw.
    vertex_info = AnalyzeVertexArray(is_indexed, instance.GetMinVertexStrideAlignment());
    if (vertex_info.Invalid()) {
        // Do not draw anything if the vertex array is invalid.
        return true;
    }
    SetupVertexArray();

    if (!SetupVertexShader()) {
        return false;
    }
    if (!SetupGeometryShader()) {
        return false;
    }

    return Draw(true, is_indexed);
}

bool RasterizerVulkan::AccelerateDrawBatchInternal(bool is_indexed, bool required) {
    if (is_indexed) {
        is_indexed = SetupIndexArray();
    }

    const bool wait_built = required || !async_shaders || regs.pipeline.num_vertices <= 6;
    const auto bind = pipeline_cache.BindPipeline(pipeline_info, wait_built);
    if (bind == PipelineCache::BindResult::SkipOptional) {
        return true;
    }
    if (bind == PipelineCache::BindResult::FailedRequired) {
#ifdef IOS
        IOSGPU::FailAndPark(IOSGPU::Failure::PipelineCompile, scheduler.CurrentTick());
#else
        return false;
#endif
    }

    const DrawParams params = {
        .vertex_count = regs.pipeline.num_vertices,
        .vertex_offset = -static_cast<s32>(vertex_info.vs_input_index_min),
        .binding_count = pipeline_info.state.vertex_layout.binding_count,
        .bindings = binding_offsets,
        .is_indexed = is_indexed,
    };

    scheduler.Record([this, params](vk::CommandBuffer cmdbuf) {
        std::array<vk::DeviceSize, 16> offsets;
        std::transform(params.bindings.begin(), params.bindings.end(), offsets.begin(),
                       [](u32 offset) { return static_cast<vk::DeviceSize>(offset); });
        cmdbuf.bindVertexBuffers(0, params.binding_count, vertex_buffers.data(), offsets.data());
        if (params.is_indexed) {
            cmdbuf.drawIndexed(params.vertex_count, 1, 0, params.vertex_offset, 0);
        } else {
            cmdbuf.draw(params.vertex_count, 1, 0, 0);
        }
    });

    return true;
}

bool RasterizerVulkan::SetupIndexArray() {
    const bool index_u8 = regs.pipeline.index_array.format == 0;
    const bool native_u8 = index_u8 && instance.IsIndexTypeUint8Supported();
    const u32 index_buffer_size = regs.pipeline.num_vertices * (native_u8 ? 1 : 2);
    const vk::IndexType index_type = native_u8 ? vk::IndexType::eUint8EXT : vk::IndexType::eUint16;

    const u8* index_data =
        memory.GetPhysicalPointer(regs.pipeline.vertex_attributes.GetPhysicalBaseAddress() +
                                  regs.pipeline.index_array.offset);

#if defined(IOS) && defined(HAVE_LIBRETRO)
    const u32 count = regs.pipeline.num_vertices;
    const u32 source_bytes = count * (index_u8 ? 1u : 2u);
    const u32 type = index_u8 ? (native_u8 ? 1 : 2) : 3;
    auto& upload = index_uploads[((regs.pipeline.index_array.offset >> 2) ^ count) & 7];
    const bool reuse = (draw_paths & LibRetro::IOSGame::IndexReuse) && source_bytes &&
                       source_bytes <= upload.bytes.size();
    if (reuse) {
        if (IOSDraw::Linear(index_data, !index_u8, count, vertex_info.vs_input_index_min,
                            vertex_info.vs_input_index_max)) {
            ++RewindBoxPerf::counters.linear_draws;
            RewindBoxPerf::counters.draw_bytes_saved += index_buffer_size;
            return false;
        }
        if (upload.Matches(index_data, source_bytes, type, stream_buffer.Generation(),
                           scheduler.CurrentTick())) {
            scheduler.Record([this, offset = upload.offset, index_type](vk::CommandBuffer cmdbuf) {
                cmdbuf.bindIndexBuffer(stream_buffer.Handle(), offset, index_type);
            });
            ++RewindBoxPerf::counters.index_hits;
            RewindBoxPerf::counters.draw_bytes_saved += index_buffer_size;
            return true;
        }
    }
#endif
    auto [index_ptr, index_offset, _] = stream_buffer.Map(index_buffer_size, 2);

    if (index_u8 && !native_u8) {
        u16* index_ptr_u16 = reinterpret_cast<u16*>(index_ptr);
        for (u32 i = 0; i < regs.pipeline.num_vertices; i++) {
            index_ptr_u16[i] = index_data[i];
        }
    } else {
        std::memcpy(index_ptr, index_data, index_buffer_size);
    }

    stream_buffer.Commit(index_buffer_size);
#if defined(IOS) && defined(HAVE_LIBRETRO)
    if (reuse) {
        upload.Remember(index_data, source_bytes, type, stream_buffer.Generation(),
                        scheduler.CurrentTick(), index_offset);
    }
#endif

    scheduler.Record(
        [this, index_offset = index_offset, index_type = index_type](vk::CommandBuffer cmdbuf) {
            cmdbuf.bindIndexBuffer(stream_buffer.Handle(), index_offset, index_type);
        });
    return true;
}

void RasterizerVulkan::DrawTriangles() {
    if (vertex_batch.empty()) {
        return;
    }

    pipeline_info.state.rasterization.topology.Assign(Pica::PipelineRegs::TriangleTopology::List);
    pipeline_info.state.vertex_layout = software_layout;

    pipeline_cache.UseTrivialVertexShader();
    pipeline_cache.UseTrivialGeometryShader();

    Draw(false, false);
}

bool RasterizerVulkan::Draw(bool accelerate, bool is_indexed) {
    MICROPROFILE_SCOPE(Vulkan_Drawing);
    SyncDrawState();
    const DrawCover cover = accelerate ? std::exchange(pending_cover, {}) : DrawCover{};
#if defined(IOS) && defined(HAVE_LIBRETRO)
    const bool ordinary = draw_paths &&
                          regs.framebuffer.output_merger.fragment_operation_mode ==
                              Pica::FramebufferRegs::FragmentOperationMode::Default &&
                          regs.texturing.fog_mode != Pica::TexturingRegs::FogMode::Gas &&
                          !Settings::values.custom_textures.GetValue() &&
                          !Settings::values.dump_textures.GetValue();
    bool pass_alpha = false;
    if (ordinary && (draw_paths & LibRetro::IOSGame::FoldAlpha) &&
        regs.framebuffer.output_merger.alpha_test.enable) {
        const auto result = IOSDraw::AlphaTest(regs);
        if (result == IOSDraw::Compare::Never) {
            // Alpha discard precedes depth, stencil and color writes.
            ++RewindBoxPerf::counters.rejected_draws;
            if (!accelerate)
                vertex_batch.clear();
            return true;
        }
        pass_alpha = result == IOSDraw::Compare::Always &&
                     regs.framebuffer.output_merger.alpha_test.func != IOSDraw::Compare::Always;
    }
#endif

    const bool shadow_rendering = regs.framebuffer.IsShadowRendering();
    const bool has_stencil = regs.framebuffer.HasStencil();

    const bool write_color_fb = shadow_rendering || pipeline_info.GetFinalColorWriteMask(instance);
    const bool write_depth_fb = pipeline_info.IsDepthWriteEnabled();
    bool using_color_fb =
        regs.framebuffer.framebuffer.GetColorBufferPhysicalAddress() != 0 && write_color_fb;
    bool using_depth_fb =
        !shadow_rendering && regs.framebuffer.framebuffer.GetDepthBufferPhysicalAddress() != 0 &&
        (write_depth_fb || regs.framebuffer.output_merger.depth_test_enable != 0 ||
         (has_stencil && pipeline_info.state.depth_stencil.stencil_test_enable));

    // RewindBox (tiled GPUs): a draw that leaves one target of the open render pass untouched
    // keeps it attached. A framebuffer without it would end the pass, storing both attachments,
    // and load the other one back, at the internal resolution. The draw neither tests nor
    // writes the kept depth-stencil (depth test and writes off, no stencil test) and writes no
    // color into the kept color target (blend emulation, which reads it, keeps the old way).
    bool keeps_target = false;
    if (!shadow_rendering && using_color_fb != using_depth_fb && KeepsTargets()) {
        if (using_color_fb) {
            using_depth_fb = keeps_target = true;
        } else if (!pipeline_info.state.blending.rgb_blend_emulation &&
                   !pipeline_info.state.blending.alpha_blend_emulation) {
            using_color_fb = keeps_target = true;
        }
    }

    auto fb_helper = res_cache.GetFramebufferSurfaces(using_color_fb, using_depth_fb);
    const Framebuffer* framebuffer = fb_helper.Framebuffer();
    if (!framebuffer->Handle()) {
        return true;
    }
    // A shadow binding can migrate a target. Rebuild framebuffer and descriptors.
    const auto stale = [&](VideoCore::SurfaceId id, u8 generation) {
        return id && res_cache.GetSurface(id).view_generation != generation;
    };
    // Use the same exact pixel rectangle for the blend snapshot and dynamic
    // Vulkan scissor. Recompute after framebuffer migration, if any.
    const auto draw_scissor = [&] {
        const auto rect = fb_helper.DrawRect();
        auto scissor = rect;
        if (regs.rasterizer.scissor_test.mode == Pica::RasterizerRegs::ScissorMode::Include) {
            const auto [x1, y2, x2, y1] = fb_helper.Scissor();
            const auto clamp_to = [](s32 value, u32 low, u32 high) {
                return static_cast<u32>(std::clamp<s64>(value, low, high));
            };
            scissor.left = clamp_to(x1, rect.left, rect.right);
            scissor.right = clamp_to(x2, scissor.left, rect.right);
            scissor.bottom = clamp_to(y1, rect.bottom, rect.top);
            scissor.top = clamp_to(y2, scissor.bottom, rect.top);
        }
        return scissor;
    };
    Pica::Shader::FSConfig fragment_config{regs};
    u32 sampled_units = 0x7;
#if defined(IOS) && defined(HAVE_LIBRETRO)
    if (pass_alpha) {
        fragment_config.framebuffer.alpha_test_func.Assign(IOSDraw::Compare::Always);
        ++RewindBoxPerf::counters.alpha_elided;
    }
    const bool prune =
        ordinary && (draw_paths & LibRetro::IOSGame::PruneStages) &&
        regs.texturing.texture0.type == Pica::TexturingRegs::TextureConfig::Texture2D;
    if (prune) {
        const auto reduced = materials.Apply(fragment_config);
        auto& counters = RewindBoxPerf::counters;
        counters.removed_stages += reduced.removed;
        counters.lights_elided += reduced.unlit;
        counters.material_hits += reduced.cached;
        ++counters.material_draws;
    }
    if (prune || pipeline_cache.OptimizeFragmentShaders()) {
        const u32 required = fragment_config.PrepareVulkanTextures();
        if (!Settings::values.custom_textures.GetValue() &&
            !Settings::values.dump_textures.GetValue()) {
            sampled_units = required;
        }
    }
#endif
    const auto bind_textures = [&] {
        draw_bound.clear();
        SyncTextureUnits(framebuffer, draw_scissor(), sampled_units);
        SyncUtilityTextures(framebuffer);
    };
    bind_textures();
    if (stale(framebuffer->color_id, framebuffer->color_generation) ||
        stale(framebuffer->depth_id, framebuffer->depth_generation)) [[unlikely]] {
        kept_targets = {};
        fb_helper.ReplaceWith(res_cache.GetFramebufferSurfaces(using_color_fb, using_depth_fb));
        framebuffer = fb_helper.Framebuffer();
        if (!framebuffer->Handle()) {
            return false;
        }
        bind_textures();
        if (stale(framebuffer->color_id, framebuffer->color_generation) ||
            stale(framebuffer->depth_id, framebuffer->depth_generation)) {
            LOG_ERROR(Render_Vulkan, "Render target migrated again during draw preparation");
            return false;
        }
    }
    if (keeps_target && framebuffer->Handle() == kept_targets.framebuffer) {
        RewindBoxPerf::counters.kept++;
    }
    if (!shadow_rendering && framebuffer->color_id && framebuffer->depth_id) {
        const auto& config = regs.framebuffer.framebuffer;
        kept_targets = KeptTargets{
            .framebuffer = framebuffer->Handle(),
            .color_addr = config.GetColorBufferPhysicalAddress(),
            .depth_addr = config.GetDepthBufferPhysicalAddress(),
            .color_format = static_cast<u32>(config.color_format.Value()),
            .depth_format = static_cast<u32>(config.depth_format.Value()),
            .width = config.GetWidth(),
            .height = config.GetHeight(),
        };
    } else {
        kept_targets = {};
    }

    const auto draw_rect = fb_helper.DrawRect();
    if (draw_rect.GetArea() == 0) {
        return true;
    }

    pipeline_info.state.attachments.color = framebuffer->Format(SurfaceType::Color);
    pipeline_info.state.attachments.depth = framebuffer->Format(SurfaceType::Depth);
    pipeline_info.state.attachments.sample_count = framebuffer->Samples();

    // Update scissor uniforms
    const auto [scissor_x1, scissor_y2, scissor_x2, scissor_y1] = fb_helper.Scissor();
    if (fs_data.scissor_x1 != scissor_x1 || fs_data.scissor_x2 != scissor_x2 ||
        fs_data.scissor_y1 != scissor_y1 || fs_data.scissor_y2 != scissor_y2) {

        fs_data.scissor_x1 = scissor_x1;
        fs_data.scissor_x2 = scissor_x2;
        fs_data.scissor_y1 = scissor_y1;
        fs_data.scissor_y2 = scissor_y2;
        fs_data_dirty = true;
    }

    // Sync and bind the shader
    pipeline_cache.UseFragmentShader(fragment_config, user_config);
    if (RewindBoxPerf::Enabled()) {
        // RewindBox: draw classes of the [rb-perf] line (pica_fs_config.h, ReplacesDepth).
        auto& c = RewindBoxPerf::counters;
        const auto& raster = regs.rasterizer;
        const auto& merger = regs.framebuffer.output_merger;
        c.draws++;
        if (!shadow_rendering &&
            (raster.depthmap_enable == Pica::RasterizerRegs::DepthBuffering::WBuffering ||
             !Pica::Shader::FramebufferConfig::IsIdentityDepthMap(raster))) {
            c.fs_depth++;
        }
        c.stencil_draws += merger.stencil_test.enable ? 1 : 0;
        c.alpha_test += merger.alpha_test.enable &&
                                merger.alpha_test.func != Pica::FramebufferRegs::CompareFunc::Always
                            ? 1
                            : 0;
        c.fs_scissor +=
            raster.scissor_test.mode != Pica::RasterizerRegs::ScissorMode::Disabled ? 1 : 0;
        c.scissor_excl +=
            raster.scissor_test.mode == Pica::RasterizerRegs::ScissorMode::Exclude ? 1 : 0;
        c.lod_free += static_cast<u64>(
            std::popcount(Pica::Shader::TextureConfig::LodFreeUnits(regs.texturing)));
    }

    // Sync the LUTs within the texture buffer
    SyncAndUploadLUTs();
    SyncAndUploadLUTsLF();
    UploadUniforms(accelerate);

    // Begin rendering. RewindBox (tiled GPUs): the render area is the rectangle of the targets,
    // the draw rectangle staying the scissor (RenderManager::BeginRendering).
    // RewindBox: the stencil plane of a D24S8 target holding one value is cleared on load and
    // stored only when a draw writes it (Surface::stencil_virtual). A draw that writes it makes the
    // plane real; once any draw wrote it on this surface, it is stored from the start of every
    // pass (at most one extra pass per surface, never a spike when a game resumes stencil writes).
    StencilPlan stencil_plan{};
    if (framebuffer->depth_id && framebuffer->Samples() == 1) {
        Surface& depth_surface = res_cache.GetSurface(framebuffer->depth_id);
        if (depth_surface.pixel_format == VideoCore::PixelFormat::D24S8) {
            const bool writes = pipeline_info.state.depth_stencil.stencil_test_enable &&
                                pipeline_info.dynamic_info.stencil_write_mask != 0;
            if (depth_surface.stencil_virtual) {
                const bool written_before = depth_surface.stencil_write_frame != 0;
                stencil_plan = StencilPlan{
                    .virtual_plane = true,
                    .store = writes || written_before,
                    .writes = writes,
                    .value = depth_surface.stencil_value,
                };
                if (writes) {
                    depth_surface.stencil_virtual = false;
                }
            }
            if (writes) {
                depth_surface.stencil_write_frame = frame_counter;
            }
        }
    }
    // RewindBox: the PICA scissor keeping the inside of its box (Include) is applied by the
    // Vulkan scissor, intersected with the draw rectangle; the fragment shader no longer
    // discards for it (FragmentModule::WriteScissor). Same pixels, see E03 in the README.
    const Common::Rectangle<u32> scissor = draw_scissor();

    // RewindBox (clear by draw): two triangles that cover the whole viewport (PicaCore, on the
    // CPU) give every pixel of the scissor a fragment. When nothing can drop one (alpha test,
    // outside-box scissor, stencil test, shadow, multisampling) and the draw writes depth with
    // an always-passing test, or every colour channel unblended, a pass it begins needs not
    // load what it replaces (RenderManager::BeginRendering). With every vertex far from the
    // depth planes nothing is clipped: DONT_CARE. Otherwise, with one depth for every vertex
    // and the identity depth map (the rasterised depth, see E01), the depth is cleared to the
    // value the draw writes: a GPU rounding that clipped part of the draw at a depth plane
    // leaves the same value there.
    PassCover pass_cover{};
    // MoltenVK on another GPU than Apple's (Mac): a Metal load action may reach beyond the render
    // area, so only attachments the framebuffer covers exactly and untrimmed passes. Native drivers
    // (the load operation of the render area, Vulkan specification) and Apple's tiled GPUs (tiles
    // of the render target only) need not.
    const bool whole_images_only =
        instance.GetDriverID() == vk::DriverId::eMoltenvk && instance.GetVendorID() != 0x106B;
    const auto fits_framebuffer = [&](VideoCore::SurfaceId id) {
        if (!id) {
            return true;
        }
        const Surface& surface = res_cache.GetSurface(id);
        return surface.GetScaledWidth() == framebuffer->Width() &&
               surface.GetScaledHeight() == framebuffer->Height();
    };
    if (cover.covers && !shadow_rendering && framebuffer->Samples() == 1 &&
        (!whole_images_only ||
         (fits_framebuffer(framebuffer->color_id) && fits_framebuffer(framebuffer->depth_id)))) {
        pass_cover.whole_images_only = whole_images_only;
        const auto& merger = regs.framebuffer.output_merger;
        const auto& raster = regs.rasterizer;
        const auto& ds = pipeline_info.state.depth_stencil;
        const auto& blending = pipeline_info.state.blending;
        const bool discards =
            (merger.alpha_test.enable &&
             merger.alpha_test.func != Pica::FramebufferRegs::CompareFunc::Always) ||
            raster.scissor_test.mode == Pica::RasterizerRegs::ScissorMode::Exclude;
        const bool stencil_rejects =
            ds.stencil_test_enable &&
            ds.stencil_compare_op != Pica::FramebufferRegs::CompareFunc::Always;
        if (!discards && !stencil_rejects) {
            const bool depth_everywhere =
                framebuffer->depth_id && ds.depth_test_enable && ds.depth_write_enable &&
                ds.depth_compare_op == Pica::FramebufferRegs::CompareFunc::Always;
            if (depth_everywhere && cover.inside) {
                pass_cover.depth = true;
            } else if (depth_everywhere && cover.flat && cover.depth >= 0.0f &&
                       cover.depth <= 1.0f &&
                       raster.depthmap_enable != Pica::RasterizerRegs::DepthBuffering::WBuffering &&
                       Pica::Shader::FramebufferConfig::IsIdentityDepthMap(raster)) {
                pass_cover.depth_clear = true;
                pass_cover.depth_value = cover.depth;
            }
            // RGB without alpha only for an RGB565 stored as such (not an RGBA8 fallback).
            const u16 mask = pipeline_info.GetFinalColorWriteMask(instance);
            const bool all_channels =
                mask == 0xF ||
                ((mask & 0x7) == 0x7 &&
                 framebuffer->Format(SurfaceType::Color) == VideoCore::PixelFormat::RGB565 &&
                 instance.GetTraits(VideoCore::PixelFormat::RGB565).native ==
                     vk::Format::eR5G6B5UnormPack16);
            // Blending that keeps the source (ADD, ONE, ZERO) writes it as is: citro3d enables
            // blending with these factors instead of disabling it.
            using BlendFactor = Pica::FramebufferRegs::BlendFactor;
            using BlendEquation = Pica::FramebufferRegs::BlendEquation;
            const bool keeps_source = blending.color_blend_eq == BlendEquation::Add &&
                                      blending.alpha_blend_eq == BlendEquation::Add &&
                                      blending.src_color_blend_factor == BlendFactor::One &&
                                      blending.src_alpha_blend_factor == BlendFactor::One &&
                                      blending.dst_color_blend_factor == BlendFactor::Zero &&
                                      blending.dst_alpha_blend_factor == BlendFactor::Zero;
            const bool unblended = blending.blend_enable
                                       ? keeps_source
                                       : blending.logic_op == Pica::FramebufferRegs::LogicOp::Copy;
            // Every covered pixel gets the colour only if the depth test cannot fail.
            const bool depth_passes =
                !framebuffer->depth_id || !ds.depth_test_enable ||
                ds.depth_compare_op == Pica::FramebufferRegs::CompareFunc::Always;
            const bool color_everywhere =
                framebuffer->color_id && depth_passes && all_channels && unblended &&
                !blending.rgb_blend_emulation && !blending.alpha_blend_emulation &&
                regs.texturing.fog_mode != Pica::TexturingRegs::FogMode::Gas;
            pass_cover.color = color_everywhere && cover.inside;
            // At a depth plane the colour is cleared to the one the draw writes when it is known
            // exactly: one colour for every vertex, replaced by the first TEV stage and passed
            // through by the others, no fog. Pixels a GPU rounding clipped at the plane then hold
            // the draw's own colour instead of stale contents; elsewhere the draw overwrites it.
            if (color_everywhere && !cover.inside && cover.uniform_color &&
                regs.texturing.fog_mode == Pica::TexturingRegs::FogMode::None &&
                TevReplacesWithPrimary(regs.texturing)) {
                pass_cover.color_clear = true;
                for (std::size_t i = 0; i < 4; ++i) {
                    pass_cover.color_value[i] = std::round(cover.color[i] * 255.0f) / 255.0f;
                }
            }
            // The stencil plane: written everywhere with the reference when the test always
            // passes, every fragment passes the depth test, the pass operation replaces and the
            // write mask covers all bits.
            pass_cover.stencil_clear =
                cover.inside && ds.stencil_test_enable &&
                ds.stencil_pass_op == Pica::FramebufferRegs::StencilAction::Replace &&
                (!ds.depth_test_enable ||
                 ds.depth_compare_op == Pica::FramebufferRegs::CompareFunc::Always) &&
                pipeline_info.dynamic_info.stencil_write_mask == 0xFF;
            pass_cover.stencil_value = pipeline_info.dynamic_info.stencil_reference;
            pass_cover.rect = scissor;
        }
    }
    renderpass_cache.BeginRendering(framebuffer, fb_helper.FramebufferRect(), stencil_plan,
                                    draw_rect, pass_cover);
    {
        const auto& config = regs.framebuffer.framebuffer;
        pass_targets = PassTargets{
            .color_addr = config.GetColorBufferPhysicalAddress(),
            .depth_addr = config.GetDepthBufferPhysicalAddress(),
            .color_format = static_cast<u32>(config.color_format.Value()),
            .depth_format = static_cast<u32>(config.depth_format.Value()),
            .width = config.GetWidth(),
            .height = config.GetHeight(),
        };
    }
    renderpass_cache.NoteDraw(draw_rect);
    renderpass_cache.NoteBound(draw_bound);

    // Configure viewport and scissor
    const auto viewport = fb_helper.Viewport();
    pipeline_info.dynamic_info.viewport = Common::Rectangle<s32>{
        viewport.x,
        viewport.y,
        viewport.x + viewport.width,
        viewport.y + viewport.height,
    };
    pipeline_info.dynamic_info.scissor = scissor;

    // Draw the vertex batch
    bool succeeded = true;
    if (accelerate) {
        // The pass may already rely on this draw's attachment writes.
        succeeded =
            AccelerateDrawBatchInternal(is_indexed, stencil_plan.writes || pass_cover.Any());
    } else {
        if (pipeline_cache.BindPipeline(pipeline_info, true) != PipelineCache::BindResult::Ready) {
#ifdef IOS
            IOSGPU::FailAndPark(IOSGPU::Failure::PipelineCompile, scheduler.CurrentTick());
#else
            return false;
#endif
        }

        const u32 vertex_count = static_cast<u32>(vertex_batch.size());
        const u32 vertex_size = vertex_count * sizeof(HardwareVertex);
        const auto [buffer, offset, _] = stream_buffer.Map(vertex_size, sizeof(HardwareVertex));

        std::memcpy(buffer, vertex_batch.data(), vertex_size);
        stream_buffer.Commit(vertex_size);

        scheduler.Record([this, offset = offset, vertex_count](vk::CommandBuffer cmdbuf) {
            cmdbuf.bindVertexBuffers(0, stream_buffer.Handle(), offset);
            cmdbuf.draw(vertex_count, 1, 0, 0);
        });
    }

#if defined(IOS) && defined(HAVE_LIBRETRO)
    // A draw may reuse bindings uploaded on an earlier tick. Mark the latest
    // use after recording the draw, including any intervening stream flush.
    const u64 uniform_tick = scheduler.CurrentTick();
    if (succeeded && uniforms_initialized && uniform_last_use_tick != uniform_tick) {
        for (const auto watch : uniform_watches) {
            uniform_buffer.MarkWatchUsed(watch, uniform_tick);
        }
        uniform_last_use_tick = uniform_tick;
    }
#endif
#if defined(IOS) && defined(HAVE_LIBRETRO)
    if (succeeded && !shadow_rendering && framebuffer->color_id && framebuffer->color_level == 0) {
        const auto id = framebuffer->color_id;
        const auto& color = res_cache.GetSurface(id);
        if (color.feedback_snapshot.Tracking()) {
            const u64 before = color.ModificationTick();
            fb_helper.InvalidateSurfaces();
            auto& updated = res_cache.GetSurface(id);
            u32 writes = channel_reuse ? pipeline_info.GetFinalColorWriteMask(instance) : 15;
            if (channel_reuse && (draw_paths & LibRetro::IOSGame::StreamFeedback)) {
                // The destination survives an ADD with ZERO source and ONE
                // destination. Emulated blends instead output the shader color.
                using Factor = Pica::FramebufferRegs::BlendFactor;
                using Equation = Pica::FramebufferRegs::BlendEquation;
                const auto& b = pipeline_info.state.blending;
                if (b.blend_enable && !b.rgb_blend_emulation && b.color_blend_eq == Equation::Add &&
                    b.src_color_blend_factor == Factor::Zero &&
                    b.dst_color_blend_factor == Factor::One)
                    writes &= ~7u;
                if (b.blend_enable && !b.alpha_blend_emulation &&
                    b.alpha_blend_eq == Equation::Add && b.src_alpha_blend_factor == Factor::Zero &&
                    b.dst_alpha_blend_factor == Factor::One)
                    writes &= ~8u;
                if (updated.pixel_format == VideoCore::PixelFormat::RGB565 &&
                    instance.GetTraits(VideoCore::PixelFormat::RGB565).native ==
                        vk::Format::eR5G6B5UnormPack16)
                    writes &= 7;
            }
            updated.feedback_snapshot.AfterDraw(before, updated.ModificationTick(), scissor,
                                                writes);
        }
    }
#endif
    vertex_batch.clear();
    return succeeded;
}

void RasterizerVulkan::NoteBound(const Surface& surface) {
    // Every image of the surface: an upload writes the base one, draws sample the current one.
    for (const vk::Image image : {surface.Image(), surface.Image(Type::Base)}) {
        if (image && std::find(draw_bound.begin(), draw_bound.end(), image) == draw_bound.end() &&
            draw_bound.size() < draw_bound.capacity()) {
            draw_bound.push_back(image);
        }
    }
}

bool RasterizerVulkan::WantsDrawCover() const {
    // A draw may begin a pass when none is open or when it targets other guest buffers than the
    // last draw (other cases, such as a draw beyond a trimmed extent, are left out).
    if (!renderpass_cache.PassOpen()) {
        return true;
    }
    const auto& config = regs.framebuffer.framebuffer;
    const PassTargets targets{
        .color_addr = config.GetColorBufferPhysicalAddress(),
        .depth_addr = config.GetDepthBufferPhysicalAddress(),
        .color_format = static_cast<u32>(config.color_format.Value()),
        .depth_format = static_cast<u32>(config.depth_format.Value()),
        .width = config.GetWidth(),
        .height = config.GetHeight(),
    };
    return !(targets == pass_targets);
}

bool RasterizerVulkan::KeepsTargets() const {
    const auto& config = regs.framebuffer.framebuffer;
    return kept_targets.framebuffer && renderpass_cache.IsRendering(kept_targets.framebuffer) &&
           config.GetColorBufferPhysicalAddress() == kept_targets.color_addr &&
           config.GetDepthBufferPhysicalAddress() == kept_targets.depth_addr &&
           static_cast<u32>(config.color_format.Value()) == kept_targets.color_format &&
           static_cast<u32>(config.depth_format.Value()) == kept_targets.depth_format &&
           config.GetWidth() == kept_targets.width && config.GetHeight() == kept_targets.height;
}

void RasterizerVulkan::SyncTextureUnits(const Framebuffer* framebuffer,
                                        Common::Rectangle<u32> scissor, u32 sampled_units) {
    using TextureType = Pica::TexturingRegs::TextureConfig::TextureType;

    const auto pica_textures = regs.texturing.GetTextures();
    // RewindBox: the writes are collected, then bound by CommitSet (a new set, or the last one
    // when it holds the same descriptors).
    texture_writes.entries.clear();
#if defined(IOS) && defined(HAVE_LIBRETRO)
    const Surface* last_feedback_surface = nullptr;
    vk::ImageView last_feedback_view{};
#endif

    for (u32 texture_index = 0; texture_index < pica_textures.size(); ++texture_index) {
        const auto& texture = pica_textures[texture_index];

        // A register can still point at the active framebuffer after TEV stopped
        // reading it. Use the disabled binding without triggering a pass break or copy.
        if (!texture.enabled || !(sampled_units & (1u << texture_index))) {
            if (texture.enabled) {
                ++RewindBoxPerf::counters.unused_textures;
            }
            switch (texture_index == 0 ? texture.config.type.Value() : TextureType::Texture2D) {
            case TextureType::TextureCube:
            case TextureType::ShadowCube: {
                const Sampler& null_sampler = res_cache.GetSampler(VideoCore::NULL_SURFACE_CUBE_ID);
                if (instance.IsNullDescriptorSupported()) {
                    texture_writes.Add(texture_index, 0, vk::ImageView{}, null_sampler.Handle());
                } else {
                    Surface& null_surface = res_cache.GetSurface(VideoCore::NULL_SURFACE_CUBE_ID);
                    texture_writes.Add(texture_index, 0, null_surface.ImageView(),
                                       null_sampler.Handle());
                }
                break;
            }
            default: {
                const Sampler& null_sampler = res_cache.GetSampler(VideoCore::NULL_SURFACE_ID);
                if (instance.IsNullDescriptorSupported()) {
                    texture_writes.Add(texture_index, 0, vk::ImageView{}, null_sampler.Handle());
                } else {
                    Surface& null_surface = res_cache.GetSurface(VideoCore::NULL_SURFACE_ID);
                    texture_writes.Add(texture_index, 0, null_surface.ImageView(),
                                       null_sampler.Handle());
                }
                break;
            }
            }
            continue;
        }

        // Handle special tex0 configurations
        if (texture_index == 0) {
            switch (texture.config.type.Value()) {
            case TextureType::Shadow2D: {
                Surface& surface = res_cache.GetTextureSurface(texture);
                Sampler& sampler = res_cache.GetSampler(texture.config);
                surface.flags |= VideoCore::SurfaceFlagBits::ShadowSource;
                texture_writes.Add(texture_index, 0, surface.StorageView(), sampler.Handle());
                // After StorageView(): it can give the surface new images (EnsureShaderStorage).
                NoteBound(surface);
                continue;
            }
            case TextureType::ShadowCube: {
                BindShadowCube(texture);
                continue;
            }
            case TextureType::TextureCube: {
                BindTextureCube(texture);
                continue;
            }
            default:
                break;
            }
        }

        // Bind the texture provided by the rasterizer cache
        Surface& surface = res_cache.GetTextureSurface(texture);
        Sampler& sampler = res_cache.GetSampler(texture.config);
        NoteBound(surface);
        const vk::ImageView color_view = framebuffer->ImageView(SurfaceType::Color);
        const bool is_feedback_loop = color_view == surface.FramebufferView();
        std::optional<u32> reads;
#if defined(IOS) && defined(HAVE_LIBRETRO)
        if (is_feedback_loop && channel_reuse) {
            // A blend sharing the final sampler must see all destination components.
            // Even fallback draws must repair damage deferred by previous draws.
            reads = 15;
            // A sustained feedback stream can change channel use between adjacent draws.
            if (((draw_paths & LibRetro::IOSGame::StreamFeedback) ||
                 runtime.channel_gate.Probing()) &&
                !blend_destination_required && !Settings::values.custom_textures.GetValue() &&
                !Settings::values.dump_textures.GetValue()) {
                reads = FeedbackReads(regs, texture_index,
                                      pipeline_info.GetFinalColorWriteMask(instance));
            }
        }
#endif
        bool stream = false;
#if defined(IOS) && defined(HAVE_LIBRETRO)
        stream = (draw_paths & LibRetro::IOSGame::StreamFeedback) != 0;
#endif
        const vk::ImageView texture_view = is_feedback_loop
                                               ? surface.CopyImageView(std::nullopt, reads, stream)
                                               : surface.ImageView();
        texture_writes.Add(texture_index, 0, texture_view, sampler.Handle());
#if defined(IOS) && defined(HAVE_LIBRETRO)
        if (is_feedback_loop) {
            ++RewindBoxPerf::counters.fb_texture_requests;
            // Only reuse a full copy from the final unit: no later texture lookup can
            // upload, migrate, or otherwise change the source before blend binding.
            if (texture_index + 1 == pica_textures.size()) {
                last_feedback_surface = &surface;
                last_feedback_view = texture_view;
            }
        }
#endif
    }

    if (!blend_destination_required && (pipeline_info.state.blending.rgb_blend_emulation ||
                                        pipeline_info.state.blending.alpha_blend_emulation)) {
        RewindBoxPerf::counters.fb_blend_elided++;
    }
    if (blend_destination_required && framebuffer->color_id) {
        const Sampler& null_sampler = res_cache.GetSampler(VideoCore::NULL_SAMPLER_ID);
        Surface& color_surface = res_cache.GetSurface(framebuffer->color_id);
        // The min/max emulation shader uses texelFetch(tex_color,
        // ivec2(gl_FragCoord.xy), 0), never arbitrary texture coordinates.
        // Restrict only this destination-color snapshot, not guest texture feedback.
        const bool region_eligible = framebuffer->Samples() == 1 && framebuffer->color_level == 0;
        RewindBoxPerf::counters.fb_blend_requests++;
        vk::ImageView blend_view{};
#if defined(IOS) && defined(HAVE_LIBRETRO)
        if (last_feedback_surface == &color_surface && last_feedback_view) {
            blend_view = last_feedback_view;
            ++RewindBoxPerf::counters.fb_shared_blend;
        }
#endif
        if (!blend_view) {
            blend_view = color_surface.CopyImageView(region_eligible ? std::optional{scissor}
                                                                     : std::nullopt);
        }
        texture_writes.Add(3, 0, blend_view, null_sampler.Handle());
        NoteBound(color_surface);
    }
    CommitSet(DescriptorHeapType::Texture, texture_writes, last_texture_set);
}

void RasterizerVulkan::SyncUtilityTextures(const Framebuffer* framebuffer) {
    const bool shadow_writing = regs.framebuffer.IsShadowRendering();
    bool shadow_reading = regs.lighting.config0.enable_shadow;
    // Ensure the shadow-texture slot is actually enabled
    if (shadow_reading) {
        const u32 shadow_texture_unit = regs.lighting.config0.shadow_selector.Value();
        const auto shadow_texture = regs.texturing.GetTextures()[shadow_texture_unit];
        shadow_reading &= shadow_texture.enabled;
    }

    utility_writes.entries.clear();

    // Reading and writing are mutually exclusive
    assert(!(shadow_writing && shadow_reading));

    if (shadow_writing) {
        utility_writes.AddStorage(0, framebuffer->ImageView(SurfaceType::Color));
    } else if (shadow_reading) {
        const u32 shadow_texture_unit = regs.lighting.config0.shadow_selector.Value();
        const auto shadow_texture = regs.texturing.GetTextures()[shadow_texture_unit];
        Surface& shadow_surface = res_cache.GetTextureSurface(shadow_texture);
        utility_writes.AddStorage(0, shadow_surface.StorageView());
        NoteBound(shadow_surface);
    } else {
        if (instance.IsNullDescriptorSupported()) {
            utility_writes.AddStorage(0, vk::ImageView{});
        } else {
            Surface& null_surface = res_cache.GetSurface(VideoCore::NULL_SURFACE_ID);
            utility_writes.AddStorage(0, null_surface.StorageView());
        }
    }
    CommitSet(DescriptorHeapType::Utility, utility_writes, last_utility_set);
}

void RasterizerVulkan::CommitSet(DescriptorHeapType type, const SetWrites& writes,
                                 CachedSet& cached) {
    const u64 tick = scheduler.CurrentTick();
    if (cached.set && cached.tick == tick && cached.writes.entries == writes.entries) {
        pipeline_cache.Rebind(type, cached.set);
        RewindBoxPerf::counters.desc_reused++;
        return;
    }
    const vk::DescriptorSet set = pipeline_cache.Acquire(type);
    for (const SetWrites::Entry& entry : writes.entries) {
        if (entry.storage) {
            update_queue.AddStorageImage(set, entry.binding, entry.view);
        } else {
            update_queue.AddImageSampler(set, entry.binding, entry.array_index, entry.view,
                                         entry.sampler);
        }
    }
    cached.writes = writes;
    cached.set = set;
    cached.tick = tick;
}

void RasterizerVulkan::BindShadowCube(const Pica::TexturingRegs::FullTextureConfig& texture) {
    using CubeFace = Pica::TexturingRegs::CubeFace;
    auto info = Pica::Texture::TextureInfo::FromPicaRegister(texture.config, texture.format);
    constexpr std::array faces = {
        CubeFace::PositiveX, CubeFace::NegativeX, CubeFace::PositiveY,
        CubeFace::NegativeY, CubeFace::PositiveZ, CubeFace::NegativeZ,
    };

    Sampler& sampler = res_cache.GetSampler(texture.config);

    for (CubeFace face : faces) {
        const u32 binding = static_cast<u32>(face);
        info.physical_address = regs.texturing.GetCubePhysicalAddress(face);

        const VideoCore::SurfaceId surface_id = res_cache.GetTextureSurface(info);
        Surface& surface = res_cache.GetSurface(surface_id);
        surface.flags |= VideoCore::SurfaceFlagBits::ShadowSource;
        texture_writes.Add(0, binding, surface.StorageView(), sampler.Handle());
        NoteBound(surface); // after StorageView(), see SyncTextureUnits
    }
}

void RasterizerVulkan::BindTextureCube(const Pica::TexturingRegs::FullTextureConfig& texture) {
    using CubeFace = Pica::TexturingRegs::CubeFace;
    const VideoCore::TextureCubeConfig config = {
        .px = regs.texturing.GetCubePhysicalAddress(CubeFace::PositiveX),
        .nx = regs.texturing.GetCubePhysicalAddress(CubeFace::NegativeX),
        .py = regs.texturing.GetCubePhysicalAddress(CubeFace::PositiveY),
        .ny = regs.texturing.GetCubePhysicalAddress(CubeFace::NegativeY),
        .pz = regs.texturing.GetCubePhysicalAddress(CubeFace::PositiveZ),
        .nz = regs.texturing.GetCubePhysicalAddress(CubeFace::NegativeZ),
        .width = texture.config.width,
        .levels = texture.config.lod.max_level + 1,
        .format = texture.format,
    };

    Surface& surface = res_cache.GetTextureCube(config);
    Sampler& sampler = res_cache.GetSampler(texture.config);
    texture_writes.Add(0, 0, surface.ImageView(), sampler.Handle());
    NoteBound(surface);
}

void RasterizerVulkan::FlushAll() {
    res_cache.FlushAll();
}

void RasterizerVulkan::FlushRegion(PAddr addr, u32 size) {
    res_cache.FlushRegion(addr, size);
}

void RasterizerVulkan::InvalidateRegion(PAddr addr, u32 size) {
    res_cache.InvalidateRegion(addr, size);
}

void RasterizerVulkan::FlushAndInvalidateRegion(PAddr addr, u32 size) {
    res_cache.FlushRegion(addr, size);
    res_cache.InvalidateRegion(addr, size);
}

void RasterizerVulkan::ClearAll(bool flush) {
    res_cache.ClearAll(flush);
}

bool RasterizerVulkan::AccelerateDisplayTransfer(const Pica::DisplayTransferConfig& config) {
    RewindBoxPerf::counters.transfers++;
    return res_cache.AccelerateDisplayTransfer(config);
}

bool RasterizerVulkan::AccelerateTextureCopy(const Pica::DisplayTransferConfig& config) {
    return res_cache.AccelerateTextureCopy(config);
}

bool RasterizerVulkan::AccelerateFill(const Pica::MemoryFillConfig& config) {
    RewindBoxPerf::counters.fills++;
    return res_cache.AccelerateFill(config);
}

bool RasterizerVulkan::AccelerateDisplay(const Pica::FramebufferConfig& config,
                                         PAddr framebuffer_addr, u32 pixel_stride,
                                         ScreenInfo& screen_info) {
    if (framebuffer_addr == 0) [[unlikely]] {
        return false;
    }

    VideoCore::SurfaceParams src_params;
    src_params.addr = framebuffer_addr;
    src_params.width = std::min(config.width.Value(), pixel_stride);
    src_params.height = config.height;
    src_params.stride = pixel_stride;
    src_params.is_tiled = false;
    src_params.pixel_format = VideoCore::PixelFormatFromGPUPixelFormat(config.color_format);
    src_params.UpdateParams();

    const auto [src_surface_id, src_rect] =
        res_cache.GetSurfaceSubRect(src_params, VideoCore::ScaleMatch::Ignore, true);

    if (!src_surface_id) {
        return false;
    }

    Surface& src_surface = res_cache.GetSurface(src_surface_id);
    const u32 scaled_width = src_surface.GetScaledWidth();
    const u32 scaled_height = src_surface.GetScaledHeight();
    // RewindBox: the guest pixels each screen really shows (disp, disp_scale of the line): a
    // framebuffer the game wrote with the CPU is shown at 1x whatever the internal resolution.
    RewindBoxPerf::NoteDisplay(src_rect.GetWidth(), src_rect.GetHeight(), src_surface.res_scale);

    screen_info.texcoords = Common::Rectangle<f32>(
        (float)src_rect.bottom / (float)scaled_height, (float)src_rect.left / (float)scaled_width,
        (float)src_rect.top / (float)scaled_height, (float)src_rect.right / (float)scaled_width);

    screen_info.image_view = src_surface.ImageView();

    return true;
}

void RasterizerVulkan::MakeSoftwareVertexLayout() {
    constexpr std::array sizes = {4, 4, 2, 2, 2, 1, 4, 3};

    software_layout = VertexLayout{
        .binding_count = 1,
        .attribute_count = 8,
    };

    for (u32 i = 0; i < software_layout.binding_count; i++) {
        VertexBinding& binding = software_layout.bindings[i];
        binding.binding.Assign(i);
        binding.fixed.Assign(0);
        binding.byte_count.Assign(sizeof(HardwareVertex));
    }

    u32 offset = 0;
    for (u32 i = 0; i < 8; i++) {
        VertexAttribute& attribute = software_layout.attributes[i];
        attribute.binding.Assign(0);
        attribute.location.Assign(i);
        attribute.offset.Assign(offset);
        attribute.type.Assign(Pica::PipelineRegs::VertexAttributeFormat::FLOAT);
        attribute.size.Assign(sizes[i]);
        offset += sizes[i] * sizeof(float);
    }
}

void RasterizerVulkan::SyncAndUploadLUTsLF() {
    constexpr std::size_t max_size =
        sizeof(Common::Vec2f) * 256 * Pica::LightingRegs::NumLightingSampler +
        sizeof(Common::Vec2f) * 128; // fog

    if (!pica.lighting.lut_dirty && !pica.fog.lut_dirty) {
        return;
    }

    std::size_t bytes_used = 0;
    auto [buffer, offset, invalidate] = texture_lf_buffer.Map(max_size, sizeof(Common::Vec4f));

    if (invalidate) {
        pica.lighting.lut_dirty = pica.lighting.LutAllDirty;
        pica.fog.lut_dirty = true;
    }

    // Sync the lighting luts
    while (pica.lighting.lut_dirty) {
        u32 index = std::countr_zero(pica.lighting.lut_dirty);
        pica.lighting.lut_dirty &= ~(1 << index);

        Common::Vec2f* new_data = reinterpret_cast<Common::Vec2f*>(buffer + bytes_used);
        const auto& source_lut = pica.lighting.luts[index];
        for (u32 i = 0; i < source_lut.size(); i++) {
            new_data[i] = {source_lut[i].ToFloat(), source_lut[i].DiffToFloat()};
        }
        fs_data.lighting_lut_offset[index / 4][index % 4] =
            static_cast<int>((offset + bytes_used) / sizeof(Common::Vec2f));
        fs_data_dirty = true;
        bytes_used += source_lut.size() * sizeof(Common::Vec2f);
    }

    // Sync the fog lut
    if (pica.fog.lut_dirty) {
        Common::Vec2f* new_data = reinterpret_cast<Common::Vec2f*>(buffer + bytes_used);
        for (u32 i = 0; i < pica.fog.lut.size(); i++) {
            new_data[i] = {pica.fog.lut[i].ToFloat(), pica.fog.lut[i].DiffToFloat()};
        }
        fs_data.fog_lut_offset = static_cast<int>((offset + bytes_used) / sizeof(Common::Vec2f));
        fs_data_dirty = true;
        bytes_used += pica.fog.lut.size() * sizeof(Common::Vec2f);
        pica.fog.lut_dirty = false;
    }

    texture_lf_buffer.Commit(static_cast<u32>(bytes_used));
}

void RasterizerVulkan::SyncAndUploadLUTs() {
    const auto& proctex = pica.proctex;
    constexpr std::size_t max_size =
        sizeof(Common::Vec2f) * 128 * 3 + // proctex: noise + color + alpha
        sizeof(Common::Vec4f) * 256 +     // proctex
        sizeof(Common::Vec4f) * 256;      // proctex diff

    if (!pica.proctex.table_dirty) {
        return;
    }

    std::size_t bytes_used = 0;
    auto [buffer, offset, invalidate] = texture_buffer.Map(max_size, sizeof(Common::Vec4f));

    if (invalidate) {
        pica.proctex.table_dirty = pica.proctex.TableAllDirty;
    }

    // helper function for SyncProcTexNoiseLUT/ColorMap/AlphaMap
    const auto sync_proctex_value_lut =
        [&](const std::array<Pica::PicaCore::ProcTex::ValueEntry, 128>& lut, int& lut_offset) {
            Common::Vec2f* new_data = reinterpret_cast<Common::Vec2f*>(buffer + bytes_used);
            for (u32 i = 0; i < lut.size(); i++) {
                new_data[i] = {lut[i].ToFloat(), lut[i].DiffToFloat()};
            }
            lut_offset = static_cast<int>((offset + bytes_used) / sizeof(Common::Vec2f));
            fs_data_dirty = true;
            bytes_used += lut.size() * sizeof(Common::Vec2f);
        };

    // Sync the proctex noise lut
    if (pica.proctex.noise_lut_dirty) {
        sync_proctex_value_lut(proctex.noise_table, fs_data.proctex_noise_lut_offset);
    }

    // Sync the proctex color map
    if (pica.proctex.color_map_dirty) {
        sync_proctex_value_lut(proctex.color_map_table, fs_data.proctex_color_map_offset);
    }

    // Sync the proctex alpha map
    if (pica.proctex.alpha_map_dirty) {
        sync_proctex_value_lut(proctex.alpha_map_table, fs_data.proctex_alpha_map_offset);
    }

    // Sync the proctex lut
    if (pica.proctex.color_lut_dirty) {
        Common::Vec4f* new_data = reinterpret_cast<Common::Vec4f*>(buffer + bytes_used);
        for (u32 i = 0; i < proctex.color_table.size(); i++) {
            new_data[i] = proctex.color_table[i].ToVector() / 255.0f;
        }
        fs_data.proctex_lut_offset =
            static_cast<int>((offset + bytes_used) / sizeof(Common::Vec4f));
        fs_data_dirty = true;
        bytes_used += proctex.color_table.size() * sizeof(Common::Vec4f);
    }

    // Sync the proctex difference lut
    if (pica.proctex.color_diff_lut_dirty) {
        Common::Vec4f* new_data = reinterpret_cast<Common::Vec4f*>(buffer + bytes_used);
        for (u32 i = 0; i < proctex.color_diff_table.size(); i++) {
            new_data[i] = proctex.color_diff_table[i].ToVector() / 255.0f;
        }
        fs_data.proctex_diff_lut_offset =
            static_cast<int>((offset + bytes_used) / sizeof(Common::Vec4f));
        fs_data_dirty = true;
        bytes_used += proctex.color_diff_table.size() * sizeof(Common::Vec4f);
    }

    pica.proctex.table_dirty = 0;

    texture_buffer.Commit(static_cast<u32>(bytes_used));
}

void RasterizerVulkan::UploadUniforms(bool accelerate_draw) {
    const bool sync_vs_pica = accelerate_draw && pica.vs_setup.uniforms_dirty;
#if defined(IOS) && defined(HAVE_LIBRETRO)
    const u64 upload_tick = scheduler.CurrentTick();
    const auto [write_pica, write_vs, write_fs] =
        UniformUploadPlan::ForDraw(uniforms_initialized, uniform_last_use_tick, upload_tick,
                                   sync_vs_pica, vs_data_dirty, fs_data_dirty);
    if (!write_vs && !write_fs && !write_pica) {
        return;
    }
    const u32 full_size =
        uniform_size_aligned_vs_pica + uniform_size_aligned_vs + uniform_size_aligned_fs;
    const u32 dirty_size = (write_vs ? uniform_size_aligned_vs : 0) +
                           (write_fs ? uniform_size_aligned_fs : 0) +
                           (write_pica ? uniform_size_aligned_vs_pica : 0);
    auto [uniforms, offset, invalidate] =
        uniform_buffer.Map(dirty_size, uniform_buffer_alignment, full_size);
    u32 used_bytes = 0;
    const bool update_vs = write_vs || invalidate;
    const bool update_fs = write_fs || invalidate;
    const bool update_pica = write_pica || invalidate;
    if (update_vs) {
        std::memcpy(uniforms + used_bytes, &vs_data, sizeof(vs_data));
        pipeline_cache.UpdateRange(1, offset + used_bytes);
        vs_data_dirty = false;
        used_bytes += uniform_size_aligned_vs;
    }
    if (update_fs) {
        std::memcpy(uniforms + used_bytes, &fs_data, sizeof(fs_data));
        pipeline_cache.UpdateRange(2, offset + used_bytes);
        fs_data_dirty = false;
        used_bytes += uniform_size_aligned_fs;
    }
    if (update_pica) {
        VSPicaUniformData vs_uniforms;
        vs_uniforms.SetFromRegs(pica.vs_setup);
        std::memcpy(uniforms + used_bytes, &vs_uniforms, sizeof(vs_uniforms));
        pipeline_cache.UpdateRange(0, offset + used_bytes);
        pica.vs_setup.uniforms_dirty = false;
        used_bytes += uniform_size_aligned_vs_pica;
    }
    uniform_buffer.Commit(used_bytes);
    const auto watch = uniform_buffer.LastCommitWatch();
    if (update_pica) {
        uniform_watches[0] = watch;
    }
    if (update_vs) {
        uniform_watches[1] = watch;
    }
    if (update_fs) {
        uniform_watches[2] = watch;
    }
    uniforms_initialized = true;
    // Every live binding is already protected through upload_tick. The post-draw
    // check still extends their watches if Map or vertex setup caused a flush.
    uniform_last_use_tick = upload_tick;
#else
    if (!sync_vs_pica && !vs_data_dirty && !fs_data_dirty) {
        return;
    }

    const u32 uniform_size =
        uniform_size_aligned_vs_pica + uniform_size_aligned_vs + uniform_size_aligned_fs;
    auto [uniforms, offset, invalidate] =
        uniform_buffer.Map(uniform_size, uniform_buffer_alignment);

    u32 used_bytes = 0;

    if (vs_data_dirty || invalidate) {
        std::memcpy(uniforms + used_bytes, &vs_data, sizeof(vs_data));
        pipeline_cache.UpdateRange(1, offset + used_bytes);
        vs_data_dirty = false;
        used_bytes += uniform_size_aligned_vs;
    }

    if (fs_data_dirty || invalidate) {
        std::memcpy(uniforms + used_bytes, &fs_data, sizeof(fs_data));
        pipeline_cache.UpdateRange(2, offset + used_bytes);
        fs_data_dirty = false;
        used_bytes += uniform_size_aligned_fs;
    }

    if (sync_vs_pica || invalidate) {
        VSPicaUniformData vs_uniforms;
        vs_uniforms.SetFromRegs(pica.vs_setup);
        std::memcpy(uniforms + used_bytes, &vs_uniforms, sizeof(vs_uniforms));
        pipeline_cache.UpdateRange(0, offset + used_bytes);
        pica.vs_setup.uniforms_dirty = false;
        used_bytes += uniform_size_aligned_vs_pica;
    }

    uniform_buffer.Commit(used_bytes);
#endif
}

bool RasterizerVulkan::DiskResourcesLoadCrashed(u64 title_id) {
    return pipeline_cache.LoadCacheCrashed(title_id);
}

void RasterizerVulkan::SwitchDiskResources(u64 title_id) {
#if defined(IOS) && defined(HAVE_LIBRETRO)
    ConfigureDrawPaths(title_id);
#endif
    std::atomic_bool stop_loading = false;

    if (switch_disk_resources_callback) {
        switch_disk_resources_callback(VideoCore::LoadCallbackStage::Prepare, 0, 0, "");
    }

    pipeline_cache.SetAccurateMul(accurate_mul);
    pipeline_cache.SwitchCache(title_id, stop_loading, switch_disk_resources_callback);

    if (switch_disk_resources_callback) {
        switch_disk_resources_callback(VideoCore::LoadCallbackStage::Complete, 0, 0, "");
    }
}

} // namespace Vulkan
