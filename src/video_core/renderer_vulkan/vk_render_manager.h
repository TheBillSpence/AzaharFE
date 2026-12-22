// Copyright 2024-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <algorithm>
#include <bit>
#include <functional>
#include <mutex>
#include <span>
#include <vector>
#include <boost/container/static_vector.hpp>

#include "common/math_util.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace VideoCore {
enum class PixelFormat : u32;
}

namespace Vulkan {

class Instance;
class Scheduler;
class Framebuffer;

struct RenderPass {
    vk::Framebuffer framebuffer;
    vk::RenderPass render_pass;
    vk::Rect2D render_area;
    std::array<vk::ClearValue, 2> clears;
    u32 do_clear;

    bool operator==(const RenderPass& other) const noexcept {
        return std::tie(framebuffer, render_pass, render_area, do_clear) ==
                   std::tie(other.framebuffer, other.render_pass, other.render_area,
                            other.do_clear) &&
               std::memcmp(&clears, &other.clears, sizeof(clears)) == 0;
    }
};

/// A whole-image or explicitly bounded clear (level 0, layer 0, one sample)
/// held back until the next command, see RenderManager::DeferClear.
struct DeferredClear {
    vk::Image image;
    vk::ImageAspectFlags aspect;
    /// Stages and accesses of the image before the clear (Surface::PipelineStageFlags/AccessFlags).
    vk::PipelineStageFlags pipeline_flags;
    vk::AccessFlags src_access;
    vk::ClearValue value;
    u32 width;
    u32 height;
    // Only bounded clears have a fallback command. Its captures must own their data.
    vk::Rect2D rect{};
    std::function<void(vk::CommandBuffer)> partial_command{};
};

/// RewindBox: how the next draw's render pass treats the stencil plane of its D24S8 target.
struct StencilPlan {
    bool virtual_plane{}; ///< the plane holds `value` everywhere: clear it on load
    bool store{};         ///< store it at the end (a draw writes it, or wrote it lately)
    bool writes{};        ///< this draw writes the stencil
    u8 value{};
};

/// RewindBox: the first draw of a pass about to begin overwrites part of its targets everywhere
/// in `rect` (framebuffer pixels): the old contents need not be loaded (clear by draw).
struct PassCover {
    bool color{};         ///< every colour channel written, unblended, no discard: DONT_CARE
    bool depth{};         ///< depth written everywhere, no clipping possible: DONT_CARE
    bool depth_clear{};   ///< depth written everywhere with `depth_value`: CLEAR to it
    bool stencil_clear{}; ///< stencil written everywhere with `stencil_value`: CLEAR to it
    bool color_clear{};   ///< colour written everywhere with `color_value`: CLEAR to it
    std::array<float, 4> color_value{};
    bool whole_images_only{}; ///< untrimmed passes only (MoltenVK on a non-Apple GPU)
    float depth_value{};
    u8 stencil_value{};
    Common::Rectangle<u32> rect{};

    [[nodiscard]] bool Any() const noexcept {
        return color || color_clear || depth || depth_clear || stencil_clear;
    }
};

class RenderManager {
    static constexpr u32 NumColorFormats = static_cast<u32>(VideoCore::PixelFormat::NumColorFormat);
    static constexpr u32 NumDepthFormats = static_cast<u32>(VideoCore::PixelFormat::NumDepthFormat);
    static constexpr size_t MaxSamples = 16;
    static_assert(std::has_single_bit(MaxSamples));

public:
    explicit RenderManager(const Instance& instance, Scheduler& scheduler);
    ~RenderManager();

    /// Begins a new renderpass with the provided framebuffer as render target.
    /// RewindBox: `render_rect` is the render area (the rectangle of the targets, see
    /// RasterizerVulkan::Draw), clamped to the framebuffer.
    /// RewindBox: `draw_rect` is the draw rectangle of the draw beginning or continuing the pass
    /// (a pass may begin on the extent its draws reached before, see TrimEntry).
    /// RewindBox: `cover` lets a pass that begins drop the loads its first draw makes useless.
    void BeginRendering(const Framebuffer* framebuffer, Common::Rectangle<u32> render_rect,
                        const StencilPlan& stencil = {}, Common::Rectangle<u32> draw_rect = {},
                        const PassCover& cover = {});

    /// Begins a new renderpass with the provided render state.
    void BeginRendering(const RenderPass& new_pass);

    /// RewindBox: a render pass is open (a draw on its targets continues it).
    [[nodiscard]] bool PassOpen() const noexcept {
        return static_cast<bool>(pass.render_pass);
    }

    /// Exits from any currently active renderpass instance
    void EndRendering();

