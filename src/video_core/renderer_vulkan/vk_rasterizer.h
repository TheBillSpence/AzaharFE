// Copyright 2022-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include "video_core/rasterizer_accelerated.h"
#if defined(IOS) && defined(HAVE_LIBRETRO)
#include "video_core/renderer_vulkan/ios_draw_reduction.h"
#endif
#include "video_core/renderer_vulkan/vk_descriptor_update_queue.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_render_manager.h"
#include "video_core/renderer_vulkan/vk_stream_buffer.h"
#include "video_core/renderer_vulkan/vk_texture_runtime.h"

namespace Frontend {
class EmuWindow;
}

namespace VideoCore {
class CustomTexManager;
class RendererBase;
} // namespace VideoCore

namespace Pica {
struct DisplayTransferConfig;
struct MemoryFillConfig;
struct FramebufferConfig;
} // namespace Pica

namespace Vulkan {

struct ScreenInfo;

class Instance;
class Scheduler;
class RenderManager;

class RasterizerVulkan : public VideoCore::RasterizerAccelerated {
public:
    explicit RasterizerVulkan(Memory::MemorySystem& memory, Pica::PicaCore& pica,
                              VideoCore::CustomTexManager& custom_tex_manager,
                              VideoCore::RendererBase& renderer, Frontend::EmuWindow& emu_window,
                              const Instance& instance, Scheduler& scheduler,
                              RenderManager& renderpass_cache, DescriptorUpdateQueue& update_queue,
                              u32 image_count);
    ~RasterizerVulkan() override;

    void TickFrame();
    void LoadDefaultDiskResources(const std::atomic_bool& stop_loading,
                                  const VideoCore::DiskResourceLoadCallback& callback) override;

    void DrawTriangles() override;
    void FlushAll() override;
    void FlushRegion(PAddr addr, u32 size) override;
    void InvalidateRegion(PAddr addr, u32 size) override;
    void FlushAndInvalidateRegion(PAddr addr, u32 size) override;
    void ClearAll(bool flush) override;
    bool AccelerateDisplayTransfer(const Pica::DisplayTransferConfig& config) override;
    bool AccelerateTextureCopy(const Pica::DisplayTransferConfig& config) override;
    bool AccelerateFill(const Pica::MemoryFillConfig& config) override;
    bool AccelerateDisplay(const Pica::FramebufferConfig& config, PAddr framebuffer_addr,
                           u32 pixel_stride, ScreenInfo& screen_info);
    bool AccelerateDrawBatch(bool is_indexed) override;
    void SetDrawCover(const DrawCover& cover) override {
        draw_cover = cover;
    }
    bool WantsDrawCover() const override;

    /// Switches the disk resources to the specified title
    void SwitchDiskResources(u64 title_id) override;

    bool DiskResourcesLoadCrashed(u64 title_id) override;

private:
    /// Syncs pipeline state from PICA registers
    void SyncDrawState();

    /// Syncs and uploads the lighting, fog and proctex LUTs
    void SyncAndUploadLUTs();
    void SyncAndUploadLUTsLF();

    /// Syncs all enabled PICA texture units
    void SyncTextureUnits(const Framebuffer* framebuffer, Common::Rectangle<u32> scissor,
                          u32 sampled_units);

    /// Syncs all utility textures in the fragment shader.
    void SyncUtilityTextures(const Framebuffer* framebuffer);

    /// Binds the PICA shadow cube required for shadow mapping
    void BindShadowCube(const Pica::TexturingRegs::FullTextureConfig& texture);

    /// Binds a texture cube to texture unit 0
    void BindTextureCube(const Pica::TexturingRegs::FullTextureConfig& texture);

    /// RewindBox: descriptor writes of the draw being prepared, for one descriptor set.
    struct SetWrites {
        struct Entry {
            vk::ImageView view{};
            vk::Sampler sampler{};
            u8 binding{};
            u8 array_index{};
            bool storage{};
            bool operator==(const Entry&) const = default;
        };
        boost::container::static_vector<Entry, 16> entries;
        void Add(u8 binding, u8 array_index, vk::ImageView view, vk::Sampler sampler) {
            entries.push_back(Entry{view, sampler, binding, array_index, false});
        }
        void AddStorage(u8 binding, vk::ImageView view) {
            entries.push_back(Entry{view, {}, binding, 0, true});
        }
    };
    /// RewindBox: the last set taken from a heap, its writes and the submission it belongs to.
    struct CachedSet {
        SetWrites writes;
        vk::DescriptorSet set{};
        u64 tick{};
    };

    /// RewindBox: binds a set holding `writes`: the cached one when it holds the same writes and
    /// belongs to the current submission, a new one written with them otherwise.
    void CommitSet(DescriptorHeapType type, const SetWrites& writes, CachedSet& cached);

