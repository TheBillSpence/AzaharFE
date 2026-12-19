// Copyright 2024-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <limits>
#include <boost/container/static_vector.hpp>
#include "common/assert.h"
#include "video_core/rasterizer_cache/pixel_format.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_render_manager.h"
#include "video_core/renderer_vulkan/vk_rewindbox_perf.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_texture_runtime.h"

namespace Vulkan {

constexpr u32 MinDrawsToFlush = 20;

using VideoCore::PixelFormat;
using VideoCore::SurfaceType;

RenderManager::RenderManager(const Instance& instance, Scheduler& scheduler)
    : instance{instance}, scheduler{scheduler} {
    scheduler.RegisterBeforeRecord([this] { FlushDeferredClears(); });
}

RenderManager::~RenderManager() {
    scheduler.CancelBeforeRecord();
    scheduler.RegisterBeforeRecord({});
}

void RenderManager::BeginRendering(const Framebuffer* framebuffer,
                                   Common::Rectangle<u32> render_rect,
                                   const StencilPlan& stencil, Common::Rectangle<u32> draw_rect,
                                   const PassCover& cover) {
    // RewindBox (tiled GPUs): the render area is the rectangle of the targets, the whole
    // framebuffer when they fill it, instead of the draw rectangle (which stays the scissor of
    // each draw). A draw with another viewport into the same targets then continues the open
    // render pass instead of ending it, which would store and reload every attachment, and the
    // load operation of a deferred clear covers the whole image.
    const u32 right = std::min(render_rect.right, framebuffer->Width());
    const u32 top = std::min(render_rect.top, framebuffer->Height());
    const u32 left = std::min(render_rect.left, right);
    const u32 bottom = std::min(render_rect.bottom, top);
    const vk::Rect2D render_area = {
        .offset{
            .x = static_cast<s32>(left),
            .y = static_cast<s32>(bottom),
        },
        .extent{
            .width = right - left,
            .height = top - bottom,
        },
    };
    const RenderPass new_pass = {
        .framebuffer = framebuffer->Handle(),
        .render_pass = framebuffer->RenderPass(),
        .render_area = render_area,
        .clears = {},
        .do_clear = false,
    };
    const u32 draw_right = std::max(draw_rect.left, draw_rect.right);
    const u32 draw_top = std::max(draw_rect.top, draw_rect.bottom);
    const auto find_trim = [this](const RenderPass& key, u32 first_right,
                                  u32 first_top) -> TrimEntry* {
        for (TrimEntry& entry : trim_history) {
            if (entry.framebuffer == key.framebuffer && entry.area == key.render_area &&
                entry.first_right == first_right && entry.first_top == first_top) {
                return &entry;
            }
        }
        return nullptr;
    };
    if (pass == new_pass) [[likely]] {
        const bool fits = trim_width == 0 || (draw_right <= trim_width && draw_top <= trim_height);
        if (fits && !(stencil_dropped && stencil.writes)) {
            num_draws++;
            return;
        }
        if (!fits) {
            // RewindBox: a draw reaches beyond the trimmed extent: the pass begins again on the
            // whole area, and this framebuffer and rectangle are no longer trimmed.
            RewindBoxPerf::counters.trim_splits++;
            if (TrimEntry* entry = find_trim(new_pass, pass_first_right, pass_first_top)) {
                entry->width = right;
                entry->height = top;
            }
        } else {
            // RewindBox: a draw writes the stencil of a pass begun without storing it. Nothing has
            // written the plane yet: a new pass clears it to the same value again and stores it.
            RewindBoxPerf::counters.stencil_splits++;
        }
    }
    // The open render pass ends with the barriers of its own attachments, not of the next ones.
    EndRendering();
    if (last_framebuffer == new_pass.framebuffer && last_area == new_pass.render_area) {
        RewindBoxPerf::counters.resumed++;
    }
    images = framebuffer->Images();
    aspects = framebuffer->Aspects();
    shadow_rendering = framebuffer->shadow_rendering;
    pass_first_right = draw_right;
    pass_first_top = draw_top;
    if (!deferred_clears.empty() && BeginRenderingWithClears(framebuffer, new_pass, stencil)) {
        RewindBoxPerf::NoteRenderArea(trim_width ? trim_width : render_area.extent.width,
                                      trim_width ? trim_height : render_area.extent.height);
        return;
    }
    // RewindBox: begin on the extent the draws of this framebuffer and rectangle reached before.
    vk::Framebuffer begin_fb = new_pass.framebuffer;
    vk::Rect2D begin_area = render_area;
    if (draw_right && draw_top && framebuffer->Samples() == 1 && !framebuffer->shadow_rendering &&
        !(stencil.virtual_plane && (stencil.store || stencil.writes))) {
        if (const TrimEntry* entry = find_trim(new_pass, draw_right, draw_top)) {
            const u32 width = std::min(std::max({entry->width, draw_right, left + 1}), right);
            const u32 height = std::min(std::max({entry->height, draw_top, bottom + 1}), top);
            if (width < right || height < top) {
                if (const auto trimmed_fb = framebuffer->Trimmed(width, height)) {
                    trim_width = width;
                    trim_height = height;
                    begin_fb = trimmed_fb;
                    begin_area.extent.width = width - left;
                    begin_area.extent.height = height - bottom;
                    RewindBoxPerf::counters.trimmed++;
                    RewindBoxPerf::counters.trim_pixels +=
                        u64{render_area.extent.width} * render_area.extent.height -
                        u64{begin_area.extent.width} * begin_area.extent.height;
                }
            }
        }
    }
    RewindBoxPerf::NoteRenderArea(begin_area.extent.width, begin_area.extent.height);
    // RewindBox: the draw beginning the pass overwrites its whole area (clear by draw): the
    // attachments it replaces are not loaded. MoltenVK honours the load action only when the
    // render area is the whole framebuffer (otherwise it loads), so only then.
    u32 cover_mode = 0;
    std::array<vk::ClearValue, 2> cover_clears{};
    {
        const u32 begin_right = static_cast<u32>(begin_area.offset.x) + begin_area.extent.width;
        const u32 begin_top = static_cast<u32>(begin_area.offset.y) + begin_area.extent.height;
        const bool whole_fb = begin_area.offset.x == 0 && begin_area.offset.y == 0 &&
                              (trim_width ? (begin_right == trim_width && begin_top == trim_height)
                                          : (begin_right == framebuffer->Width() &&
                                             begin_top == framebuffer->Height()));
        if (cover.Any() && whole_fb && framebuffer->Samples() == 1 &&
            !framebuffer->shadow_rendering && !(cover.whole_images_only && trim_width) &&
            cover.rect.left <= static_cast<u32>(begin_area.offset.x) &&
            cover.rect.bottom <= static_cast<u32>(begin_area.offset.y) &&
            cover.rect.right >= begin_right && cover.rect.top >= begin_top) {
            const VideoCore::PixelFormat color_format =
                framebuffer->Format(VideoCore::SurfaceType::Color);
            const VideoCore::PixelFormat depth_format =
                framebuffer->Format(VideoCore::SurfaceType::Depth);
            const bool has_color = color_format != VideoCore::PixelFormat::Invalid;
            const bool has_depth = depth_format != VideoCore::PixelFormat::Invalid;
            const bool drop_color = has_color && cover.color;
            const bool clear_color = has_color && !cover.color && cover.color_clear;
            const bool drop_depth = has_depth && cover.depth;
            const bool clear_depth = has_depth && !cover.depth && cover.depth_clear;
            // A virtual stencil plane keeps its own clear (BeginRenderingVirtualStencil).
            const bool clear_stencil = depth_format == VideoCore::PixelFormat::D24S8 &&
                                       cover.stencil_clear && !stencil.virtual_plane;
            cover_mode = (drop_color ? 1u : 0u) | (drop_depth ? 2u : 0u) |
                         (clear_depth ? 4u : 0u) | (clear_stencil ? 8u : 0u) |
                         (clear_color ? 16u : 0u);
            if (clear_color) {
                cover_clears[0].color = vk::ClearColorValue{cover.color_value};
            }
            cover_clears[has_color ? 1 : 0].depthStencil = vk::ClearDepthStencilValue{
                .depth = cover.depth_value,
                .stencil = cover.stencil_value,
            };
            if (cover_mode) {
                auto& c = RewindBoxPerf::counters;
                c.cover_color += (drop_color || clear_color) ? 1 : 0;
                c.cover_depth += (drop_depth || clear_depth) ? 1 : 0;
                c.cover_stencil += clear_stencil ? 1 : 0;
                c.cover_pixels += u64{begin_area.extent.width} * begin_area.extent.height;
            }
        }
    }
    if (stencil.virtual_plane && framebuffer->Samples() == 1) {
        BeginRenderingVirtualStencil(framebuffer, new_pass, stencil, begin_fb, begin_area,
                                     cover_mode, cover_clears);
        return;
    }
    RecordPrologue();
    if (cover_mode) {
        RewindBoxPerf::counters.passes++;
        const u32 clear_count = (cover_mode & (4u | 8u | 16u)) ? (images[0] ? 2u : 1u) : 0u;
        scheduler.Record([render_pass = GetRenderpassCover(
                              framebuffer->Format(VideoCore::SurfaceType::Color),
                              framebuffer->Format(VideoCore::SurfaceType::Depth), cover_mode),
                          begin_fb, begin_area, clears = cover_clears,
                          clear_count](vk::CommandBuffer cmdbuf) {
            const vk::RenderPassBeginInfo renderpass_begin_info = {
                .renderPass = render_pass,
                .framebuffer = begin_fb,
                .renderArea = begin_area,
                .clearValueCount = clear_count,
                .pClearValues = clears.data(),
            };
            cmdbuf.beginRenderPass(renderpass_begin_info, vk::SubpassContents::eInline);
        });
        // Later draws continue it as the framebuffer's own render pass.
        pass = new_pass;
        return;
    }
    if (!trim_width) {
        BeginRendering(new_pass);
        return;
    }
    RewindBoxPerf::counters.passes++;
    scheduler.Record([render_pass = new_pass.render_pass, begin_fb,
                      begin_area](vk::CommandBuffer cmdbuf) {
        const vk::RenderPassBeginInfo renderpass_begin_info = {
            .renderPass = render_pass,
            .framebuffer = begin_fb,
            .renderArea = begin_area,
            .clearValueCount = 0,
            .pClearValues = nullptr,
        };
        cmdbuf.beginRenderPass(renderpass_begin_info, vk::SubpassContents::eInline);
    });
    // Later draws continue it as the framebuffer's own render pass, within the trimmed extent.
    pass = new_pass;
}

void RenderManager::BeginRenderingVirtualStencil(
    const Framebuffer* framebuffer, const RenderPass& new_pass, const StencilPlan& stencil,
    vk::Framebuffer begin_fb, vk::Rect2D begin_area, u32 cover_mode,
    const std::array<vk::ClearValue, 2>& cover_clears) {
    // RewindBox: with the colour or depth its first draw replaces (`cover_mode`, without the
    // stencil bit), the same clear of the plane and the same store.
    cover_mode &= 1u | 2u | 4u | 16u;
    const vk::RenderPass render_pass =
        cover_mode ? GetRenderpassCover(framebuffer->Format(VideoCore::SurfaceType::Color),
                                        framebuffer->Format(VideoCore::SurfaceType::DepthStencil),
                                        cover_mode | 8u | (stencil.store ? 0u : 32u))
                   : GetRenderpassStencilClear(
                         framebuffer->Format(VideoCore::SurfaceType::Color),
                         framebuffer->Format(VideoCore::SurfaceType::DepthStencil), 0,
                         stencil.store);
    std::array<vk::ClearValue, 2> clears = cover_clears;
    const u32 ds_index = images[0] ? 1 : 0;
    clears[ds_index].depthStencil = vk::ClearDepthStencilValue{
        .depth = (cover_mode & 4u) ? cover_clears[ds_index].depthStencil.depth : 0.0f,
        .stencil = stencil.value,
    };
    RecordPrologue();
    scheduler.Record([render_pass, begin_fb, begin_area, clears](vk::CommandBuffer cmdbuf) {
        const vk::RenderPassBeginInfo renderpass_begin_info = {
            .renderPass = render_pass,
            .framebuffer = begin_fb,
            .renderArea = begin_area,
            .clearValueCount = static_cast<u32>(clears.size()),
            .pClearValues = clears.data(),
        };
        cmdbuf.beginRenderPass(renderpass_begin_info, vk::SubpassContents::eInline);
    });
    // Later draws continue it as the framebuffer's own render pass (compatible).
    pass = new_pass;
    stencil_dropped = !stencil.store;
    RewindBoxPerf::counters.passes++;
    RewindBoxPerf::counters.stencil_virtual++;
    RewindBoxPerf::counters.stencil_dropped += stencil_dropped ? 1 : 0;
}

bool RenderManager::BeginRenderingWithClears(const Framebuffer* framebuffer,
                                             const RenderPass& new_pass,
                                             const StencilPlan& stencil) {
    const u32 width = framebuffer->Width();
    const u32 height = framebuffer->Height();
    if (framebuffer->Samples() != 1 || framebuffer->shadow_rendering || !new_pass.framebuffer ||
        new_pass.render_area.offset.x != 0 || new_pass.render_area.offset.y != 0 ||
        new_pass.render_area.extent.width != width ||
        new_pass.render_area.extent.height != height) {
        // Diagnostic: a held clear of an attachment that this render pass cannot take.
        for (const DeferredClear& clear : deferred_clears) {
            if (std::find(images.begin(), images.end(), clear.image) != images.end()) {
                RewindBoxPerf::counters.missed++;
            }
        }
        return false;
    }

    std::array<vk::ClearValue, 2> clears{};
    std::array<vk::ImageMemoryBarrier, 2> barriers{};
    vk::PipelineStageFlags src_stages{};
    vk::PipelineStageFlags dst_stages{};
    u32 clear_mask = 0;
    u32 num_barriers = 0;
    std::array<vk::ClearAttachment, 2> partial{};
    std::array<vk::ClearRect, 2> rects{};
    u32 num_partial = 0;
    u32 attachment = 0;
    for (u32 i = 0; i < 2; i++) {
        if (!images[i]) {
            continue;
        }
        const auto it = std::find_if(deferred_clears.begin(), deferred_clears.end(),
                                     [&](const DeferredClear& clear) {
                                         return (!clear.partial_command || !stencil.virtual_plane) &&
                                                clear.image == images[i] &&
                                                clear.aspect == aspects[i] &&
                                                clear.width == width && clear.height == height;
                                     });
        if (it != deferred_clears.end()) {
            const bool is_color = i == 0;
            if (it->partial_command) {
                // Load the original attachment, preserving every pixel outside this rect.
                partial[num_partial] = vk::ClearAttachment{
                    .aspectMask = it->aspect, .colorAttachment = 0, .clearValue = it->value,
                };
                rects[num_partial++] = vk::ClearRect{
                    .rect = it->rect, .baseArrayLayer = 0, .layerCount = 1,
                };
            } else {
                clear_mask |= 1u << i;
                clears[attachment] = it->value;
            }
            // What the clear's own barrier did, towards the attachment instead of a transfer.
            barriers[num_barriers++] = vk::ImageMemoryBarrier{
                .srcAccessMask = it->src_access,
                .dstAccessMask = is_color ? vk::AccessFlagBits::eColorAttachmentRead |
                                                vk::AccessFlagBits::eColorAttachmentWrite
                                          : vk::AccessFlagBits::eDepthStencilAttachmentRead |
                                                vk::AccessFlagBits::eDepthStencilAttachmentWrite,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = it->image,
                .subresourceRange{
                    .aspectMask = it->aspect,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
            };
            src_stages |= it->pipeline_flags;
            dst_stages |= is_color ? vk::PipelineStageFlagBits::eColorAttachmentOutput
                                   : vk::PipelineStageFlagBits::eEarlyFragmentTests |
                                         vk::PipelineStageFlagBits::eLateFragmentTests;
            deferred_clears.erase(it);
        }
        attachment++;
    }
    if (clear_mask == 0 && num_partial == 0) {
        return false;
    }
    if (deferred_clears.empty()) {
        scheduler.CancelBeforeRecord();
    }

    // RewindBox: a virtual stencil plane is cleared on load (by the held clear itself when the
    // depth-stencil is cleared, to the same value) and not stored unless a draw writes it.
    const bool virtual_stencil = stencil.virtual_plane && images[1];
    if (virtual_stencil && !(clear_mask & 2)) {
        clears[images[0] ? 1 : 0].depthStencil =
            vk::ClearDepthStencilValue{.depth = 0.0f, .stencil = stencil.value};
    }
    const vk::RenderPass render_pass =
        virtual_stencil
            ? GetRenderpassStencilClear(framebuffer->Format(VideoCore::SurfaceType::Color),
                                        framebuffer->Format(VideoCore::SurfaceType::DepthStencil),
                                        clear_mask, stencil.store)
            : GetRenderpassWithClears(framebuffer->Format(VideoCore::SurfaceType::Color),
                                      framebuffer->Format(VideoCore::SurfaceType::DepthStencil),
                                      clear_mask);
    // Preserve the existing trimmed pass optimization on repeated partial
    // clears. The attachment clear itself must also fit the selected extent.
    RenderPass begin = new_pass;
    if (num_partial && !clear_mask && pass_first_right && pass_first_top) {
        for (const auto& entry : trim_history) {
            if (entry.framebuffer != new_pass.framebuffer || entry.area != new_pass.render_area ||
                entry.first_right != pass_first_right || entry.first_top != pass_first_top)
                continue;
            u32 w = std::max(entry.width, pass_first_right);
            u32 h = std::max(entry.height, pass_first_top);
            for (u32 i = 0; i < num_partial; ++i) {
                const auto& rect = rects[i].rect;
                w = std::max(w, static_cast<u32>(rect.offset.x) + rect.extent.width);
                h = std::max(h, static_cast<u32>(rect.offset.y) + rect.extent.height);
            }
            if (w <= width && h <= height && (w < width || h < height)) {
                if (const auto trimmed = framebuffer->Trimmed(w, h)) {
                    begin.framebuffer = trimmed;
                    begin.render_area.extent = vk::Extent2D{w, h};
                    trim_width = w;
                    trim_height = h;
                    ++RewindBoxPerf::counters.trimmed;
                    RewindBoxPerf::counters.trim_pixels += u64{width} * height - u64{w} * h;
                }
            }
            break;
        }
    }
    // Clears left for other images are recorded first, by the before-record callback (from the
    // prologue's Record, so they stay ahead of it).
    RecordPrologue();
    scheduler.Record([render_pass, info = begin, clears, barriers, num_barriers, src_stages,
                      dst_stages, partial, rects, num_partial](vk::CommandBuffer cmdbuf) {
        cmdbuf.pipelineBarrier(src_stages, dst_stages, vk::DependencyFlagBits::eByRegion, 0,
                               nullptr, 0, nullptr, num_barriers, barriers.data());
        const vk::RenderPassBeginInfo renderpass_begin_info = {
            .renderPass = render_pass,
            .framebuffer = info.framebuffer,
            .renderArea = info.render_area,
            .clearValueCount = static_cast<u32>(clears.size()),
            .pClearValues = clears.data(),
        };
        cmdbuf.beginRenderPass(renderpass_begin_info, vk::SubpassContents::eInline);
        for (u32 i = 0; i < num_partial; ++i)
            cmdbuf.clearAttachments(1, &partial[i], 1, &rects[i]);
    });
    RewindBoxPerf::counters.partial_folded += num_partial;

    // Later draws continue it as the framebuffer's own render pass (compatible: only the load
    // operations differ).
    pass = new_pass;
    stencil_dropped = virtual_stencil && !stencil.store;
    RewindBoxPerf::counters.passes++;
    RewindBoxPerf::counters.folded += static_cast<u64>(std::popcount(clear_mask));
    if (virtual_stencil) {
        RewindBoxPerf::counters.stencil_virtual++;
        RewindBoxPerf::counters.stencil_dropped += stencil_dropped ? 1 : 0;
    }
    return true;
}

const DeferredClear* RenderManager::FindDeferredClear(vk::Image image) const noexcept {
    const auto it = std::find_if(deferred_clears.begin(), deferred_clears.end(),
                                 [image](const DeferredClear& clear) { return clear.image == image; });
    return it != deferred_clears.end() ? &*it : nullptr;
}

bool RenderManager::DiscardDeferredClear(vk::Image image) {
    const auto it = std::find_if(deferred_clears.begin(), deferred_clears.end(),
                                 [image](const DeferredClear& clear) { return clear.image == image; });
    if (it == deferred_clears.end()) {
        return false;
    }
    deferred_clears.erase(it);
    if (deferred_clears.empty()) {
        scheduler.CancelBeforeRecord();
    }
    RewindBoxPerf::counters.discarded++;
    return true;
}

void RenderManager::DeferClear(const DeferredClear& clear) {
    // Asked between render passes (ClearTexture ends the open one); never left inside one.
    EndRendering();
    RewindBoxPerf::counters.deferred++;
    // A later clear of the whole image replaces the one still held back.
    for (DeferredClear& pending : deferred_clears) {
        if (pending.image == clear.image) {
            pending = clear;
            RewindBoxPerf::counters.replaced++;
            return;
        }
    }
    if (deferred_clears.size() == deferred_clears.capacity()) {
        FlushDeferredClears();
    }
    deferred_clears.push_back(clear);
    scheduler.RequestBeforeRecord();
}

void RenderManager::RecordDeferredClear(const DeferredClear& clear) {
    if (clear.partial_command) {
        ++RewindBoxPerf::counters.partial;
        scheduler.RecordIndependent([command = clear.partial_command](vk::CommandBuffer cmdbuf) {
            command(cmdbuf);
        });
        return;
    }
    // As TextureRuntime::ClearTexture recorded it before. No render pass is open while clears
    // are held back, and this is the first command touching the image since the clear was asked.
    scheduler.RecordIndependent([clear](vk::CommandBuffer cmdbuf) {
        const vk::ImageSubresourceRange range = {
            .aspectMask = clear.aspect,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        };

        const vk::ImageMemoryBarrier pre_barrier = {
            .srcAccessMask = clear.src_access,
            .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eTransferDstOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = clear.image,
            .subresourceRange = range,
        };

        const vk::ImageMemoryBarrier post_barrier = {
            .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
            .dstAccessMask = clear.src_access,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = vk::ImageLayout::eGeneral,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = clear.image,
            .subresourceRange = range,
        };

        cmdbuf.pipelineBarrier(clear.pipeline_flags, vk::PipelineStageFlagBits::eTransfer,
                               vk::DependencyFlagBits::eByRegion, {}, {}, pre_barrier);

        if (clear.aspect & vk::ImageAspectFlagBits::eColor) {
            cmdbuf.clearColorImage(clear.image, vk::ImageLayout::eTransferDstOptimal,
                                   clear.value.color, range);
        } else {
            cmdbuf.clearDepthStencilImage(clear.image, vk::ImageLayout::eTransferDstOptimal,
                                          clear.value.depthStencil, range);
        }

        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, clear.pipeline_flags,
                               vk::DependencyFlagBits::eByRegion, {}, {}, post_barrier);
    });
}

void RenderManager::FlushDeferredClears() {
    if (deferred_clears.empty()) {
        return;
    }
    const boost::container::static_vector<DeferredClear, 4> clears = deferred_clears;
    deferred_clears.clear();
    scheduler.CancelBeforeRecord();
    for (const DeferredClear& clear : clears) {
        RecordDeferredClear(clear);
    }
    RewindBoxPerf::counters.flushed += clears.size();
}

void RenderManager::FlushDeferredClears(std::span<const vk::Image> touched) {
    if (deferred_clears.empty()) {
        return;
    }
    for (auto it = deferred_clears.begin(); it != deferred_clears.end();) {
        if (std::find(touched.begin(), touched.end(), it->image) == touched.end()) {
            ++it;
            continue;
        }
        // Copied first: erase moves the later clears down.
        const DeferredClear clear = *it;
        it = deferred_clears.erase(it);
        RecordDeferredClear(clear);
        RewindBoxPerf::counters.touched++;
    }
    if (deferred_clears.empty()) {
        scheduler.CancelBeforeRecord();
    } else {
        // Recorded around the clears of other images: they keep waiting for their render pass.
        RewindBoxPerf::counters.held++;
    }
}

void RenderManager::RecordPrologue() {
    scheduler.RecordPrologue();
    prologue_open = true;
}

void RenderManager::BeginRendering(const RenderPass& new_pass) {
    if (pass == new_pass) [[likely]] {
        num_draws++;
        return;
    }

    // A prologue recorded right before (game render pass) stays open.
    if (pass.render_pass) {
        EndRendering();
    }
    RewindBoxPerf::counters.passes++;
    scheduler.Record([info = new_pass](vk::CommandBuffer cmdbuf) {
        const vk::RenderPassBeginInfo renderpass_begin_info = {
            .renderPass = info.render_pass,
            .framebuffer = info.framebuffer,
            .renderArea = info.render_area,
            .clearValueCount = info.do_clear ? 2u : 0u,
            .pClearValues = info.clears.data(),
        };
        cmdbuf.beginRenderPass(renderpass_begin_info, vk::SubpassContents::eInline);
    });

    pass = new_pass;
}

void RenderManager::EndRendering() {
    if (!pass.render_pass) {
        return;
    }

    scheduler.Record([images = images, aspects = aspects,
                      shadow_rendering = shadow_rendering](vk::CommandBuffer cmdbuf) {
        u32 num_barriers = 0;
        vk::PipelineStageFlags pipeline_flags{};
        vk::AccessFlags src_access_flags{};
        std::array<vk::ImageMemoryBarrier, 4> barriers;
        for (u32 i = 0; i < images.size(); i++) {
            if (!images[i]) {
                continue;
            }
            const bool is_color = static_cast<bool>(aspects[i] & vk::ImageAspectFlagBits::eColor);
            if (is_color) {
                pipeline_flags |= shadow_rendering
                                      ? vk::PipelineStageFlagBits::eFragmentShader
                                      : vk::PipelineStageFlagBits::eColorAttachmentOutput;
                src_access_flags = shadow_rendering ? vk::AccessFlagBits::eShaderWrite
                                                    : vk::AccessFlagBits::eColorAttachmentWrite;
            } else {
                pipeline_flags |= vk::PipelineStageFlagBits::eEarlyFragmentTests |
                                  vk::PipelineStageFlagBits::eLateFragmentTests;
                src_access_flags = vk::AccessFlagBits::eDepthStencilAttachmentWrite;
            }
            barriers[num_barriers++] = vk::ImageMemoryBarrier{
                .srcAccessMask = src_access_flags,
                .dstAccessMask =
                    vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eTransferRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = images[i],
                .subresourceRange{
                    .aspectMask = aspects[i],
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
            };
        }
        cmdbuf.endRenderPass();
        if (num_barriers == 0) {
            return;
        }
        cmdbuf.pipelineBarrier(pipeline_flags,
                               vk::PipelineStageFlagBits::eFragmentShader |
                                   vk::PipelineStageFlagBits::eTransfer,
                               vk::DependencyFlagBits::eByRegion, 0, nullptr, 0, nullptr,
                               num_barriers, barriers.data());
    });

    // RewindBox: the prologue of this pass takes no more commands; held chunks go to the worker.
    if (prologue_open) {
        prologue_open = false;
        scheduler.ClosePrologue();
    }
    bound_images.clear();

    // Reset state.
    stencil_dropped = false;
    last_framebuffer = pass.framebuffer;
    last_area = pass.render_area;
    pass.render_pass = VK_NULL_HANDLE;
    images = {};
    aspects = {};
    shadow_rendering = false;
    if (drawn_x1 > drawn_x0 && drawn_y1 > drawn_y0) {
        RewindBoxPerf::counters.drawn_pixels += u64{drawn_x1 - drawn_x0} * (drawn_y1 - drawn_y0);
        // RewindBox: the extent these draws reached, for the next pass on the same targets.
        TrimEntry* entry = nullptr;
        for (TrimEntry& candidate : trim_history) {
            if (candidate.framebuffer == last_framebuffer && candidate.area == last_area &&
                candidate.first_right == pass_first_right &&
                candidate.first_top == pass_first_top) {
                entry = &candidate;
                break;
            }
        }
        if (!entry) {
            entry = &trim_history[trim_next++ % trim_history.size()];
            *entry = TrimEntry{.framebuffer = last_framebuffer,
                               .area = last_area,
                               .first_right = pass_first_right,
                               .first_top = pass_first_top};
        }
        entry->width = std::max(entry->width, drawn_x1);
        entry->height = std::max(entry->height, drawn_y1);
    }
    trim_width = trim_height = 0;
    drawn_x0 = drawn_y0 = ~0u;
    drawn_x1 = drawn_y1 = 0;

    // The Mali guide recommends flushing at the end of each major renderpass
    // Testing has shown this has a significant effect on rendering performance
    if (num_draws > MinDrawsToFlush && instance.ShouldFlush()) {
        scheduler.Flush();
        num_draws = 0;
    }
}

vk::RenderPass RenderManager::GetRenderpass(VideoCore::PixelFormat color,
                                            VideoCore::PixelFormat depth, bool is_clear,
                                            u8 sample_count) {
    std::scoped_lock lock{cache_mutex};

    const u32 color_index =
        color == VideoCore::PixelFormat::Invalid ? NumColorFormats : static_cast<u32>(color);
    const u32 depth_index =
        depth == VideoCore::PixelFormat::Invalid
            ? NumDepthFormats
            : (static_cast<u32>(depth - VideoCore::PixelFormat::NumColorFormat));

    ASSERT_MSG(color_index <= NumColorFormats && depth_index <= NumDepthFormats,
               "Invalid color index {} and/or depth_index {}", color_index, depth_index);

    ASSERT_MSG(sample_count && std::has_single_bit(sample_count) && sample_count <= MaxSamples,
               "Invalid sample count {}", static_cast<u32>(sample_count));

    const u32 samples_index = static_cast<u32>(std::bit_width(sample_count) - 1);

    vk::UniqueRenderPass& renderpass =
        cached_renderpasses[color_index][depth_index][samples_index][is_clear ? 3 : 0];
    if (!renderpass) {
        const vk::Format color_format = instance.GetTraits(color).native;
        const vk::Format depth_format = instance.GetTraits(depth).native;
        const vk::AttachmentLoadOp load_op =
            is_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad;

        renderpass = (sample_count > 1)
                         ? CreateRenderPassMSAA(color_format, depth_format, load_op,
                                                static_cast<vk::SampleCountFlagBits>(sample_count))
                         : CreateRenderPass(color_format, depth_format, load_op);
    }

    return *renderpass;
}

vk::RenderPass RenderManager::GetRenderpassWithClears(VideoCore::PixelFormat color,
                                                      VideoCore::PixelFormat depth,
                                                      u32 clear_mask) {
    std::scoped_lock lock{cache_mutex};

    const u32 color_index =
        color == VideoCore::PixelFormat::Invalid ? NumColorFormats : static_cast<u32>(color);
    const u32 depth_index =
        depth == VideoCore::PixelFormat::Invalid
            ? NumDepthFormats
            : (static_cast<u32>(depth - VideoCore::PixelFormat::NumColorFormat));

    ASSERT_MSG(color_index <= NumColorFormats && depth_index <= NumDepthFormats &&
                   clear_mask < 4,
               "Invalid color index {}, depth_index {} and/or clear mask {}", color_index,
               depth_index, clear_mask);

    vk::UniqueRenderPass& renderpass = cached_renderpasses[color_index][depth_index][0][clear_mask];
    if (!renderpass) {
        const vk::Format color_format = instance.GetTraits(color).native;
        const vk::Format depth_format = instance.GetTraits(depth).native;
        renderpass = CreateRenderPass(
            color_format, depth_format,
            (clear_mask & 1) ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
            (clear_mask & 2) ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad);
    }

    return *renderpass;
}

vk::UniqueRenderPass RenderManager::CreateRenderPass(vk::Format color, vk::Format depth,
                                                     vk::AttachmentLoadOp load_op) const {
    return CreateRenderPass(color, depth, load_op, load_op);
}

vk::UniqueRenderPass RenderManager::CreateRenderPass(vk::Format color, vk::Format depth,
                                                     vk::AttachmentLoadOp color_load_op,
                                                     vk::AttachmentLoadOp depth_load_op) const {
    return CreateRenderPass(color, depth, color_load_op, depth_load_op, depth_load_op,
                            vk::AttachmentStoreOp::eStore);
}

vk::RenderPass RenderManager::GetRenderpassStencilClear(VideoCore::PixelFormat color,
                                                        VideoCore::PixelFormat depth,
                                                        u32 clear_mask, bool store_stencil) {
    std::scoped_lock lock{cache_mutex};
    const u32 color_index =
        color == VideoCore::PixelFormat::Invalid ? NumColorFormats : static_cast<u32>(color);
    const u32 depth_index =
        depth == VideoCore::PixelFormat::Invalid
            ? NumDepthFormats
            : (static_cast<u32>(depth - VideoCore::PixelFormat::NumColorFormat));
    ASSERT(color_index <= NumColorFormats && depth_index <= NumDepthFormats && clear_mask < 4);
    vk::UniqueRenderPass& renderpass =
        stencil_renderpasses[color_index][depth_index][clear_mask][store_stencil ? 1 : 0];
    if (!renderpass) {
        renderpass = CreateRenderPass(
            instance.GetTraits(color).native, instance.GetTraits(depth).native,
            (clear_mask & 1) ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
            (clear_mask & 2) ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
            vk::AttachmentLoadOp::eClear,
            store_stencil ? vk::AttachmentStoreOp::eStore : vk::AttachmentStoreOp::eDontCare);
    }
    return *renderpass;
}

vk::RenderPass RenderManager::GetRenderpassCover(VideoCore::PixelFormat color,
                                                 VideoCore::PixelFormat depth, u32 mode) {
    std::scoped_lock lock{cache_mutex};
    const u32 color_index =
        color == VideoCore::PixelFormat::Invalid ? NumColorFormats : static_cast<u32>(color);
    const u32 depth_index =
        depth == VideoCore::PixelFormat::Invalid
            ? NumDepthFormats
            : (static_cast<u32>(depth - VideoCore::PixelFormat::NumColorFormat));
    ASSERT(color_index <= NumColorFormats && depth_index <= NumDepthFormats && mode < 64);
    vk::UniqueRenderPass& renderpass = cover_renderpasses[color_index][depth_index][mode];
    if (!renderpass) {
        const vk::AttachmentLoadOp depth_load_op = (mode & 2)   ? vk::AttachmentLoadOp::eDontCare
                                                   : (mode & 4) ? vk::AttachmentLoadOp::eClear
                                                                : vk::AttachmentLoadOp::eLoad;
        renderpass = CreateRenderPass(
            instance.GetTraits(color).native, instance.GetTraits(depth).native,
            (mode & 1)    ? vk::AttachmentLoadOp::eDontCare
            : (mode & 16) ? vk::AttachmentLoadOp::eClear
                          : vk::AttachmentLoadOp::eLoad,
            depth_load_op,
            (mode & 8) ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
            (mode & 32) ? vk::AttachmentStoreOp::eDontCare : vk::AttachmentStoreOp::eStore);
    }
    return *renderpass;
}

vk::UniqueRenderPass RenderManager::CreateRenderPass(vk::Format color, vk::Format depth,
                                                     vk::AttachmentLoadOp color_load_op,
                                                     vk::AttachmentLoadOp depth_load_op,
                                                     vk::AttachmentLoadOp stencil_load_op,
                                                     vk::AttachmentStoreOp stencil_store_op) const {

    boost::container::static_vector<vk::AttachmentDescription, 2> attachments{};
    bool use_color = false;
    vk::AttachmentReference color_attachment_ref{};
    bool use_depth = false;
    vk::AttachmentReference depth_attachment_ref{};

    if (color != vk::Format::eUndefined) {
        attachments.emplace_back(vk::AttachmentDescription{
            .format = color,
            .samples = vk::SampleCountFlagBits::e1,
            .loadOp = color_load_op,
            .storeOp = vk::AttachmentStoreOp::eStore,
            .stencilLoadOp = vk::AttachmentLoadOp::eDontCare,
            .stencilStoreOp = vk::AttachmentStoreOp::eDontCare,
            .initialLayout = vk::ImageLayout::eGeneral,
            .finalLayout = vk::ImageLayout::eGeneral,
        });

        color_attachment_ref = vk::AttachmentReference{
            .attachment = static_cast<u32>(attachments.size() - 1),
            .layout = vk::ImageLayout::eGeneral,
        };

        use_color = true;
    }

    if (depth != vk::Format::eUndefined) {
        attachments.emplace_back(vk::AttachmentDescription{
            .format = depth,
            .samples = vk::SampleCountFlagBits::e1,
            .loadOp = depth_load_op,
            .storeOp = vk::AttachmentStoreOp::eStore,
            .stencilLoadOp = stencil_load_op,
            .stencilStoreOp = stencil_store_op,
            .initialLayout = vk::ImageLayout::eGeneral,
            .finalLayout = vk::ImageLayout::eGeneral,
        });

        depth_attachment_ref = vk::AttachmentReference{
            .attachment = static_cast<u32>(attachments.size() - 1),
            .layout = vk::ImageLayout::eGeneral,
        };

        use_depth = true;
    }

    const vk::SubpassDescription subpass = {
        .pipelineBindPoint = vk::PipelineBindPoint::eGraphics,
        .inputAttachmentCount = 0,
        .pInputAttachments = nullptr,
        .colorAttachmentCount = use_color ? 1u : 0u,
        .pColorAttachments = &color_attachment_ref,
        .pDepthStencilAttachment = use_depth ? &depth_attachment_ref : nullptr,
    };

    const vk::RenderPassCreateInfo renderpass_info = {
        .attachmentCount = static_cast<u32>(attachments.size()),
        .pAttachments = attachments.data(),
        .subpassCount = 1,
        .pSubpasses = &subpass,
        .dependencyCount = 0,
        .pDependencies = nullptr,
    };

    return instance.GetDevice().createRenderPassUnique(renderpass_info);
}

vk::UniqueRenderPass RenderManager::CreateRenderPassMSAA(
    vk::Format color, vk::Format depth, vk::AttachmentLoadOp load_op,
    vk::SampleCountFlagBits sample_count) const {
    boost::container::static_vector<vk::AttachmentDescription2, 4> attachments{};

    vk::AttachmentReference2 color_resolve_attachment = {.attachment = VK_ATTACHMENT_UNUSED};
    vk::AttachmentReference2 depth_resolve_attachment = {.attachment = VK_ATTACHMENT_UNUSED};

    bool use_color = false;
    vk::AttachmentReference2 color_attachment_ref{};
    bool use_depth = false;
    vk::AttachmentReference2 depth_attachment_ref{};

    if (color != vk::Format::eUndefined) {
        attachments.emplace_back(vk::AttachmentDescription2{
            .format = color,
            .samples = vk::SampleCountFlagBits::e1,
            .loadOp = load_op,
            .storeOp = vk::AttachmentStoreOp::eStore,
            .stencilLoadOp = vk::AttachmentLoadOp::eDontCare,
            .stencilStoreOp = vk::AttachmentStoreOp::eDontCare,
            .initialLayout = vk::ImageLayout::eGeneral,
            .finalLayout = vk::ImageLayout::eGeneral,
        });

        color_attachment_ref = vk::AttachmentReference2{
            .attachment = static_cast<u32>(attachments.size() - 1),
            .layout = vk::ImageLayout::eGeneral,
            .aspectMask = vk::ImageAspectFlagBits::eColor,
        };

        use_color = true;
    }

    if (depth != vk::Format::eUndefined) {
        attachments.emplace_back(vk::AttachmentDescription2{
            .format = depth,
            .samples = vk::SampleCountFlagBits::e1,
            .loadOp = load_op,
            .storeOp = vk::AttachmentStoreOp::eStore,
            .stencilLoadOp = load_op,
            .stencilStoreOp = vk::AttachmentStoreOp::eStore,
            .initialLayout = vk::ImageLayout::eGeneral,
            .finalLayout = vk::ImageLayout::eGeneral,
        });

        depth_attachment_ref = vk::AttachmentReference2{
            .attachment = static_cast<u32>(attachments.size() - 1),
            .layout = vk::ImageLayout::eGeneral,
            .aspectMask = vk::ImageAspectFlagBits::eDepth,
        };

        use_depth = true;
    }

    // In the case of MSAA, each attachment gets an additional MSAA attachment that now becomes the
    // main attachment and the original attachments now get resolved into
    if (sample_count > vk::SampleCountFlagBits::e1) {
        if (color != vk::Format::eUndefined) {
            attachments.emplace_back(vk::AttachmentDescription2{
                .format = color,
                .samples = sample_count,
                .loadOp = load_op,
                .storeOp = vk::AttachmentStoreOp::eStore,
                .stencilLoadOp = vk::AttachmentLoadOp::eDontCare,
                .stencilStoreOp = vk::AttachmentStoreOp::eDontCare,
                .initialLayout = vk::ImageLayout::eGeneral,
                .finalLayout = vk::ImageLayout::eGeneral,
            });

            color_resolve_attachment = color_attachment_ref;

            color_attachment_ref = vk::AttachmentReference2{
                .attachment = static_cast<u32>(attachments.size() - 1),
                .layout = vk::ImageLayout::eGeneral,
            };
        }

        if (depth != vk::Format::eUndefined) {
            attachments.emplace_back(vk::AttachmentDescription2{
                .format = depth,
                .samples = sample_count,
                .loadOp = load_op,
                .storeOp = vk::AttachmentStoreOp::eStore,
                .stencilLoadOp = load_op,
                .stencilStoreOp = vk::AttachmentStoreOp::eStore,
                .initialLayout = vk::ImageLayout::eGeneral,
                .finalLayout = vk::ImageLayout::eGeneral,
            });

            depth_resolve_attachment = depth_attachment_ref;

            depth_attachment_ref = vk::AttachmentReference2{
                .attachment = static_cast<u32>(attachments.size() - 1),
                .layout = vk::ImageLayout::eGeneral,
            };
        }
    }

    const vk::StructureChain<vk::SubpassDescription2, vk::SubpassDescriptionDepthStencilResolve>
        subpass = {
            vk::SubpassDescription2{
                .pipelineBindPoint = vk::PipelineBindPoint::eGraphics,
                .inputAttachmentCount = 0,
                .pInputAttachments = nullptr,
                .colorAttachmentCount = use_color ? 1u : 0u,
                .pColorAttachments = &color_attachment_ref,
                .pResolveAttachments = &color_resolve_attachment,
                .pDepthStencilAttachment = use_depth ? &depth_attachment_ref : nullptr,
            },
            vk::SubpassDescriptionDepthStencilResolve{
                .depthResolveMode = vk::ResolveModeFlagBits::eSampleZero,
                .stencilResolveMode = vk::ResolveModeFlagBits::eSampleZero,
                .pDepthStencilResolveAttachment = &depth_resolve_attachment},
        };

    const vk::RenderPassCreateInfo2 renderpass_info = {
        .attachmentCount = static_cast<u32>(attachments.size()),
        .pAttachments = attachments.data(),
        .subpassCount = 1,
        .pSubpasses = &subpass.get(),
        .dependencyCount = 0,
        .pDependencies = nullptr,
    };

    return instance.GetDevice().createRenderPass2Unique(renderpass_info);
}

} // namespace Vulkan