    /// RewindBox: a draw of the open render pass covers `rect` (scaled pixels, either vertical
    /// order). Their union is counted when the pass ends (drawn_mpx), to compare with its render
    /// area: Metal loads and stores every tile of the render area, drawn or not.
    void NoteDraw(const Common::Rectangle<u32>& rect) noexcept {
        drawn_x0 = std::min(drawn_x0, std::min(rect.left, rect.right));
        drawn_x1 = std::max(drawn_x1, std::max(rect.left, rect.right));
        drawn_y0 = std::min(drawn_y0, std::min(rect.top, rect.bottom));
        drawn_y1 = std::max(drawn_y1, std::max(rect.top, rect.bottom));
    }

    /// RewindBox: true while any render pass is open.
    [[nodiscard]] bool IsAnyRendering() const noexcept {
        return static_cast<bool>(pass.render_pass);
    }

    /// RewindBox: true while the render pass of `framebuffer` is open.
    [[nodiscard]] bool IsRendering(vk::Framebuffer framebuffer) const noexcept {
        return pass.render_pass && pass.framebuffer == framebuffer;
    }

    /// RewindBox: true while a render pass is open with `image` as one of its attachments.
    [[nodiscard]] bool RendersInto(vk::Image image) const noexcept {
        return pass.render_pass && std::find(images.begin(), images.end(), image) != images.end();
    }

    /// RewindBox: a draw of the open render pass binds `bound` (textures, shadow maps).
    void NoteBound(std::span<const vk::Image> bound) {
        for (const vk::Image image : bound) {
            if (std::find(bound_images.begin(), bound_images.end(), image) == bound_images.end()) {
                bound_images.push_back(image);
            }
        }
    }

    /// RewindBox: true while a game render pass is open whose draws never bound `image` and which
    /// does not render into it: a transfer into it can run in the pass's prologue instead
    /// (Scheduler::AppendToPrologue), every draw seeing the same texels.
    [[nodiscard]] bool CanHoist(vk::Image image) const noexcept {
        return pass.render_pass && prologue_open &&
               std::find(images.begin(), images.end(), image) == images.end() &&
               std::find(bound_images.begin(), bound_images.end(), image) == bound_images.end();
    }

    /// RewindBox (tiled GPUs): holds back a clear of the whole of an image, asked while no
    /// render pass is open. The next render pass that begins on a framebuffer of the same extent
    /// with that image as an attachment takes it as the attachment's load operation: the image
    /// is then neither written once by the clear nor read back by the render pass, which at a
    /// high internal resolution is most of a frame's memory traffic on a GPU that renders in
    /// tiles (Apple through MoltenVK). Any other command first records the clear as before
    /// (Scheduler's before-record callback), so the order of the GPU work does not change.
    void DeferClear(const DeferredClear& clear);

    /// A held clear of `image` (level 0, layer 0), nullptr when none.
    /// No command touching the image has been recorded since that clear was asked: the image
    /// has a uniform value only for a whole-image clear. The pointer is valid until the
    /// next call that changes the held clears.
    [[nodiscard]] const DeferredClear* FindDeferredClear(vk::Image image) const noexcept;

    /// RewindBox: drops the held clear of `image`, for a transfer that writes every pixel of its
    /// level 0, layer 0 (what the clear would have written) before anything reads it. False when
    /// none was held.
    bool DiscardDeferredClear(vk::Image image);

    /// RewindBox: records the deferred clears no render pass took, as separate clears.
    void FlushDeferredClears();

    /// RewindBox: records the held clears of `touched` only, before a command outside any render
    /// pass that reads or writes those images (Scheduler::RecordIndependent). The clears of other
    /// images keep waiting for the render pass that takes them as its load operation.
    void FlushDeferredClears(std::span<const vk::Image> touched);

    /// Returns the renderpass associated with the color-depth format pair
    vk::RenderPass GetRenderpass(VideoCore::PixelFormat color, VideoCore::PixelFormat depth,
                                 bool is_clear, u8 sample_count = 1);

private:
    /// RewindBox: one-sample render pass of the pair whose attachments selected by `clear_mask`
    /// (bit 0 color, bit 1 depth-stencil) are cleared on load, the others loaded.
    vk::RenderPass GetRenderpassWithClears(VideoCore::PixelFormat color,
                                           VideoCore::PixelFormat depth, u32 clear_mask);

    /// RewindBox: begins `new_pass` on `framebuffer` taking the deferred clears of its
    /// attachments; false, having recorded nothing, when none applies.
    bool BeginRenderingWithClears(const Framebuffer* framebuffer, const RenderPass& new_pass,
                                  const StencilPlan& stencil);

    /// RewindBox: begins `new_pass` clearing the virtual stencil plane on load, on `begin_fb`
    /// and `begin_area` (the whole pass or its trimmed extent).
    void BeginRenderingVirtualStencil(const Framebuffer* framebuffer, const RenderPass& new_pass,
                                      const StencilPlan& stencil, vk::Framebuffer begin_fb,
                                      vk::Rect2D begin_area, u32 cover_mode = 0,
                                      const std::array<vk::ClearValue, 2>& cover_clears = {});