    /// Upload the uniform blocks to the uniform buffer object
    void UploadUniforms(bool accelerate_draw);

    /// Generic draw function for DrawTriangles and AccelerateDrawBatch
    bool Draw(bool accelerate, bool is_indexed);

    /// Internal implementation for AccelerateDrawBatch
    bool AccelerateDrawBatchInternal(bool is_indexed, bool required);

    /// Setup index array for AccelerateDrawBatch
    bool SetupIndexArray();

    /// Setup vertex array for AccelerateDrawBatch
    void SetupVertexArray();

    /// Setup the fixed attribute emulation in vulkan
    void SetupFixedAttribs(bool reuse);
#if defined(IOS) && defined(HAVE_LIBRETRO)
    void ConfigureDrawPaths(u64 program_id);
#endif

    /// Setup vertex shader for AccelerateDrawBatch
    bool SetupVertexShader();

    /// Setup geometry shader for AccelerateDrawBatch
    bool SetupGeometryShader();

    /// Creates the vertex layout struct used for software shader pipelines
    void MakeSoftwareVertexLayout();

    /// RewindBox: true while the render pass of the last draw with both targets is open and
    /// the registers still name those targets.
    [[nodiscard]] bool KeepsTargets() const;

    /// RewindBox: the draw being prepared binds `surface` (RenderManager::NoteBound).
    void NoteBound(const Surface& surface);

private:
    const Instance& instance;
    Scheduler& scheduler;
    RenderManager& renderpass_cache;
    DescriptorUpdateQueue& update_queue;
    PipelineCache pipeline_cache;
    TextureRuntime runtime;
    RasterizerCache res_cache;

    VertexLayout software_layout;
    std::array<u32, 16> binding_offsets{};
    std::array<bool, 16> enable_attributes{};
    std::array<vk::Buffer, 16> vertex_buffers;
    VertexArrayInfo vertex_info;
    PipelineInfo pipeline_info{};
    bool blend_destination_required = false;

    StreamBuffer stream_buffer;     ///< Vertex+Index buffer
    StreamBuffer uniform_buffer;    ///< Uniform buffer
    StreamBuffer texture_buffer;    ///< Texture buffer
    StreamBuffer texture_lf_buffer; ///< Texture Light-Fog buffer
    vk::UniqueBufferView texture_lf_view;
    vk::UniqueBufferView texture_rg_view;
    vk::UniqueBufferView texture_rgba_view;
    vk::DeviceSize uniform_buffer_alignment;
    u32 uniform_size_aligned_vs_pica;
    u32 uniform_size_aligned_vs;
    u32 uniform_size_aligned_fs;
#if defined(IOS) && defined(HAVE_LIBRETRO)
    // Indices into the current uniform ring generation, one per binding.
    std::array<std::size_t, 3> uniform_watches{};
    bool uniforms_initialized = false;
    u64 uniform_last_use_tick = 0;
    bool channel_reuse = false;
    unsigned draw_paths{};
    IOSDraw::Materials materials;
    IOSDraw::Upload<17 * 16> fixed_upload;
    std::array<IOSDraw::Upload<4096>, 8> index_uploads{};
#endif
    bool async_shaders{false};
    bool async_frame_dispatch{false};
    /// RewindBox: coverage of the next accelerated draw (PicaCore), taken by AccelerateDrawBatch.
    DrawCover draw_cover{};
    DrawCover pending_cover{};

    /// RewindBox (tiled GPUs): targets of the last draw that had both a color and a
    /// depth-stencil attachment (see Draw).
    struct KeptTargets {
        vk::Framebuffer framebuffer{};
        PAddr color_addr{};
        PAddr depth_addr{};
        u32 color_format{};
        u32 depth_format{};
        u32 width{};
        u32 height{};
    } kept_targets{};

    /// RewindBox: guest targets of the last draw (WantsDrawCover: same targets continue its pass).
    struct PassTargets {
        PAddr color_addr{};
        PAddr depth_addr{};
        u32 color_format{};
        u32 depth_format{};
        u32 width{};
        u32 height{};
        bool operator==(const PassTargets&) const = default;
    } pass_targets{};

    /// RewindBox: frames since the start (TickFrame), for Surface::stencil_write_frame.
    u64 frame_counter{1};

    /// RewindBox: descriptor writes of the draw being prepared and the last set of each heap.
    SetWrites texture_writes;
    SetWrites utility_writes;
    CachedSet last_texture_set;
    CachedSet last_utility_set;

    /// RewindBox: images bound by the draw being prepared (textures, shadow maps).
    boost::container::static_vector<vk::Image, 32> draw_bound;
};

} // namespace Vulkan