    /// RewindBox: one-sample render pass whose depth-stencil attachment clears its stencil on load
    /// (`store_stencil`: stored or not); `clear_mask` as GetRenderpassWithClears.
    vk::RenderPass GetRenderpassStencilClear(VideoCore::PixelFormat color,
                                             VideoCore::PixelFormat depth, u32 clear_mask,
                                             bool store_stencil);

    /// RewindBox: one-sample render pass whose colour (`mode` bit 0) or depth (bit 1) is not
    /// loaded, or whose depth (bit 2), stencil (bit 3) or colour (bit 4) is cleared; otherwise
    /// loaded. Everything stored but the stencil with bit 5.
    vk::RenderPass GetRenderpassCover(VideoCore::PixelFormat color, VideoCore::PixelFormat depth,
                                      u32 mode);

    /// RewindBox: records one held clear as a separate clear command.
    void RecordDeferredClear(const DeferredClear& clear);

    /// RewindBox: records the prologue of the game render pass about to begin (Scheduler).
    void RecordPrologue();

    /// Creates a renderpass configured appropriately and stores it in cached_renderpasses
    vk::UniqueRenderPass CreateRenderPass(vk::Format color, vk::Format depth,
                                          vk::AttachmentLoadOp load_op) const;

    /// Same, with a load operation for each attachment.
    vk::UniqueRenderPass CreateRenderPass(vk::Format color, vk::Format depth,
                                          vk::AttachmentLoadOp color_load_op,
                                          vk::AttachmentLoadOp depth_load_op) const;

    /// Same, with the stencil operations of the depth-stencil attachment.
    vk::UniqueRenderPass CreateRenderPass(vk::Format color, vk::Format depth,
                                          vk::AttachmentLoadOp color_load_op,
                                          vk::AttachmentLoadOp depth_load_op,
                                          vk::AttachmentLoadOp stencil_load_op,
                                          vk::AttachmentStoreOp stencil_store_op) const;

    /// Creates an MSAA renderpass configured appropriately and stores it in cached_renderpasses
    vk::UniqueRenderPass CreateRenderPassMSAA(vk::Format color, vk::Format depth,
                                              vk::AttachmentLoadOp load_op,
                                              vk::SampleCountFlagBits sample_count) const;

private:
    const Instance& instance;
    Scheduler& scheduler;
    // Last index: attachments cleared on load, bit 0 color, bit 1 depth-stencil (3: is_clear).
    // RewindBox: framebuffer and area of the last render pass that ended (resumed counter).
    vk::Framebuffer last_framebuffer{};
    vk::Rect2D last_area{};
    // RewindBox: the open render pass does not store the stencil plane of its D24S8 target.
    bool stencil_dropped{};
    // RewindBox: extent reached by the draws of the last passes on a framebuffer and target
    // rectangle begun by a draw of the same rectangle (right and top edges; only grows), and the
    // extent of the open pass when trimmed (0: whole area).
    struct TrimEntry {
        vk::Framebuffer framebuffer{};
        vk::Rect2D area{};
        u32 first_right{};
        u32 first_top{};
        u32 width{};
        u32 height{};
    };
    // RewindBox: right and top edges of the draw that began the open pass (TrimEntry key).
    u32 pass_first_right{};
    u32 pass_first_top{};
    std::array<TrimEntry, 32> trim_history{};
    u32 trim_next{};
    u32 trim_width{};
    u32 trim_height{};
    vk::UniqueRenderPass stencil_renderpasses[NumColorFormats + 1][NumDepthFormats + 1][4][2];
    vk::UniqueRenderPass cover_renderpasses[NumColorFormats + 1][NumDepthFormats + 1][64];
    vk::UniqueRenderPass cached_renderpasses[NumColorFormats + 1][NumDepthFormats + 1]
                                            [std::bit_width(MaxSamples)][4];
    std::mutex cache_mutex;
    std::array<vk::Image, 4> images;
    std::array<vk::ImageAspectFlags, 4> aspects;
    bool shadow_rendering{};
    RenderPass pass{};
    u32 num_draws{};
    // RewindBox: union of the draw rectangles of the open render pass (NoteDraw).
    u32 drawn_x0{~0u};
    u32 drawn_y0{~0u};
    u32 drawn_x1{};
    u32 drawn_y1{};
    boost::container::static_vector<DeferredClear, 4> deferred_clears;
    // RewindBox: images bound by the draws of the open render pass (NoteBound), and whether it
    // recorded a prologue (game render passes).
    std::vector<vk::Image> bound_images;
    bool prologue_open{};
};

} // namespace Vulkan
