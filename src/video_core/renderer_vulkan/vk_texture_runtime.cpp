// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include "video_core/renderer_vulkan/vk_texture_runtime.h"

#include <algorithm>
#include <limits>
#include <span>
#include <string>
#include <boost/container/small_vector.hpp>
#include <boost/container/static_vector.hpp>
#include <vulkan/vulkan.hpp>
#include "video_core/custom_textures/custom_tex_manager.h"
#include "video_core/rasterizer_cache/pixel_format.h"
#include "video_core/rasterizer_cache/surface_params.h"
#include "video_core/renderer_vulkan/feedback_snapshot.h"
#include "video_core/renderer_vulkan/vk_blit_helper.h"
#include "video_core/renderer_vulkan/vk_descriptor_update_queue.h"
#include "video_core/renderer_vulkan/vk_stream_buffer.h"

#include "common/literals.h"
#include "common/microprofile.h"
#include "common/scope_exit.h"
#include "video_core/custom_textures/material.h"
#include "video_core/rasterizer_cache/texture_codec.h"
#include "video_core/rasterizer_cache/utils.h"
#include "video_core/renderer_vulkan/pica_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_render_manager.h"
#include "video_core/renderer_vulkan/vk_rewindbox_perf.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_texture_runtime.h"

#include <vk_mem_alloc.h>
#include <vulkan/vulkan_format_traits.hpp>

MICROPROFILE_DEFINE(Vulkan_ImageAlloc, "Vulkan", "Texture Allocation", MP_RGB(192, 52, 235));

namespace Vulkan {

namespace {

using VideoCore::MapType;
using VideoCore::PixelFormat;
using VideoCore::SurfaceType;
using VideoCore::TextureType;
using namespace Common::Literals;

struct RecordParams {
    vk::ImageAspectFlags aspect;
    vk::Filter filter;
    vk::PipelineStageFlags pipeline_flags;
    vk::AccessFlags src_access;
    vk::AccessFlags dst_access;
    vk::Image src_image;
    vk::Image dst_image;
};

vk::Filter MakeFilter(VideoCore::PixelFormat pixel_format) {
    switch (pixel_format) {
    case VideoCore::PixelFormat::D16:
    case VideoCore::PixelFormat::D24:
    case VideoCore::PixelFormat::D24S8:
        return vk::Filter::eNearest;
    default:
        return vk::Filter::eLinear;
    }
}

[[nodiscard]] vk::ClearValue MakeClearValue(VideoCore::ClearValue clear) {
    static_assert(sizeof(VideoCore::ClearValue) == sizeof(vk::ClearValue));

    vk::ClearValue value{};
    std::memcpy(&value, &clear, sizeof(vk::ClearValue));
    return value;
}

[[nodiscard]] vk::ClearColorValue MakeClearColorValue(Common::Vec4f color) {
    return vk::ClearColorValue{
        .float32 = std::array{color[0], color[1], color[2], color[3]},
    };
}

[[nodiscard]] vk::ClearDepthStencilValue MakeClearDepthStencilValue(VideoCore::ClearValue clear) {
    return vk::ClearDepthStencilValue{
        .depth = clear.depth,
        .stencil = clear.stencil,
    };
}

u32 UnpackDepthStencil(const VideoCore::StagingData& data, vk::Format dest) {
    u32 depth_offset = 0;
    u32 stencil_offset = 4 * data.size / 5;
    const auto& mapped = data.mapped;

    switch (dest) {
    case vk::Format::eD24UnormS8Uint: {
        for (; stencil_offset < data.size; depth_offset += 4) {
            u8* ptr = mapped.data() + depth_offset;
            const u32 d24s8 = VideoCore::LoadFromBytes<u32>(ptr);
            const u32 d24 = d24s8 >> 8;
            mapped[stencil_offset] = d24s8 & 0xFF;
            std::memcpy(ptr, &d24, 4);
            stencil_offset++;
        }
        break;
    }
    case vk::Format::eD32SfloatS8Uint: {
        for (; stencil_offset < data.size; depth_offset += 4) {
            u8* ptr = mapped.data() + depth_offset;
            const u32 d24s8 = VideoCore::LoadFromBytes<u32>(ptr);
            const float d32 = (d24s8 >> 8) / 16777215.f;
            mapped[stencil_offset] = d24s8 & 0xFF;
            std::memcpy(ptr, &d32, 4);
            stencil_offset++;
        }
        break;
    }
    default:
        LOG_ERROR(Render_Vulkan, "Unimplemented convertion for depth format {}",
                  vk::to_string(dest));
        UNREACHABLE();
    }

    ASSERT(depth_offset == 4 * data.size / 5);
    return depth_offset;
}

void MakeInitBarriers(vk::ImageAspectFlags aspect, u32 num_images,
                      std::span<const vk::Image> images,
                      std::span<vk::ImageMemoryBarrier> out_barriers) {
    for (u32 i = 0; i < num_images; i++) {
        out_barriers[i] = vk::ImageMemoryBarrier{
            .srcAccessMask = vk::AccessFlagBits::eNone,
            .dstAccessMask = vk::AccessFlagBits::eNone,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = images[i],
            .subresourceRange{
                .aspectMask = aspect,
                .baseMipLevel = 0,
                .levelCount = VK_REMAINING_MIP_LEVELS,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        };
    }
}

void MakeInitBarriers(vk::ImageAspectFlags aspect, std::span<const vk::Image> images,
                      std::span<vk::ImageMemoryBarrier> out_barriers) {
    MakeInitBarriers(aspect, images.size(), images, out_barriers);
}

vk::ImageSubresourceRange MakeSubresourceRange(vk::ImageAspectFlags aspect, u32 level = 0,
                                               u32 levels = 1, u32 layer = 0) {
    return vk::ImageSubresourceRange{
        .aspectMask = aspect,
        .baseMipLevel = level,
        .levelCount = levels,
        .baseArrayLayer = layer,
        .layerCount = VK_REMAINING_ARRAY_LAYERS,
    };
}

constexpr u64 UPLOAD_BUFFER_SIZE = 512_MiB;
constexpr u64 DOWNLOAD_BUFFER_SIZE = 16_MiB;

} // Anonymous namespace

void Handle::Create(u32 width, u32 height, u32 levels, TextureType type, vk::Format format,
                    vk::SampleCountFlagBits samples, vk::ImageUsageFlags usage,
                    vk::ImageCreateFlags flags, vk::ImageAspectFlags aspect, bool need_format_list,
                    std::string_view debug_name) {

    Destroy();

    const bool is_cube_map = type == TextureType::CubeMap && instance.IsLayeredRenderingSupported();
    if (!is_cube_map) {
        flags &= ~vk::ImageCreateFlagBits::eCubeCompatible;
    }

    this->width = width;
    this->height = height;
    this->levels = levels;
    this->layers = is_cube_map ? 6 : 1;

    const std::array format_list = {
        vk::Format::eR8G8B8A8Unorm,
        vk::Format::eR32Uint,
    };
    const vk::ImageFormatListCreateInfo image_format_list = {
        .viewFormatCount = static_cast<u32>(format_list.size()),
        .pViewFormats = format_list.data(),
    };

    const vk::ImageCreateInfo image_info = {
        .pNext = need_format_list ? &image_format_list : nullptr,
        .flags = flags,
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {width, height, 1},
        .mipLevels = levels,
        .arrayLayers = layers,
        .samples = samples,
        .usage = usage,
    };

    const VmaAllocationCreateInfo alloc_info = {
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .requiredFlags = 0,
        .preferredFlags = 0,
        .pool = VK_NULL_HANDLE,
        .pUserData = nullptr,
    };

    VkImage unsafe_image{};
    VkImageCreateInfo unsafe_image_info = static_cast<VkImageCreateInfo>(image_info);

    VkResult result = vmaCreateImage(instance.GetAllocator(), &unsafe_image_info, &alloc_info,
                                     &unsafe_image, &allocation, nullptr);
    if (result != VK_SUCCESS) [[unlikely]] {
        LOG_CRITICAL(Render_Vulkan, "Failed allocating image with error {}", result);
        UNREACHABLE();
    }

    image = vk::Image{unsafe_image};

    const vk::ImageViewCreateInfo view_info = {
        .image = image,
        .viewType = is_cube_map ? vk::ImageViewType::eCube : vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange{
            .aspectMask = aspect,
            .baseMipLevel = 0,
            .levelCount = VK_REMAINING_MIP_LEVELS,
            .baseArrayLayer = 0,
            .layerCount = VK_REMAINING_ARRAY_LAYERS,
        },
    };
    image_views[ViewType::Sample] = instance.GetDevice().createImageView(view_info);
    if (levels == 1) {
        image_views[ViewType::Mip0] = image_views[ViewType::Sample];
    }

    if (!debug_name.empty() && instance.HasDebuggingToolAttached()) {
        SetObjectName(instance.GetDevice(), image, debug_name);
        SetObjectName(instance.GetDevice(), image_views[ViewType::Sample], "{} View({})",
                      debug_name, vk::to_string(aspect));
    }
}

void Handle::Destroy() {
    const auto device = instance.GetDevice();

    // Image views
    if (auto view = image_views[ViewType::Sample]) {
        device.destroyImageView(view);
    }
    if (auto view = image_views[ViewType::Mip0]; view && view != image_views[ViewType::Sample]) {
        device.destroyImageView(view);
    }
    if (auto view = image_views[ViewType::Storage]) {
        device.destroyImageView(view);
    }
    if (auto view = image_views[ViewType::Depth]) {
        device.destroyImageView(view);
    }
    if (auto view = image_views[ViewType::Stencil]) {
        device.destroyImageView(view);
    }

    image_views = {};

    if (framebuffer) {
        device.destroyFramebuffer(framebuffer);
        framebuffer = VK_NULL_HANDLE;
    }

    if (allocation) {
        vmaDestroyImage(instance.GetAllocator(), image, allocation);
    }

    image = VK_NULL_HANDLE;
    allocation = VK_NULL_HANDLE;
}

TextureRuntime::TextureRuntime(const Instance& instance, Scheduler& scheduler,
                               RenderManager& renderpass_cache, DescriptorUpdateQueue& update_queue,
                               u32 num_swapchain_images_)
    : instance{instance}, scheduler{scheduler}, renderpass_cache{renderpass_cache},
      blit_helper{instance, scheduler, renderpass_cache, update_queue},
      upload_buffer{instance, scheduler, vk::BufferUsageFlagBits::eTransferSrc, UPLOAD_BUFFER_SIZE,
                    BufferType::Upload},
      download_buffer{instance, scheduler,
                      vk::BufferUsageFlagBits::eTransferDst |
                          vk::BufferUsageFlagBits::eStorageBuffer,
                      DOWNLOAD_BUFFER_SIZE, BufferType::Download},
      num_swapchain_images{num_swapchain_images_} {}

TextureRuntime::~TextureRuntime() = default;

VideoCore::StagingData TextureRuntime::FindStaging(u32 size, bool upload) {
    StreamBuffer& buffer = upload ? upload_buffer : download_buffer;
    const auto [data, offset, invalidate] = buffer.Map(size, 16);
    return VideoCore::StagingData{
        .size = size,
        .offset = offset,
        .mapped = std::span{data, size},
    };
}

u64 TextureRuntime::GetResourceTick() {
    return scheduler.GetMasterSemaphore()->CurrentTick();
}

u64 TextureRuntime::GetResourceFreeTick() {
    // Ensure we are getting the latest GpuTick value to reduce garbage-collection latency and
    // allows the deletion of resources immediately when they are done being used.
    scheduler.GetMasterSemaphore()->Refresh();
    return scheduler.GetMasterSemaphore()->KnownGpuTick();
}

void TextureRuntime::Finish() {
    scheduler.Flush();
}

void TextureRuntime::WaitForResourceDestruction() {
    renderpass_cache.EndRendering();
    scheduler.Finish();
}

bool TextureRuntime::Reinterpret(Surface& source, Surface& dest,
                                 const VideoCore::TextureCopy& copy) {
    dest.DiscardFeedbackSnapshot();
    const PixelFormat src_format = source.pixel_format;
    const PixelFormat dst_format = dest.pixel_format;
    ASSERT_MSG(src_format != dst_format, "Reinterpretation with the same format is invalid");

    if (!source.traits.needs_conversion && !dest.traits.needs_conversion &&
        source.type == dest.type) {
        CopyTextures(source, dest, copy);
        return true;
    }

    if (src_format == PixelFormat::D24S8 && dst_format == PixelFormat::RGBA8) {
        MaterializeStencil(source);
        // RewindBox: the conversion writes the destination as a storage image.
        dest.EnsureShaderStorage();
        return blit_helper.ConvertDS24S8ToRGBA8(source, dest, copy);
    }

    LOG_WARNING(Render_Vulkan, "Unimplemented reinterpretation {}({}) -> {}({})",
                VideoCore::PixelFormatAsString(src_format), vk::to_string(source.traits.native),
                VideoCore::PixelFormatAsString(dst_format), vk::to_string(dest.traits.native));
    return false;
}

bool TextureRuntime::ClearTexture(Surface& surface, const VideoCore::TextureClear& clear) {
    surface.DiscardFeedbackSnapshot();
    RewindBoxPerf::counters.split_other += renderpass_cache.IsAnyRendering() ? 1 : 0;
    renderpass_cache.EndRendering();

    const RecordParams params = {
        .aspect = surface.Aspect(),
        .pipeline_flags = surface.PipelineStageFlags(),
        .src_access = surface.AccessFlags(),
        .src_image = surface.Image(),
    };

    // MSAA images should always use a render-pass to clear both the MSAA texture and the regular
    // texture at the same time

    if (clear.texture_rect == surface.GetScaledRect() && (surface.GetSampleCount() == 1)) {
        // RewindBox (tiled GPUs): a clear of the whole first level of a 2D image waits for the
        // next command; the render pass that begins next on it takes it as its load operation
        // (RenderManager::DeferClear). Frame clears (memory fills of the color and depth
        // buffers) then cost no write of their own and no reload at a high internal resolution.
        if (clear.texture_level == 0 && clear.texture_layer == 0 &&
            surface.texture_type != VideoCore::TextureType::CubeMap) {
            const bool is_color =
                static_cast<bool>(params.aspect & vk::ImageAspectFlagBits::eColor);
            vk::ClearValue value{};
            if (is_color) {
                value.color = MakeClearColorValue(clear.value.color);
            } else {
                value.depthStencil = MakeClearDepthStencilValue(clear.value);
            }
            renderpass_cache.DeferClear(DeferredClear{
                .image = params.src_image,
                .aspect = params.aspect,
                .pipeline_flags = params.pipeline_flags,
                .src_access = params.src_access,
                .value = value,
                .width = clear.texture_rect.GetWidth(),
                .height = clear.texture_rect.GetHeight(),
            });
            if (surface.pixel_format == PixelFormat::D24S8) {
                surface.stencil_virtual = true;
                surface.stencil_value = clear.value.stencil;
            }
            return true;
        }
        ResolveClears({&surface});
        scheduler.RecordIndependent([params, clear](vk::CommandBuffer cmdbuf) {
            const vk::ImageSubresourceRange range = {
                .aspectMask = params.aspect,
                .baseMipLevel = clear.texture_level,
                .levelCount = 1,
                .baseArrayLayer = clear.texture_layer,
                .layerCount = 1,
            };

            const vk::ImageMemoryBarrier pre_barrier = {
                .srcAccessMask = params.src_access,
                .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = params.src_image,
                .subresourceRange = range,
            };

            const vk::ImageMemoryBarrier post_barrier = {
                .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
                .dstAccessMask = params.src_access,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = params.src_image,
                .subresourceRange = range,
            };

            cmdbuf.pipelineBarrier(params.pipeline_flags, vk::PipelineStageFlagBits::eTransfer,
                                   vk::DependencyFlagBits::eByRegion, {}, {}, pre_barrier);

            const bool is_color =
                static_cast<bool>(params.aspect & vk::ImageAspectFlagBits::eColor);
            if (is_color) {
                cmdbuf.clearColorImage(params.src_image, vk::ImageLayout::eTransferDstOptimal,
                                       MakeClearColorValue(clear.value.color), range);
            } else {
                cmdbuf.clearDepthStencilImage(params.src_image,
                                              vk::ImageLayout::eTransferDstOptimal,
                                              MakeClearDepthStencilValue(clear.value), range);
            }

            cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, params.pipeline_flags,
                                   vk::DependencyFlagBits::eByRegion, {}, {}, post_barrier);
        });
        return true;
    }

    ClearTextureWithRenderpass(surface, clear);
    return true;
}

void TextureRuntime::ClearTextureWithRenderpass(Surface& surface,
                                                const VideoCore::TextureClear& clear) {
    const bool is_color = surface.type != VideoCore::SurfaceType::Depth &&
                          surface.type != VideoCore::SurfaceType::DepthStencil;

    const auto color_format = is_color ? surface.pixel_format : PixelFormat::Invalid;
    const auto depth_format = is_color ? PixelFormat::Invalid : surface.pixel_format;
    const auto render_pass =
        renderpass_cache.GetRenderpass(color_format, depth_format, true, surface.GetSampleCount());

    const RecordParams params = {
        .aspect = surface.Aspect(),
        .pipeline_flags = surface.PipelineStageFlags(),
        .src_access = surface.AccessFlags(),
        .src_image = surface.Image(),
    };

    // Ensure we get the MSAA framebuffer if we are are doing an MSAA texture
    const vk::Framebuffer framebuffer =
        surface.Framebuffer((surface.GetSampleCount() > 1) ? Type::MultiSampled : Type::Current);

    // RewindBox: the render pass begins and ends in this command; held clears of other images
    // keep waiting.
    ResolveClears({&surface});
    auto record_clear = [params, is_color, clear, render_pass,
                         framebuffer](vk::CommandBuffer cmdbuf) {
        const vk::AccessFlags access_flag =
            is_color ? vk::AccessFlagBits::eColorAttachmentRead |
                           vk::AccessFlagBits::eColorAttachmentWrite
                     : vk::AccessFlagBits::eDepthStencilAttachmentRead |
                           vk::AccessFlagBits::eDepthStencilAttachmentWrite;

        const vk::PipelineStageFlags pipeline_flags =
            is_color ? vk::PipelineStageFlagBits::eColorAttachmentOutput
                     : vk::PipelineStageFlagBits::eEarlyFragmentTests;

        const vk::ImageMemoryBarrier pre_barrier = {
            .srcAccessMask = params.src_access,
            .dstAccessMask = access_flag,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eGeneral,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = params.src_image,
            .subresourceRange =
                MakeSubresourceRange(params.aspect, clear.texture_level, 1, clear.texture_layer),
        };

        const vk::ImageMemoryBarrier post_barrier = {
            .srcAccessMask = access_flag,
            .dstAccessMask = params.src_access,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eGeneral,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = params.src_image,
            .subresourceRange = MakeSubresourceRange(params.aspect, clear.texture_level),
        };

        const vk::Rect2D render_area = {
            .offset{
                .x = static_cast<s32>(clear.texture_rect.left),
                .y = static_cast<s32>(clear.texture_rect.bottom),
            },
            .extent{
                .width = clear.texture_rect.GetWidth(),
                .height = clear.texture_rect.GetHeight(),
            },
        };

        const auto clear_value = MakeClearValue(clear.value);
        std::array<vk::ClearValue, 2> clear_values = {clear_value, clear_value};

        const vk::RenderPassBeginInfo renderpass_begin_info = {
            .renderPass = render_pass,
            .framebuffer = framebuffer,
            .renderArea = render_area,
            .clearValueCount = static_cast<u32>(clear_values.size()),
            .pClearValues = clear_values.data(),
        };

        cmdbuf.pipelineBarrier(params.pipeline_flags, pipeline_flags,
                               vk::DependencyFlagBits::eByRegion, {}, {}, pre_barrier);

        cmdbuf.beginRenderPass(renderpass_begin_info, vk::SubpassContents::eInline);
        cmdbuf.endRenderPass();

        cmdbuf.pipelineBarrier(pipeline_flags, params.pipeline_flags,
                               vk::DependencyFlagBits::eByRegion, {}, {}, post_barrier);
    };
#if defined(IOS) && defined(HAVE_LIBRETRO)
    // Run a bounded clear at the start of the next compatible pass. ResolveClears
    // above drains any earlier writes to this image. A nonmatching use still
    // executes the original independent command, including both barriers.
    const auto& r = clear.texture_rect;
    if (fold_partial && instance.GetVendorID() == 0x106B && surface.GetSampleCount() == 1 &&
        !surface.IsCustom() && !surface.is_storage && surface.levels == 1 &&
        surface.texture_type != VideoCore::TextureType::CubeMap &&
        surface.pixel_format != PixelFormat::D24S8 && !surface.stencil_virtual &&
        clear.texture_level == 0 && clear.texture_layer == 0 && r.left < r.right &&
        r.bottom < r.top && r.right <= surface.GetScaledWidth() &&
        r.top <= surface.GetScaledHeight()) {
        renderpass_cache.DeferClear(DeferredClear{
            .image = params.src_image,
            .aspect = params.aspect,
            .pipeline_flags = params.pipeline_flags,
            .src_access = params.src_access,
            .value = MakeClearValue(clear.value),
            .width = surface.GetScaledWidth(),
            .height = surface.GetScaledHeight(),
            .rect =
                vk::Rect2D{
                    .offset = {static_cast<s32>(r.left), static_cast<s32>(r.bottom)},
                    .extent = {r.GetWidth(), r.GetHeight()},
                },
            .partial_command = std::move(record_clear),
        });
        ++RewindBoxPerf::counters.partial_held;
        return;
    }
#endif
    ++RewindBoxPerf::counters.partial;
    scheduler.RecordIndependent(std::move(record_clear));
}

void TextureRuntime::NoteTransferSplit(const Surface& source) {
    if (!renderpass_cache.IsAnyRendering()) {
        return;
    }
    RewindBoxPerf::counters.split_other++;
    if (renderpass_cache.RendersInto(source.Image())) {
        RewindBoxPerf::counters.xfer_drawn++;
    } else {
        RewindBoxPerf::counters.xfer_other++;
    }
}

bool TextureRuntime::CopyTextures(Surface& source, Surface& dest,
                                  std::span<const VideoCore::TextureCopy> copies) {
    dest.DiscardFeedbackSnapshot();
    // RewindBox: one copy that writes the whole first level of the destination.
    const bool whole_dest =
        copies.size() == 1 &&
        CoversWholeImage(dest, copies[0].dst_level, copies[0].dst_layer, copies[0].dst_offset.x,
                         copies[0].dst_offset.y, copies[0].extent.width, copies[0].extent.height);
    MaterializeStencil(source);
    MaterializeStencil(dest);
    if (whole_dest && PropagateClear(source, dest, copies[0].src_level, copies[0].src_layer)) {
        return true;
    }
    // A pure color copy between images not used by the open pass can run in its
    // prologue. The original order of prologue commands is preserved. Never move
    // copies involving pending clears, stencil, multisampling or self copies.
    bool hoistable = false;
#if defined(IOS) && defined(HAVE_LIBRETRO)
    hoistable = instance.GetVendorID() == 0x106B && source.Image() != dest.Image() &&
                !source.IsCustom() && !dest.IsCustom() && source.sample_count == 1 &&
                dest.sample_count == 1 && source.Aspect() == vk::ImageAspectFlagBits::eColor &&
                dest.Aspect() == vk::ImageAspectFlagBits::eColor &&
                source.traits.native == dest.traits.native && !scheduler.IsBeforeRecordPending() &&
                renderpass_cache.CanHoist(source.Image()) &&
                renderpass_cache.CanHoist(dest.Image()) &&
                renderpass_cache.CanHoist(source.Image(Type::Base)) &&
                renderpass_cache.CanHoist(dest.Image(Type::Base));
#endif
    if (!hoistable) {
        NoteTransferSplit(source);
        renderpass_cache.EndRendering();
    }
    RewindBoxPerf::counters.copies++;

    const RecordParams params = {
        .aspect = source.Aspect(),
        .filter = MakeFilter(source.pixel_format),
        .pipeline_flags = source.PipelineStageFlags() | dest.PipelineStageFlags(),
        .src_access = source.AccessFlags(),
        .dst_access = dest.AccessFlags(),
        .src_image = source.Image(),
        .dst_image = dest.Image(),
    };

    boost::container::small_vector<vk::ImageCopy, 2> vk_copies;
    std::ranges::transform(copies, std::back_inserter(vk_copies), [&](const auto& copy) {
        return vk::ImageCopy{
            .srcSubresource{
                .aspectMask = params.aspect,
                .mipLevel = copy.src_level,
                .baseArrayLayer = copy.src_layer,
                .layerCount = 1,
            },
            .srcOffset = {static_cast<s32>(copy.src_offset.x), static_cast<s32>(copy.src_offset.y),
                          0},
            .dstSubresource{
                .aspectMask = params.aspect,
                .mipLevel = copy.dst_level,
                .baseArrayLayer = copy.dst_layer,
                .layerCount = 1,
            },
            .dstOffset = {static_cast<s32>(copy.dst_offset.x), static_cast<s32>(copy.dst_offset.y),
                          0},
            .extent = {copy.extent.width, copy.extent.height, 1},
        };
    });

    auto record_copy = [params, copies = std::move(vk_copies)](vk::CommandBuffer cmdbuf) {
        const bool self_copy = params.src_image == params.dst_image;
        const vk::ImageLayout new_src_layout =
            self_copy ? vk::ImageLayout::eGeneral : vk::ImageLayout::eTransferSrcOptimal;
        const vk::ImageLayout new_dst_layout =
            self_copy ? vk::ImageLayout::eGeneral : vk::ImageLayout::eTransferDstOptimal;

        const std::array pre_barriers = {
            vk::ImageMemoryBarrier{
                .srcAccessMask = params.src_access,
                .dstAccessMask = vk::AccessFlagBits::eTransferRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = new_src_layout,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = params.src_image,
                .subresourceRange = MakeSubresourceRange(params.aspect, 0, VK_REMAINING_MIP_LEVELS),
            },
            vk::ImageMemoryBarrier{
                .srcAccessMask = params.dst_access,
                .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = new_dst_layout,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = params.dst_image,
                .subresourceRange = MakeSubresourceRange(params.aspect, 0, VK_REMAINING_MIP_LEVELS),
            },
        };
        const std::array post_barriers = {
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eNone,
                .dstAccessMask = vk::AccessFlagBits::eNone,
                .oldLayout = new_src_layout,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = params.src_image,
                .subresourceRange = MakeSubresourceRange(params.aspect, 0, VK_REMAINING_MIP_LEVELS),
            },
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
                .dstAccessMask = params.dst_access,
                .oldLayout = new_dst_layout,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = params.dst_image,
                .subresourceRange = MakeSubresourceRange(params.aspect, 0, VK_REMAINING_MIP_LEVELS),
            },
        };

        cmdbuf.pipelineBarrier(params.pipeline_flags, vk::PipelineStageFlagBits::eTransfer,
                               vk::DependencyFlagBits::eByRegion, {}, {}, pre_barriers);

        cmdbuf.copyImage(params.src_image, new_src_layout, params.dst_image, new_dst_layout,
                         copies);

        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, params.pipeline_flags,
                               vk::DependencyFlagBits::eByRegion, {}, {}, post_barriers);
    };
    if (hoistable && scheduler.AppendToPrologue(record_copy)) {
        ++RewindBoxPerf::counters.hoisted_copies;
        return true;
    }
    if (hoistable) {
        // Explicit dispatch may have already executed the prologue.
        NoteTransferSplit(source);
        renderpass_cache.EndRendering();
    }
    if (whole_dest) {
        DiscardOverwrittenClear(source, dest, params.aspect);
    }
    ResolveClears({&source, &dest});
    scheduler.RecordIndependent(std::move(record_copy));
    return true;
}

namespace {

/// RewindBox: one log line per distinct shape of blit (path, guest formats, surface sizes and
/// rectangles in scaled pixels), at most 32 per session, so that a device journal shows which
/// path the transfers of a game take and why. Emulation thread only.
void NoteBlitShape(std::string_view path, const Surface& source, const Surface& dest,
                   const VideoCore::TextureBlit& blit) {
    struct Shape {
        std::string_view path;
        VideoCore::PixelFormat src_format;
        VideoCore::PixelFormat dst_format;
        u32 src_width, src_height, dst_width, dst_height;
        Common::Rectangle<u32> src_rect, dst_rect;
        u32 src_level, dst_level;

        bool operator==(const Shape&) const = default;
    };
    static boost::container::static_vector<Shape, 32> seen;
    const Shape shape = {
        .path = path,
        .src_format = source.pixel_format,
        .dst_format = dest.pixel_format,
        .src_width = source.GetScaledWidth(),
        .src_height = source.GetScaledHeight(),
        .dst_width = dest.GetScaledWidth(),
        .dst_height = dest.GetScaledHeight(),
        .src_rect = blit.src_rect,
        .dst_rect = blit.dst_rect,
        .src_level = blit.src_level,
        .dst_level = blit.dst_level,
    };
    if (seen.size() == seen.capacity() ||
        std::find(seen.begin(), seen.end(), shape) != seen.end()) {
        return;
    }
    seen.push_back(shape);
    LOG_INFO(Render_Vulkan,
             "[rb-perf] azahar blit path={} src={} {}x{} rect=({},{})-({},{}) level={} dst={} "
             "{}x{} rect=({},{})-({},{}) level={}",
             path, VideoCore::PixelFormatAsString(shape.src_format), shape.src_width,
             shape.src_height, shape.src_rect.left, shape.src_rect.bottom, shape.src_rect.right,
             shape.src_rect.top, shape.src_level, VideoCore::PixelFormatAsString(shape.dst_format),
             shape.dst_width, shape.dst_height, shape.dst_rect.left, shape.dst_rect.bottom,
             shape.dst_rect.right, shape.dst_rect.top, shape.dst_level);
}

} // Anonymous namespace

#if defined(IOS) && defined(HAVE_LIBRETRO)
// Only guest texture copies and display transfers enter here. Internal cache
// repairs, scaling, feedback and mip generation still run unconditionally.
void TextureRuntime::Transfer(Surface& source, Surface& dest, const VideoCore::TextureBlit& shape,
                              const VideoCore::TextureCopy* copy) {
    const auto execute = [&] {
        return copy ? CopyTextures(source, dest, *copy) : BlitTextures(source, dest, shape);
    };
    const auto& src = shape.src_rect;
    const auto& dst = shape.dst_rect;
    const auto plain = [](const Surface& s) {
        return s.sample_count == 1 && s.levels == 1 && !s.IsCustom() && !s.is_storage &&
               !s.HasShaderStorage() && !True(s.flags & VideoCore::SurfaceFlagBits::ShadowSource) &&
               s.Aspect() == vk::ImageAspectFlagBits::eColor &&
               s.texture_type != VideoCore::TextureType::CubeMap;
    };
    if (reuse_transfers && !transfer_gate.Probing()) {
        transfer_gate.Record(false);
        dest.transfer_history = {};
        execute();
        return;
    }
    if (!reuse_transfers || !plain(source) || !plain(dest) || source.Image() == dest.Image() ||
        source.Overlaps(dest.addr, dest.size) || shape.src_level || shape.src_layer ||
        dst.right <= dst.left || dst.top <= dst.bottom ||
        !CoversWholeImage(dest, shape.dst_level, shape.dst_layer, dst.left, dst.bottom,
                          dst.right - dst.left, dst.top - dst.bottom) ||
        src.GetWidth() != dst.GetWidth() || src.GetHeight() != dst.GetHeight() ||
        std::max(src.left, src.right) > source.GetScaledWidth() ||
        std::max(src.top, src.bottom) > source.GetScaledHeight() ||
        !source.IsRegionValid(source.GetInterval()) ||
        renderpass_cache.FindDeferredClear(source.Image()) ||
        renderpass_cache.FindDeferredClear(dest.Image())) {
        execute();
        return;
    }
    ++RewindBoxPerf::counters.reuse_candidates;
    if (!source.transfer_serial)
        source.transfer_serial = ++next_transfer_serial;
    const TransferHistory::Input key{
        source.transfer_serial, source.ModificationTick(), src.left, src.top, src.right, src.bottom,
        copy != nullptr};
    const bool hit = dest.transfer_history.Matches(key, dest.ModificationTick(), transfer_frame) &&
                     dest.IsRegionValid(dest.GetInterval());
    transfer_gate.Record(hit);
    if (hit) {
        ++RewindBoxPerf::counters.reuse_transfers;
        RewindBoxPerf::counters.reuse_pixels += u64{dst.GetWidth()} * dst.GetHeight();
    } else if (!execute()) {
        return;
    }
    dest.transfer_history.Remember(key, dest.ModificationTick(), transfer_frame);
}
#endif

bool TextureRuntime::BlitTextures(Surface& source, Surface& dest,
                                  const VideoCore::TextureBlit& blit) {
    dest.DiscardFeedbackSnapshot();
    const auto& src = blit.src_rect;
    const auto& dst = blit.dst_rect;
    const u32 src_width = src.right > src.left ? src.right - src.left : src.left - src.right;
    const u32 src_height = src.top > src.bottom ? src.top - src.bottom : src.bottom - src.top;
    // RewindBox: an unflipped destination rectangle that is the whole first level.
    const bool whole_dest =
        dst.right > dst.left && dst.top > dst.bottom &&
        CoversWholeImage(dest, blit.dst_level, blit.dst_layer, dst.left, dst.bottom,
                         dst.right - dst.left, dst.top - dst.bottom);
    // RewindBox: a source holding nothing but a held whole-image clear (a buffer the game filled
    // and transfers without drawing into it) gives the destination the same held clear: no read,
    // no write now, and the destination's render pass may still take it as its load operation.
    if (whole_dest && PropagateClear(source, dest, blit.src_level, blit.src_layer)) {
        return true;
    }
    // RewindBox: a nearest, unflipped, equal-size color transfer between images of the same
    // Vulkan format does not need a render-based blit. A native image copy is lossless and avoids
    // fragment work on Metal. The same storage is copied bit for bit whatever the guest formats
    // (RGBA8 to the RGBA8-backed RGB8 of a display transfer, as vkCmdBlitImage with NEAREST does).
    // Keep conversion, custom textures, MSAA, flips, scaling and self-blits on the paths below.
    if (source.sample_count == 1 && dest.sample_count == 1 && !source.IsCustom() &&
        !dest.IsCustom() && source.Aspect() == vk::ImageAspectFlagBits::eColor &&
        dest.Aspect() == vk::ImageAspectFlagBits::eColor &&
        dest.traits.native == source.traits.native && source.Image() != dest.Image() &&
        src.right > src.left && src.top > src.bottom && dst.right > dst.left &&
        dst.top > dst.bottom && src.right - src.left == dst.right - dst.left &&
        src.top - src.bottom == dst.top - dst.bottom) {
        const VideoCore::TextureCopy copy = {
            .src_level = blit.src_level,
            .dst_level = blit.dst_level,
            .src_layer = blit.src_layer,
            .dst_layer = blit.dst_layer,
            .src_offset = {src.left, src.bottom},
            .dst_offset = {dst.left, dst.bottom},
            .extent = {src.right - src.left, src.top - src.bottom},
        };
        NoteBlitShape("copy", source, dest, blit);
        return CopyTextures(source, dest, std::span<const VideoCore::TextureCopy>{&copy, 1});
    }
    // RewindBox (tiled GPUs): an equal-size color copy, flipped (every tiled-to-linear display
    // transfer) or between guest formats, is drawn without vkCmdBlitImage: MoltenVK draws such a
    // blit with a render pass that loads and stores the whole destination level around it (38.4 MB
    // each way for a top screen at 10x, more when the transfer writes part of a larger surface).
    // Both paths below write the texels vkCmdBlitImage with NEAREST writes, from the same source
    // texels, through the same conversion to the destination format.
    const bool exact_color_copy =
        source.sample_count == 1 && dest.sample_count == 1 && !source.IsCustom() &&
        !dest.IsCustom() && source.Image() != dest.Image() &&
        (source.type == VideoCore::SurfaceType::Color ||
         source.type == VideoCore::SurfaceType::Texture) &&
        dest.type == VideoCore::SurfaceType::Color && blit.src_level == 0 && blit.src_layer == 0 &&
        source.texture_type != VideoCore::TextureType::CubeMap && dst.right > dst.left &&
        dst.top > dst.bottom && src_width == dst.right - dst.left &&
        src_height == dst.top - dst.bottom &&
        std::max(src.left, src.right) <= source.GetScaledWidth() &&
        std::max(src.bottom, src.top) <= source.GetScaledHeight();
    // The whole first level of the destination: a render pass that clears its attachment on load
    // instead of loading it, then stores it (any guest color format).
    if (exact_color_copy && whole_dest) {
        NoteTransferSplit(source);
        renderpass_cache.EndRendering();
        DiscardOverwrittenClear(source, dest, vk::ImageAspectFlagBits::eColor);
        ResolveClears({&source});
        RewindBoxPerf::counters.rp_blits++;
        NoteBlitShape("pass", source, dest, blit);
        return blit_helper.BlitColor(source, dest, blit);
    }
    // A rectangle of a larger RGBA8 destination (a guest framebuffer inside a surface the cache
    // made for a larger region): a compute dispatch writes the rectangle alone, nothing else of
    // the destination is read or written. The destination takes the storage usage once
    // (EnsureShaderStorage); later surfaces of the same region have it from their creation.
    if (exact_color_copy && dest.traits.native == vk::Format::eR8G8B8A8Unorm &&
        dest.traits.storage_support && dest.levels == 1 && blit.dst_level == 0 &&
        blit.dst_layer == 0 && dest.texture_type != VideoCore::TextureType::CubeMap &&
        dst.right <= dest.GetScaledWidth() && dst.top <= dest.GetScaledHeight()) {
        NoteTransferSplit(source);
        renderpass_cache.EndRendering();
        dest.EnsureShaderStorage();
        ResolveClears({&source, &dest});
        RewindBoxPerf::counters.cs_blits++;
        NoteBlitShape("compute", source, dest, blit);
        return blit_helper.BlitColorCompute(source, dest, blit);
    }
    RewindBoxPerf::counters.blits++;
    // MoltenVK renders a flipped, scaled or converting blit into the whole destination level.
    RewindBoxPerf::counters.blit_pixels +=
        u64{std::max(dest.GetScaledWidth() >> blit.dst_level, 1u)} *
        std::max(dest.GetScaledHeight() >> blit.dst_level, 1u);
    NoteBlitShape("blit", source, dest, blit);
    const bool is_depth_stencil = source.type == VideoCore::SurfaceType::DepthStencil;
    const auto& depth_traits = instance.GetTraits(source.pixel_format);
    if (is_depth_stencil && !depth_traits.blit_support) {
        MaterializeStencil(source);
        MaterializeStencil(dest);
        return blit_helper.BlitDepthStencil(source, dest, blit);
    }

    NoteTransferSplit(source);
    renderpass_cache.EndRendering();

    // Must resolve images first
    // Todo(wunk): Add a "dirty" flag for msaa resolves to avoid redundant image resolves
    if (source.sample_count > 1) {
        blit_helper.ResolveTexture(source);
    }
    if (dest.sample_count > 1) {
        blit_helper.ResolveTexture(dest);
    }

    const RecordParams params = {
        .aspect = source.Aspect(),
        .filter = vk::Filter::eNearest,
        .pipeline_flags = source.PipelineStageFlags() | dest.PipelineStageFlags(),
        .src_access = source.AccessFlags(),
        .dst_access = dest.AccessFlags(),
        .src_image = source.Image(),
        .dst_image = dest.Image(),
    };

    if (whole_dest && source.sample_count == 1 && dest.sample_count == 1) {
        DiscardOverwrittenClear(source, dest, params.aspect);
    }
    ResolveClears({&source, &dest});
    scheduler.RecordIndependent([params, blit](vk::CommandBuffer cmdbuf) {
        const std::array source_offsets = {
            vk::Offset3D{static_cast<s32>(blit.src_rect.left),
                         static_cast<s32>(blit.src_rect.bottom), 0},
            vk::Offset3D{static_cast<s32>(blit.src_rect.right), static_cast<s32>(blit.src_rect.top),
                         1},
        };

        const std::array dest_offsets = {
            vk::Offset3D{static_cast<s32>(blit.dst_rect.left),
                         static_cast<s32>(blit.dst_rect.bottom), 0},
            vk::Offset3D{static_cast<s32>(blit.dst_rect.right), static_cast<s32>(blit.dst_rect.top),
                         1},
        };

        const vk::ImageBlit blit_area = {
            .srcSubresource{
                .aspectMask = params.aspect,
                .mipLevel = blit.src_level,
                .baseArrayLayer = blit.src_layer,
                .layerCount = 1,
            },
            .srcOffsets = source_offsets,
            .dstSubresource{
                .aspectMask = params.aspect,
                .mipLevel = blit.dst_level,
                .baseArrayLayer = blit.dst_layer,
                .layerCount = 1,
            },
            .dstOffsets = dest_offsets,
        };

        const std::array read_barriers = {
            vk::ImageMemoryBarrier{
                .srcAccessMask = params.src_access,
                .dstAccessMask = vk::AccessFlagBits::eTransferRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = params.src_image,
                .subresourceRange = MakeSubresourceRange(params.aspect, blit.src_level),
            },
            vk::ImageMemoryBarrier{
                .srcAccessMask = params.dst_access,
                .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = params.dst_image,
                .subresourceRange = MakeSubresourceRange(params.aspect, blit.dst_level),
            },
        };
        const std::array write_barriers = {
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eTransferRead,
                .dstAccessMask = params.src_access,
                .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = params.src_image,
                .subresourceRange = MakeSubresourceRange(params.aspect, blit.src_level),
            },
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
                .dstAccessMask = params.dst_access,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = params.dst_image,
                .subresourceRange = MakeSubresourceRange(params.aspect, blit.dst_level),
            },
        };

        cmdbuf.pipelineBarrier(params.pipeline_flags, vk::PipelineStageFlagBits::eTransfer,
                               vk::DependencyFlagBits::eByRegion, {}, {}, read_barriers);

        cmdbuf.blitImage(params.src_image, vk::ImageLayout::eTransferSrcOptimal, params.dst_image,
                         vk::ImageLayout::eTransferDstOptimal, blit_area, params.filter);

        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, params.pipeline_flags,
                               vk::DependencyFlagBits::eByRegion, {}, {}, write_barriers);
    });

    return true;
}

void TextureRuntime::GenerateMipmaps(Surface& surface) {
    surface.DiscardFeedbackSnapshot();
    if (VideoCore::IsCustomFormatCompressed(surface.custom_format)) {
        LOG_ERROR(Render_Vulkan, "Generating mipmaps for compressed formats unsupported!");
        return;
    }

    renderpass_cache.EndRendering();

    auto [width, height] = surface.RealExtent();
    const u32 levels = surface.levels;
    for (u32 i = 1; i < levels; i++) {
        const Common::Rectangle<u32> src_rect{0, height, width, 0};
        width = width > 1 ? width >> 1 : 1;
        height = height > 1 ? height >> 1 : 1;
        const Common::Rectangle<u32> dst_rect{0, height, width, 0};

        const VideoCore::TextureBlit blit = {
            .src_level = i - 1,
            .dst_level = i,
            .src_rect = src_rect,
            .dst_rect = dst_rect,
        };
        BlitTextures(surface, surface, blit);
    }
}

bool TextureRuntime::NeedsConversion(const Surface& surface) const {
    const FormatTraits& traits = surface.traits;
    return traits.needs_conversion &&
           // DepthStencil formats are handled elsewhere due to de-interleaving.
           traits.aspect != (vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil);
}

void TextureRuntime::ResolveClears(std::initializer_list<const Surface*> surfaces) {
    // RewindBox: a transfer touching a surface also needs its virtual stencil plane in memory.
    for (const Surface* surface : surfaces) {
        MaterializeStencil(*surface);
    }
    if (!scheduler.IsBeforeRecordPending()) {
        return; // nothing held back
    }
    boost::container::small_vector<vk::Image, 2 * Type::Num> images;
    for (const Surface* surface : surfaces) {
        for (const Handle& handle : surface->handles) {
            if (handle.image) {
                images.push_back(handle.image);
            }
        }
    }
    renderpass_cache.FlushDeferredClears(images);
}

void TextureRuntime::MaterializeStencil(const Surface& surface) {
    if (!surface.stencil_virtual) {
        return;
    }
    surface.stencil_virtual = false;
    renderpass_cache.EndRendering();
    ResolveClears({&surface}); // a clear held back for the image keeps its place
    RewindBoxPerf::counters.stencil_materialized++;
    scheduler.RecordIndependent([image = surface.Image(), stages = surface.PipelineStageFlags(),
                                 access = surface.AccessFlags(),
                                 value = surface.stencil_value](vk::CommandBuffer cmdbuf) {
        const vk::ImageSubresourceRange range = {
            .aspectMask = vk::ImageAspectFlagBits::eStencil,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        };
        // Transition both aspects on devices without separateDepthStencilLayouts.
        // The clear still writes only stencil, preserving depth.
        auto barrier_range = range;
        barrier_range.aspectMask |= vk::ImageAspectFlagBits::eDepth;
        const vk::ImageMemoryBarrier pre_barrier = {
            .srcAccessMask = access,
            .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eTransferDstOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = barrier_range,
        };
        const vk::ImageMemoryBarrier post_barrier = {
            .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
            .dstAccessMask = access,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = vk::ImageLayout::eGeneral,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = barrier_range,
        };
        cmdbuf.pipelineBarrier(stages, vk::PipelineStageFlagBits::eTransfer,
                               vk::DependencyFlagBits::eByRegion, {}, {}, pre_barrier);
        cmdbuf.clearDepthStencilImage(image, vk::ImageLayout::eTransferDstOptimal,
                                      vk::ClearDepthStencilValue{.depth = 0.0f, .stencil = value},
                                      range);
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, stages,
                               vk::DependencyFlagBits::eByRegion, {}, {}, post_barrier);
    });
}

bool TextureRuntime::CoversWholeImage(const Surface& surface, u32 level, u32 layer, u32 x, u32 y,
                                      u32 width, u32 height) noexcept {
    return level == 0 && layer == 0 && x == 0 && y == 0 && width == surface.GetScaledWidth() &&
           height == surface.GetScaledHeight() &&
           surface.texture_type != VideoCore::TextureType::CubeMap;
}

bool TextureRuntime::PropagateClear(Surface& source, Surface& dest, u32 src_level, u32 src_layer) {
    if (!scheduler.IsBeforeRecordPending() || src_level != 0 || src_layer != 0 ||
        source.Image() == dest.Image() || source.sample_count != 1 || dest.sample_count != 1 ||
        source.IsCustom() || dest.IsCustom() ||
        source.Aspect() != vk::ImageAspectFlagBits::eColor ||
        dest.Aspect() != vk::ImageAspectFlagBits::eColor ||
        source.traits.native != dest.traits.native) {
        return false;
    }
    // Held, hence nothing recorded on the image since the clear was asked: its whole first level
    // still holds only the clear value. The same Vulkan format encodes that value as the same
    // bits in the destination, which a copy or a nearest blit of it would write there.
    const DeferredClear* const held = renderpass_cache.FindDeferredClear(source.Image());
    if (held == nullptr || held->partial_command ||
        held->aspect != vk::ImageAspectFlagBits::eColor || held->width != source.GetScaledWidth() ||
        held->height != source.GetScaledHeight()) {
        return false;
    }
    const vk::ClearValue value = held->value; // DeferClear may move the held clears
    renderpass_cache.DeferClear(DeferredClear{
        .image = dest.Image(),
        .aspect = dest.Aspect(),
        .pipeline_flags = dest.PipelineStageFlags(),
        .src_access = dest.AccessFlags(),
        .value = value,
        .width = dest.GetScaledWidth(),
        .height = dest.GetScaledHeight(),
    });
    RewindBoxPerf::counters.propagated++;
    return true;
}

void TextureRuntime::DiscardOverwrittenClear(const Surface& source, const Surface& dest,
                                             vk::ImageAspectFlags aspect) {
    if (!scheduler.IsBeforeRecordPending() || source.Image() == dest.Image()) {
        return;
    }
    const DeferredClear* const held = renderpass_cache.FindDeferredClear(dest.Image());
    if (held != nullptr && held->aspect == aspect) {
        renderpass_cache.DiscardDeferredClear(dest.Image());
    }
}

void TextureRuntime::NoteRetainedSurface() noexcept {
    RewindBoxPerf::counters.retained++;
}

void TextureRuntime::Retire(Handle&& handle) {
    // Commands recorded until now may still use the images: the same rule as the rasterizer
    // cache's garbage collector (RunGarbageCollector).
    retired.emplace_back(GetResourceTick(), std::move(handle));
    CollectRetired();
}

namespace {
u64 StorageHintKey(PAddr addr, u32 width, u32 height) {
    return (u64{addr} << 32) ^ (u64{width} << 16) ^ u64 { height };
}
} // Anonymous namespace

void TextureRuntime::NoteShaderStorage(PAddr addr, u32 width, u32 height) {
    if (storage_hints.size() < 4096) {
        storage_hints.insert(StorageHintKey(addr, width, height));
    }
}

bool TextureRuntime::WantsShaderStorage(PAddr addr, u32 width, u32 height) const {
    return !storage_hints.empty() && storage_hints.contains(StorageHintKey(addr, width, height));
}

void TextureRuntime::CollectRetired() {
    if (retired.empty()) {
        return;
    }
    const u64 free_tick = GetResourceFreeTick();
    while (!retired.empty() && free_tick > retired.front().first) {
        retired.pop_front();
    }
}

vk::ImageUsageFlags Surface::ImageUsage(bool with_storage) const noexcept {
    vk::ImageUsageFlags usage = traits.usage & ~vk::ImageUsageFlagBits::eStorage;
    // Ensure color formats have the color attachment bit set for framebuffers
    if (traits.aspect & vk::ImageAspectFlagBits::eColor) {
        usage |= vk::ImageUsageFlagBits::eColorAttachment;
    }
    if (with_storage && traits.native == vk::Format::eR8G8B8A8Unorm && traits.storage_support) {
        usage |= vk::ImageUsageFlagBits::eStorage;
    }
    return usage;
}

vk::ImageCreateFlags Surface::ImageFlags(bool with_storage) const noexcept {
    vk::ImageCreateFlags flags{};
    if (texture_type == VideoCore::TextureType::CubeMap) {
        flags |= vk::ImageCreateFlagBits::eCubeCompatible;
    }
    if (with_storage && traits.native == vk::Format::eR8G8B8A8Unorm) {
        // R32Uint views (StorageView) for the atomic shadow writes and reads.
        flags |= vk::ImageCreateFlagBits::eMutableFormat;
    }
    return flags;
}

bool Surface::EnsureShaderStorage() {
    if (shader_storage || traits.native != vk::Format::eR8G8B8A8Unorm) {
        return false;
    }
    DiscardFeedbackSnapshot();
    shader_storage = true;
    runtime.NoteShaderStorage(addr, width, height);
    if (!handles[Type::Base]) {
        return false;
    }

    runtime.renderpass_cache.EndRendering();
    runtime.ResolveClears({this});

    const vk::ImageCreateFlags flags = ImageFlags(true);
    const vk::ImageUsageFlags usage = ImageUsage(true);
    const bool need_format_list = instance.IsImageFormatListSupported();
    const vk::PipelineStageFlags pipeline_flags = PipelineStageFlags();
    const vk::AccessFlags access = AccessFlags();
    const vk::ImageAspectFlags aspect = Aspect();

    for (const Type type : {Type::Base, Type::Scaled}) {
        if (!handles[type]) {
            continue;
        }
        Handle fresh{instance};
        fresh.Create(handles[type].width, handles[type].height, handles[type].levels, texture_type,
                     traits.native, vk::SampleCountFlagBits::e1, usage, flags, aspect,
                     need_format_list, DebugName(type == Type::Scaled));

        scheduler.RecordIndependent([src_image = handles[type].image, dst_image = fresh.image,
                                     width = handles[type].width, height = handles[type].height,
                                     levels = handles[type].levels, layers = handles[type].layers,
                                     aspect, pipeline_flags, access](vk::CommandBuffer cmdbuf) {
            const vk::ImageSubresourceRange range = {
                .aspectMask = aspect,
                .baseMipLevel = 0,
                .levelCount = levels,
                .baseArrayLayer = 0,
                .layerCount = layers,
            };
            const std::array pre_barriers = {
                vk::ImageMemoryBarrier{
                    .srcAccessMask = access,
                    .dstAccessMask = vk::AccessFlagBits::eTransferRead,
                    .oldLayout = vk::ImageLayout::eGeneral,
                    .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = src_image,
                    .subresourceRange = range,
                },
                vk::ImageMemoryBarrier{
                    .srcAccessMask = vk::AccessFlagBits::eNone,
                    .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
                    .oldLayout = vk::ImageLayout::eUndefined,
                    .newLayout = vk::ImageLayout::eTransferDstOptimal,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = dst_image,
                    .subresourceRange = range,
                },
            };
            const std::array post_barriers = {
                vk::ImageMemoryBarrier{
                    .srcAccessMask = vk::AccessFlagBits::eTransferRead,
                    .dstAccessMask = vk::AccessFlagBits::eNone,
                    .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
                    .newLayout = vk::ImageLayout::eGeneral,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = src_image,
                    .subresourceRange = range,
                },
                vk::ImageMemoryBarrier{
                    .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
                    .dstAccessMask = access,
                    .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                    .newLayout = vk::ImageLayout::eGeneral,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = dst_image,
                    .subresourceRange = range,
                },
            };
            boost::container::small_vector<vk::ImageCopy, 8> copies;
            for (u32 level = 0; level < levels; level++) {
                const vk::ImageSubresourceLayers layer_range = {
                    .aspectMask = aspect,
                    .mipLevel = level,
                    .baseArrayLayer = 0,
                    .layerCount = layers,
                };
                copies.push_back(vk::ImageCopy{
                    .srcSubresource = layer_range,
                    .srcOffset = {0, 0, 0},
                    .dstSubresource = layer_range,
                    .dstOffset = {0, 0, 0},
                    .extent = {std::max(width >> level, 1u), std::max(height >> level, 1u), 1},
                });
            }
            cmdbuf.pipelineBarrier(pipeline_flags | vk::PipelineStageFlagBits::eTopOfPipe,
                                   vk::PipelineStageFlagBits::eTransfer,
                                   vk::DependencyFlagBits::eByRegion, {}, {}, pre_barriers);
            cmdbuf.copyImage(src_image, vk::ImageLayout::eTransferSrcOptimal, dst_image,
                             vk::ImageLayout::eTransferDstOptimal, copies);
            cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, pipeline_flags,
                                   vk::DependencyFlagBits::eByRegion, {}, {}, post_barriers);
        });

        runtime.Retire(std::move(handles[type]));
        handles[type] = std::move(fresh);
    }

    // Framebuffers keyed on the old generation are never used again (RasterizerCache).
    view_generation++;
    RewindBoxPerf::counters.migrated++;
    return true;
}

Surface::Surface(TextureRuntime& runtime_, const VideoCore::SurfaceParams& params,
                 const VideoCore::SurfaceFlagBits& initial_flag_bits)
    : SurfaceBase{params, initial_flag_bits}, runtime{runtime_}, instance{runtime_.GetInstance()},
      scheduler{runtime_.GetScheduler()}, traits{instance.GetTraits(pixel_format)},
      handles{Handle(instance), Handle(instance), Handle(instance), Handle(instance),
              Handle(instance)} {
    if (pixel_format == VideoCore::PixelFormat::Invalid || !traits.transfer_support) {
        return;
    }

    if (True(flags & VideoCore::SurfaceFlagBits::ShadowSource) &&
        traits.native != vk::Format::eR8G8B8A8Unorm) {
        // If the surface is a shadow source, it needs conversion
        // to be forced as it always has to be RGBA8
        traits = instance.GetTraits(VideoCore::PixelFormat::RGBA8);
        traits.needs_conversion = true;
    }

    // RewindBox (Apple GPUs): only shadow maps get the storage usage and the R32 view format
    // from the start (EnsureShaderStorage gives them later to a surface that needs them).
    shader_storage = traits.native == vk::Format::eR8G8B8A8Unorm &&
                     (True(flags & VideoCore::SurfaceFlagBits::ShadowSource) ||
                      runtime.WantsShaderStorage(addr, width, height));

    const vk::Format format = traits.native;

    ASSERT_MSG(format != vk::Format::eUndefined && levels >= 1,
               "Image allocation parameters are invalid");

    boost::container::static_vector<vk::Image, 3> raw_images;

    const vk::ImageCreateFlags flags = ImageFlags(shader_storage);
    const vk::ImageUsageFlags usage = ImageUsage(shader_storage);
    const bool need_format_list = shader_storage && instance.IsImageFormatListSupported();
    handles[Type::Base].Create(width, height, levels, texture_type, format,
                               vk::SampleCountFlagBits::e1, usage, flags, traits.aspect,
                               need_format_list, DebugName(false));
    raw_images.emplace_back(handles[Type::Base].image);

    // Upscaled image
    if (res_scale != 1) {
        handles[Type::Scaled].Create(GetScaledWidth(), GetScaledHeight(), levels, texture_type,
                                     format, vk::SampleCountFlagBits::e1, usage, flags,
                                     traits.aspect, need_format_list, DebugName(true));
        raw_images.emplace_back(handles[Type::Scaled].image);
    }

    // Upscaled+MSAA image
    if (sample_count > 1) {
        handles[Type::MultiSampled].Create(
            GetScaledWidth(), GetScaledHeight(), levels, texture_type, format,
            vk::SampleCountFlagBits(sample_count), traits.usage & ~vk::ImageUsageFlagBits::eStorage,
            flags, traits.aspect, need_format_list, DebugName(true, false, sample_count));
        raw_images.emplace_back(handles[Type::MultiSampled].image);
    }

    current = res_scale != 1 ? Type::Scaled : Type::Base;

    RewindBoxPerf::counters.created++;
    RewindBoxPerf::counters.created_bytes +=
        u64{GetInternalBytesPerPixel()} *
        (u64{width} * height + (res_scale != 1 ? u64{GetScaledWidth()} * GetScaledHeight() : 0) +
         (sample_count > 1 ? u64{GetScaledWidth()} * GetScaledHeight() * sample_count : 0));

    // New images: no clear can be held back for them.
    const auto init = [raw_images, aspect = traits.aspect](vk::CommandBuffer cmdbuf) {
        std::array<vk::ImageMemoryBarrier, 4> barriers;
        MakeInitBarriers(aspect, raw_images, barriers);
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe,
                               vk::PipelineStageFlagBits::eTopOfPipe,
                               vk::DependencyFlagBits::eByRegion, 0, nullptr, 0, nullptr,
                               raw_images.size(), barriers.data());
    };
    // RewindBox: nothing refers to new images yet: during a game render pass, their init
    // barriers run in its prologue instead of ending it.
    if (runtime.renderpass_cache.CanHoist(raw_images[0]) && scheduler.AppendToPrologue(init)) {
        RewindBoxPerf::counters.hoisted_inits++;
        return;
    }
    RewindBoxPerf::counters.split_surface += runtime.renderpass_cache.IsAnyRendering() ? 1 : 0;
    runtime.renderpass_cache.EndRendering();
    scheduler.RecordIndependent(init);
}

Surface::Surface(TextureRuntime& runtime_, const VideoCore::SurfaceBase& surface,
                 const VideoCore::Material* mat)
    : SurfaceBase{surface}, runtime{runtime_}, instance{runtime_.GetInstance()},
      scheduler{runtime_.GetScheduler()}, traits{instance.GetTraits(mat->format)},
      handles{Handle(instance), Handle(instance), Handle(instance), Handle(instance),
              Handle(instance)} {
    if (!traits.transfer_support) {
        return;
    }

    const bool has_normal = mat && mat->Map(MapType::Normal);
    const vk::Format format = traits.native;

    boost::container::static_vector<vk::Image, 4> raw_images;

    vk::ImageCreateFlags flags{};
    if (texture_type == VideoCore::TextureType::CubeMap) {
        flags |= vk::ImageCreateFlagBits::eCubeCompatible;
    }

    const std::string debug_name = DebugName(false, true);
    handles[Type::Base].Create(mat->width, mat->height, levels, texture_type, format,
                               vk::SampleCountFlagBits::e1, traits.usage, flags, traits.aspect,
                               false, debug_name);
    raw_images.emplace_back(handles[Type::Base].image);

    if (res_scale != 1) {
        handles[Type::Scaled].Create(mat->width, mat->height, levels, texture_type,
                                     vk::Format::eR8G8B8A8Unorm, vk::SampleCountFlagBits::e1,
                                     traits.usage, flags, traits.aspect, false, debug_name);
        raw_images.emplace_back(handles[Type::Scaled].image);
    }
    if (sample_count > 1) {
        handles[Type::MultiSampled].Create(
            GetScaledWidth(), GetScaledHeight(), levels, texture_type, format,
            vk::SampleCountFlagBits(sample_count), traits.usage, flags, traits.aspect, false,
            DebugName(res_scale != 1, true, sample_count));
        raw_images.emplace_back(handles[Type::MultiSampled].image);
    }
    if (has_normal) {
        handles[Type::Custom].Create(mat->width, mat->height, levels, texture_type, format,
                                     vk::SampleCountFlagBits::e1, traits.usage, flags,
                                     traits.aspect, false, debug_name);
        raw_images.emplace_back(handles[Type::Custom].image);
    }

    current = res_scale != 1 ? Type::Scaled : Type::Base;

    const auto init = [raw_images, aspect = traits.aspect](vk::CommandBuffer cmdbuf) {
        std::array<vk::ImageMemoryBarrier, 4> barriers;
        MakeInitBarriers(aspect, raw_images, barriers);
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe,
                               vk::PipelineStageFlagBits::eTopOfPipe,
                               vk::DependencyFlagBits::eByRegion, 0, nullptr, 0, nullptr,
                               raw_images.size(), barriers.data());
    };
    // Not hoisted: UploadCustom records its copy right after, relying on the pass being ended.
    RewindBoxPerf::counters.split_surface += runtime.renderpass_cache.IsAnyRendering() ? 1 : 0;
    runtime.renderpass_cache.EndRendering();
    scheduler.RecordIndependent(init);

    custom_format = mat->format;
    material = mat;
}

void Surface::Upload(const VideoCore::BufferTextureCopy& upload,
                     const VideoCore::StagingData& staging) {
    DiscardFeedbackSnapshot();
    RewindBoxPerf::counters.uploads++;
    RewindBoxPerf::counters.upload_bytes += staging.size;
    // RewindBox: during a game render pass, an upload of a color texture that no draw of the pass
    // bound and that the pass does not render into runs in the pass's prologue (before it began)
    // instead of ending it: every draw sees the same texels, and the attachments are not stored
    // and loaded back. Scaled or multisampled surfaces (a blit or a filter follows, inside a
    // render pass of its own) and depth-stencil ones (virtual stencil state) end the pass as
    // before.
    const bool hoistable = res_scale == 1 && sample_count == 1 &&
                           (type == SurfaceType::Color || type == SurfaceType::Texture) &&
                           runtime.renderpass_cache.CanHoist(Image(Type::Base)) &&
                           !runtime.renderpass_cache.FindDeferredClear(Image(Type::Base));
    if (!hoistable) {
        RewindBoxPerf::counters.split_upload += runtime.renderpass_cache.IsAnyRendering() ? 1 : 0;
        runtime.renderpass_cache.EndRendering();
    }

    const RecordParams params = {
        .aspect = Aspect(),
        .pipeline_flags = PipelineStageFlags(),
        .src_access = AccessFlags(),
        .src_image = Image(Type::Base),
    };

    // RewindBox: an upload of the whole first level of a D24S8 surface replaces its stencil
    // plane (no need to write the virtual value first); one value everywhere keeps it virtual.
    bool uniform_stencil = false;
    u8 uploaded_stencil = 0;
    if (pixel_format == PixelFormat::D24S8 && upload.texture_level == 0 &&
        upload.texture_rect.left == 0 && upload.texture_rect.bottom == 0 &&
        upload.texture_rect.GetWidth() == width && upload.texture_rect.GetHeight() == height) {
        stencil_virtual = false;
        const u32 pixels = upload.texture_rect.GetWidth() * upload.texture_rect.GetHeight();
        const u8* data = staging.mapped.data(); // linear d24s8 words, as UnpackDepthStencil reads
        uniform_stencil = pixels > 0 && staging.mapped.size() >= 4ull * pixels;
        uploaded_stencil = uniform_stencil ? data[0] : 0; // d24s8 & 0xFF (UnpackDepthStencil)
        for (u32 i = 1; uniform_stencil && i < pixels; i++) {
            uniform_stencil = data[4 * i] == uploaded_stencil;
        }
    }
    const auto copy = [buffer = runtime.upload_buffer.Handle(), format = traits.native, params,
                       staging, upload](vk::CommandBuffer cmdbuf) {
        boost::container::static_vector<vk::BufferImageCopy, 2> buffer_image_copies;

        const auto rect = upload.texture_rect;
        buffer_image_copies.emplace_back(vk::BufferImageCopy{
            .bufferOffset = upload.buffer_offset,
            .bufferRowLength = rect.GetWidth(),
            .bufferImageHeight = rect.GetHeight(),
            .imageSubresource{
                .aspectMask = params.aspect,
                .mipLevel = upload.texture_level,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
            .imageOffset = {static_cast<s32>(rect.left), static_cast<s32>(rect.bottom), 0},
            .imageExtent = {rect.GetWidth(), rect.GetHeight(), 1},
        });

        if (params.aspect & vk::ImageAspectFlagBits::eStencil) {
            buffer_image_copies[0].imageSubresource.aspectMask = vk::ImageAspectFlagBits::eDepth;

            vk::BufferImageCopy& stencil_copy =
                buffer_image_copies.emplace_back(buffer_image_copies[0]);
            stencil_copy = buffer_image_copies[0];
            stencil_copy.bufferOffset += UnpackDepthStencil(staging, format);
            stencil_copy.imageSubresource.aspectMask = vk::ImageAspectFlagBits::eStencil;
        }

        const vk::ImageMemoryBarrier read_barrier = {
            .srcAccessMask = params.src_access,
            .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eTransferDstOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = params.src_image,
            .subresourceRange = MakeSubresourceRange(params.aspect, upload.texture_level),
        };
        const vk::ImageMemoryBarrier write_barrier = {
            .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
            .dstAccessMask = params.src_access,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = vk::ImageLayout::eGeneral,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = params.src_image,
            .subresourceRange = MakeSubresourceRange(params.aspect, upload.texture_level),
        };

        cmdbuf.pipelineBarrier(params.pipeline_flags, vk::PipelineStageFlagBits::eTransfer,
                               vk::DependencyFlagBits::eByRegion, {}, {}, read_barrier);

        cmdbuf.copyBufferToImage(buffer, params.src_image, vk::ImageLayout::eTransferDstOptimal,
                                 buffer_image_copies);

        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, params.pipeline_flags,
                               vk::DependencyFlagBits::eByRegion, {}, {}, write_barrier);
    };
    if (hoistable && scheduler.AppendToPrologue(copy)) {
        RewindBoxPerf::counters.hoisted_uploads++;
    } else {
        if (hoistable) {
            // The worker may have run the prologue already (explicit dispatch): as before.
            RewindBoxPerf::counters.split_upload++;
            runtime.renderpass_cache.EndRendering();
        }
        runtime.ResolveClears({this});
        scheduler.RecordIndependent(copy);
    }

    runtime.upload_buffer.Commit(staging.size);
    if (uniform_stencil) {
        stencil_virtual = true;
        stencil_value = uploaded_stencil;
    }

    if (res_scale != 1) {
        ASSERT_MSG(handles[Type::Scaled], "Scaled allocation missing during upload");

        const VideoCore::TextureBlit blit = {
            .src_level = upload.texture_level,
            .dst_level = upload.texture_level,
            .src_rect = upload.texture_rect,
            .dst_rect = upload.texture_rect * res_scale,
        };
        if ((type != SurfaceType::Color && type != SurfaceType::Texture) ||
            !runtime.blit_helper.Filter(*this, blit)) {
            BlitScale(blit, true);
        }
    }
}

void Surface::UploadCustom(const VideoCore::Material* material, u32 level) {
    DiscardFeedbackSnapshot();
    const u32 width = material->width;
    const u32 height = material->height;
    const auto color = material->textures[0];
    const Common::Rectangle rect{0U, height, width, 0U};

    const auto upload = [&](Type type, VideoCore::CustomTexture* texture) {
        const u32 custom_size = static_cast<u32>(texture->data.size());
        const RecordParams params = {
            .aspect = vk::ImageAspectFlagBits::eColor,
            .pipeline_flags = PipelineStageFlags(),
            .src_access = AccessFlags(),
            .src_image = Image(type),
        };

        const auto [data, offset, invalidate] = runtime.upload_buffer.Map(custom_size, 0);
        std::memcpy(data, texture->data.data(), custom_size);
        runtime.upload_buffer.Commit(custom_size);

        scheduler.Record([buffer = runtime.upload_buffer.Handle(), level, params, rect,
                          offset = offset](vk::CommandBuffer cmdbuf) {
            const vk::BufferImageCopy buffer_image_copy = {
                .bufferOffset = offset,
                .bufferRowLength = 0,
                .bufferImageHeight = rect.GetHeight(),
                .imageSubresource{
                    .aspectMask = params.aspect,
                    .mipLevel = level,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
                .imageOffset = {static_cast<s32>(rect.left), static_cast<s32>(rect.bottom), 0},
                .imageExtent = {rect.GetWidth(), rect.GetHeight(), 1},
            };

            const vk::ImageMemoryBarrier read_barrier = {
                .srcAccessMask = params.src_access,
                .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = params.src_image,
                .subresourceRange = MakeSubresourceRange(params.aspect, level),
            };
            const vk::ImageMemoryBarrier write_barrier = {
                .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
                .dstAccessMask = params.src_access,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = params.src_image,
                .subresourceRange = MakeSubresourceRange(params.aspect, level),
            };

            cmdbuf.pipelineBarrier(params.pipeline_flags, vk::PipelineStageFlagBits::eTransfer,
                                   vk::DependencyFlagBits::eByRegion, {}, {}, read_barrier);

            cmdbuf.copyBufferToImage(buffer, params.src_image, vk::ImageLayout::eTransferDstOptimal,
                                     buffer_image_copy);

            cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, params.pipeline_flags,
                                   vk::DependencyFlagBits::eByRegion, {}, {}, write_barrier);
        });
    };

    upload(Type::Base, color);
    if (auto* texture = material->textures[u32(MapType::Normal)]) {
        upload(Type::Custom, texture);
    }
}

void Surface::Download(const VideoCore::BufferTextureCopy& download,
                       const VideoCore::StagingData& staging) {
    RewindBoxPerf::counters.downloads++;
    SCOPE_EXIT({
        scheduler.Finish();
        runtime.download_buffer.Commit(staging.size);
    });

    RewindBoxPerf::counters.split_other += runtime.renderpass_cache.IsAnyRendering() ? 1 : 0;
    runtime.renderpass_cache.EndRendering();

    if (pixel_format == PixelFormat::D24S8) {
        runtime.MaterializeStencil(*this);
        runtime.blit_helper.DepthToBuffer(*this, runtime.download_buffer.Handle(), download);
        return;
    }

    if (res_scale != 1) {
        const VideoCore::TextureBlit blit = {
            .src_level = download.texture_level,
            .dst_level = download.texture_level,
            .src_rect = download.texture_rect * res_scale,
            .dst_rect = download.texture_rect,
        };

        BlitScale(blit, false);
    }

    const RecordParams params = {
        .aspect = Aspect(),
        .pipeline_flags = PipelineStageFlags(),
        .src_access = AccessFlags(),
        .src_image = Image(Type::Base),
    };

    scheduler.Record(
        [buffer = runtime.download_buffer.Handle(), params, download](vk::CommandBuffer cmdbuf) {
            const auto rect = download.texture_rect;
            const vk::BufferImageCopy buffer_image_copy = {
                .bufferOffset = download.buffer_offset,
                .bufferRowLength = rect.GetWidth(),
                .bufferImageHeight = rect.GetHeight(),
                .imageSubresource{
                    .aspectMask = params.aspect,
                    .mipLevel = download.texture_level,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
                .imageOffset = {static_cast<s32>(rect.left), static_cast<s32>(rect.bottom), 0},
                .imageExtent = {rect.GetWidth(), rect.GetHeight(), 1},
            };

            const vk::ImageMemoryBarrier read_barrier = {
                .srcAccessMask = vk::AccessFlagBits::eMemoryWrite,
                .dstAccessMask = vk::AccessFlagBits::eTransferRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = params.src_image,
                .subresourceRange = MakeSubresourceRange(params.aspect, download.texture_level),
            };
            const vk::ImageMemoryBarrier image_write_barrier = {
                .srcAccessMask = vk::AccessFlagBits::eNone,
                .dstAccessMask = vk::AccessFlagBits::eMemoryWrite,
                .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = params.src_image,
                .subresourceRange = MakeSubresourceRange(params.aspect, download.texture_level),
            };
            const vk::MemoryBarrier memory_write_barrier = {
                .srcAccessMask = vk::AccessFlagBits::eMemoryWrite,
                .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite,
            };

            cmdbuf.pipelineBarrier(params.pipeline_flags, vk::PipelineStageFlagBits::eTransfer,
                                   vk::DependencyFlagBits::eByRegion, {}, {}, read_barrier);

            cmdbuf.copyImageToBuffer(params.src_image, vk::ImageLayout::eTransferSrcOptimal, buffer,
                                     buffer_image_copy);

            cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, params.pipeline_flags,
                                   vk::DependencyFlagBits::eByRegion, memory_write_barrier, {},
                                   image_write_barrier);
        });
}

void Surface::ScaleUp(u32 new_scale, u8 new_sample_count) {
    DiscardFeedbackSnapshot();
    // RewindBox: the same usage as the base image (storage and R32 views for shadow maps only).
    const vk::ImageCreateFlags flags = ImageFlags(shader_storage);
    const bool need_format_list = shader_storage && instance.IsImageFormatListSupported();

    const bool res_scale_modified = res_scale != new_scale;
    if (res_scale_modified && new_scale > 1) {
        res_scale = new_scale;

        if (handles[Type::Scaled]) {
            runtime.ResolveClears({this});
            runtime.Retire(std::move(handles[Type::Scaled]));
        }
        handles[Type::Scaled].Create(GetScaledWidth(), GetScaledHeight(), levels, texture_type,
                                     traits.native, vk::SampleCountFlagBits::e1,
                                     ImageUsage(shader_storage), flags, traits.aspect,
                                     need_format_list, DebugName(true));
        current = Type::Scaled;

        if (handles[Type::Copy]) {
            runtime.Retire(std::move(handles[Type::Copy]));
        }

        runtime.renderpass_cache.EndRendering();
        scheduler.Record(
            [raw_images = std::array{Image()}, aspect = traits.aspect](vk::CommandBuffer cmdbuf) {
                std::array<vk::ImageMemoryBarrier, 1> barriers;
                MakeInitBarriers(aspect, 1, raw_images, barriers);
                cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe,
                                       vk::PipelineStageFlagBits::eTopOfPipe,
                                       vk::DependencyFlagBits::eByRegion, {}, {}, barriers);
            });

        for (u32 level = 0; level < levels; level++) {
            const VideoCore::TextureBlit blit = {
                .src_level = level,
                .dst_level = level,
                .src_rect = GetRect(level),
                .dst_rect = GetScaledRect(level),
            };
            BlitScale(blit, true);
        }
    }

    if ((res_scale_modified || sample_count != new_sample_count) && new_sample_count > 1) {
        sample_count = new_sample_count;
        if (handles[Type::MultiSampled]) {
            runtime.ResolveClears({this});
            runtime.Retire(std::move(handles[Type::MultiSampled]));
        }
        handles[Type::MultiSampled].Create(
            GetScaledWidth(), GetScaledHeight(), levels, texture_type, traits.native,
            vk::SampleCountFlagBits(sample_count), traits.usage & ~vk::ImageUsageFlagBits::eStorage,
            flags, traits.aspect, need_format_list, DebugName(res_scale != 1, false, sample_count));

        // The multi-sampled image is just a transient image that is almost always immediately
        // resolved into the current image, and should not be representative of the entire surface!
        //
        // current = Type::MultiSampled;

        runtime.renderpass_cache.EndRendering();
        scheduler.Record([raw_images = std::array{Image(Type::MultiSampled)},
                          aspect = traits.aspect](vk::CommandBuffer cmdbuf) {
            std::array<vk::ImageMemoryBarrier, 1> barriers;
            MakeInitBarriers(aspect, 1, raw_images, barriers);
            cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe,
                                   vk::PipelineStageFlagBits::eTopOfPipe,
                                   vk::DependencyFlagBits::eByRegion, {}, {}, barriers);
        });
    }
}

u32 Surface::GetInternalBytesPerPixel() const {
    // Request 5 bytes for D24S8 as well because we can use the
    // extra space when deinterleaving the data during upload
    if (traits.native == vk::Format::eD24UnormS8Uint) {
        return 5;
    }

    return vk::blockSize(traits.native);
}

vk::AccessFlags Surface::AccessFlags() const noexcept {
    const bool is_color = static_cast<bool>(Aspect() & vk::ImageAspectFlagBits::eColor);
    const vk::AccessFlags attachment_flags =
        is_color
            ? vk::AccessFlagBits::eColorAttachmentRead | vk::AccessFlagBits::eColorAttachmentWrite
            : vk::AccessFlagBits::eDepthStencilAttachmentRead |
                  vk::AccessFlagBits::eDepthStencilAttachmentWrite;

    return vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eTransferRead |
           vk::AccessFlagBits::eTransferWrite |
           (is_framebuffer ? attachment_flags : vk::AccessFlagBits::eNone) |
           (is_storage ? vk::AccessFlagBits::eShaderWrite : vk::AccessFlagBits::eNone);
}

vk::PipelineStageFlags Surface::PipelineStageFlags() const noexcept {
    const bool is_color = static_cast<bool>(Aspect() & vk::ImageAspectFlagBits::eColor);
    const vk::PipelineStageFlags attachment_flags =
        is_color ? vk::PipelineStageFlagBits::eColorAttachmentOutput
                 : vk::PipelineStageFlagBits::eEarlyFragmentTests |
                       vk::PipelineStageFlagBits::eLateFragmentTests;

    return vk::PipelineStageFlagBits::eTransfer | vk::PipelineStageFlagBits::eFragmentShader |
           (is_framebuffer ? attachment_flags : vk::PipelineStageFlagBits::eNone) |
           (is_storage ? vk::PipelineStageFlagBits::eComputeShader
                       : vk::PipelineStageFlagBits::eNone);
}

vk::ImageView Surface::CopyImageView(std::optional<Common::Rectangle<u32>> blend_rect,
                                     std::optional<u32> channel_reads,
                                     bool stream_feedback) noexcept {
    auto& copy_handle = handles[Type::Copy];
    vk::ImageLayout copy_layout = vk::ImageLayout::eGeneral;
    if (!copy_handle) {
        DiscardFeedbackSnapshot();
        vk::ImageCreateFlags flags{};
        if (texture_type == VideoCore::TextureType::CubeMap) {
            flags |= vk::ImageCreateFlagBits::eCubeCompatible;
        }
        // RewindBox: sampled only, never written by shaders (compressible on Apple GPUs).
        copy_handle.Create(GetScaledWidth(), GetScaledHeight(), levels, texture_type, traits.native,
                           vk::SampleCountFlagBits::e1,
                           traits.usage & ~vk::ImageUsageFlagBits::eStorage, flags, traits.aspect,
                           false);
        copy_layout = vk::ImageLayout::eUndefined;
    }

    const RecordParams params = {
        .aspect = Aspect(),
        .pipeline_flags = PipelineStageFlags(),
        .src_access = AccessFlags(),
        .src_image = Image(),
        .dst_image = copy_handle.image,
    };

    const u32 width = GetScaledWidth();
    const u32 height = GetScaledHeight();
    const FeedbackCopy::Rect full{0, height, width, 0};
    auto copy = FeedbackCopy::Single(full);
    bool keep_general = false;
#if defined(IOS) && defined(HAVE_LIBRETRO)
    const bool track_guest_snapshot = !blend_rect && instance.GetVendorID() == 0x106B &&
                                      levels == 1 && sample_count == 1 && !IsCustom() &&
                                      !HasShaderStorage() && !is_storage &&
                                      texture_type != VideoCore::TextureType::CubeMap &&
                                      Aspect() == vk::ImageAspectFlagBits::eColor;
    if (track_guest_snapshot) {
        const auto version = ModificationTick();
        const auto control = feedback_snapshot.RefreshArea(version, full);
        // Snake Eater repeatedly samples a just-rendered color target.
        // Its persistent copy can stay GENERAL after the first transfer.
        // Split damage is independent of channel reuse (all channels if off).
        keep_general = stream_feedback && copy_layout == vk::ImageLayout::eGeneral;
        if (channel_reads || stream_feedback) {
            copy = feedback_snapshot.Request(version, full, channel_reads.value_or(15),
                                             stream_feedback);
            if (channel_reads)
                runtime.channel_gate.Record(copy.Pixels() < FeedbackCopy::Area(control));
        } else {
            copy = FeedbackCopy::Single(control);
        }
        if (stream_feedback && RewindBoxPerf::Enabled()) {
            auto& c = RewindBoxPerf::counters;
            c.fb_general += keep_general && copy.count;
            c.fb_split += copy.count > 1;
            if (copy.count > 1) {
                FeedbackCopy::Rect box{};
                for (u32 i = 0; i < copy.count; ++i)
                    box = FeedbackCopy::Bounds(box, copy.regions[i]);
                c.fb_split_pixels += FeedbackCopy::Area(box) - copy.Pixels();
            }
        }
        if (channel_reads && RewindBoxPerf::Enabled()) {
            auto& c = RewindBoxPerf::counters;
            ++c.channel_requests;
            c.channel_subset += *channel_reads != 15;
            c.channel_control_copies += control.left != control.right;
            c.channel_actual_copies += copy.count != 0;
            c.channel_control_pixels += FeedbackCopy::Area(control);
            c.channel_actual_pixels += copy.Pixels();
        }
        if (!copy.count) {
            if (RewindBoxPerf::Enabled()) {
                ++RewindBoxPerf::counters.fb_guest_reused;
                RewindBoxPerf::counters.fb_full_pixels += u64{width} * height;
            }
            return copy_handle.image_views[ViewType::Sample];
        }
    } else {
        // The blend path may update only its scissor in this same copy image.
        feedback_snapshot.Reset();
    }
    // Keep existing full-size image/view and synchronization. Only reduce
    // the transfer extent for single-level, single-sample ordinary color
    // targets with an in-bounds nonempty scissor. The shader only reads
    // pixels inside that same scissor, so outside texels need not be refreshed.
    if (instance.GetVendorID() == 0x106B && blend_rect && levels == 1 && sample_count == 1 &&
        !IsCustom() && texture_type != VideoCore::TextureType::CubeMap &&
        Aspect() == vk::ImageAspectFlagBits::eColor && blend_rect->left < blend_rect->right &&
        blend_rect->bottom < blend_rect->top && blend_rect->right <= width &&
        blend_rect->top <= height) {
        copy = FeedbackCopy::Single(*blend_rect);
    }
#else
    (void)blend_rect;
    (void)channel_reads;
    (void)stream_feedback;
#endif
    auto& counters = RewindBoxPerf::counters;
    counters.fb_copies++;
    if (RewindBoxPerf::Enabled()) {
        if (levels == 1) {
            counters.fb_partial_copies += copy.Pixels() < FeedbackCopy::Area(full);
            counters.fb_copy_pixels += copy.Pixels();
            counters.fb_full_pixels += FeedbackCopy::Area(full);
        } else {
            for (u32 level = 0; level < levels; ++level) {
                const u64 pixels =
                    u64{std::max(width >> level, 1u)} * std::max(height >> level, 1u);
                counters.fb_copy_pixels += pixels;
                counters.fb_full_pixels += pixels;
            }
        }
    }
    runtime.renderpass_cache.EndRendering();
    runtime.ResolveClears({this});
    scheduler.RecordIndependent(
        [params, copy_layout, levels = this->levels, copy, keep_general](vk::CommandBuffer cmdbuf) {
            std::array pre_barriers = {
                vk::ImageMemoryBarrier{
                    .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
                    .dstAccessMask = vk::AccessFlagBits::eTransferRead,
                    .oldLayout = vk::ImageLayout::eGeneral,
                    .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = params.src_image,
                    .subresourceRange = MakeSubresourceRange(params.aspect, 0, levels),
                },
                vk::ImageMemoryBarrier{
                    .srcAccessMask = vk::AccessFlagBits::eShaderRead,
                    .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
                    .oldLayout = copy_layout,
                    .newLayout = vk::ImageLayout::eTransferDstOptimal,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = params.dst_image,
                    .subresourceRange = MakeSubresourceRange(params.aspect, 0, levels),
                },
            };
            std::array post_barriers = {
                vk::ImageMemoryBarrier{
                    .srcAccessMask = vk::AccessFlagBits::eTransferRead,
                    .dstAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
                    .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
                    .newLayout = vk::ImageLayout::eGeneral,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = params.src_image,
                    .subresourceRange = MakeSubresourceRange(params.aspect, 0, levels),
                },
                vk::ImageMemoryBarrier{
                    .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
                    .dstAccessMask = vk::AccessFlagBits::eShaderRead,
                    .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                    .newLayout = vk::ImageLayout::eGeneral,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = params.dst_image,
                    .subresourceRange = MakeSubresourceRange(params.aspect, 0, levels),
                },
            };

            boost::container::small_vector<vk::ImageCopy, 3> image_copies;
            // Multiple regions are possible only on single-level color images.
            const u32 count = levels == 1 ? copy.count : levels;
            for (u32 i = 0; i < count; ++i) {
                const u32 level = levels == 1 ? 0 : i;
                const auto rect = copy.regions[levels == 1 ? i : 0];
                const vk::Offset3D offset{static_cast<s32>(rect.left),
                                          static_cast<s32>(rect.bottom), 0};
                image_copies.push_back(vk::ImageCopy{
                    .srcSubresource{
                        .aspectMask = vk::ImageAspectFlagBits::eColor,
                        .mipLevel = level,
                        .baseArrayLayer = 0,
                        .layerCount = 1,
                    },
                    .srcOffset = offset,
                    .dstSubresource{
                        .aspectMask = vk::ImageAspectFlagBits::eColor,
                        .mipLevel = level,
                        .baseArrayLayer = 0,
                        .layerCount = 1,
                    },
                    .dstOffset = offset,
                    .extent = {std::max(rect.GetWidth() >> level, 1u),
                               std::max(rect.GetHeight() >> level, 1u), 1},
                });
            }

            if (keep_general) {
                // Both images are already in GENERAL, which permits copies. Keep
                // image-scoped hazards, including transfer writes from clears,
                // shader reads of the old snapshot, and destination blending.
                for (auto& barrier : pre_barriers)
                    barrier.newLayout = vk::ImageLayout::eGeneral;
                for (auto& barrier : post_barriers)
                    barrier.oldLayout = vk::ImageLayout::eGeneral;
                pre_barriers[0].srcAccessMask |= vk::AccessFlagBits::eTransferWrite;
                pre_barriers[1].srcAccessMask |= vk::AccessFlagBits::eTransferWrite;
                post_barriers[0].dstAccessMask |= vk::AccessFlagBits::eColorAttachmentRead;
            }
            cmdbuf.pipelineBarrier(params.pipeline_flags, vk::PipelineStageFlagBits::eTransfer,
                                   vk::DependencyFlagBits::eByRegion, {}, {}, pre_barriers);

            cmdbuf.copyImage(params.src_image, pre_barriers[0].newLayout, params.dst_image,
                             pre_barriers[1].newLayout, image_copies);

            cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, params.pipeline_flags,
                                   vk::DependencyFlagBits::eByRegion, {}, {}, post_barriers);
        });

#if defined(IOS) && defined(HAVE_LIBRETRO)
    if (track_guest_snapshot && !channel_reads) {
        feedback_snapshot.Copied(ModificationTick());
    }
#endif
    return copy_handle.image_views[ViewType::Sample];
}

vk::ImageView Surface::ImageView(ViewType view_type, Type type) noexcept {
    auto& handle = handles[type == Type::Current ? current : type];
    if (auto image_view = handle.image_views[view_type]) {
        return image_view;
    }

    auto aspect = traits.aspect;

    if (view_type == ViewType::Storage) {
        ASSERT_MSG(traits.storage_support,
                   "Creating a storage-view for format({}) which doesn't have storage-support!",
                   vk::to_string(traits.native));
        is_storage = true;
    }
    if (view_type == ViewType::Depth || view_type == ViewType::Stencil) {
        ASSERT(this->type == SurfaceType::DepthStencil);
        aspect = view_type == ViewType::Depth ? vk::ImageAspectFlagBits::eDepth
                                              : vk::ImageAspectFlagBits::eStencil;
    }

    const vk::ImageViewCreateInfo view_info = {
        .image = handle.image,
        .viewType = vk::ImageViewType::e2D,
        .format = view_type == ViewType::Storage ? vk::Format::eR32Uint : traits.native,
        .subresourceRange{
            .aspectMask = aspect,
            .baseMipLevel = 0,
            .levelCount = (view_type == ViewType::Mip0 || view_type == ViewType::Storage)
                              ? 1u
                              : VK_REMAINING_MIP_LEVELS,
            .baseArrayLayer = 0,
            .layerCount = VK_REMAINING_ARRAY_LAYERS,
        },
    };
    handle.image_views[view_type] = instance.GetDevice().createImageView(view_info);
    return handle.image_views[view_type];
}

vk::Framebuffer Surface::Framebuffer(Type type) noexcept {
    type = (type == Type::Current) ? current : type;
    auto& handle = handles[type];
    if (handle.framebuffer) {
        return handle.framebuffer;
    }

    const bool is_depth =
        this->type == SurfaceType::Depth || this->type == SurfaceType::DepthStencil;
    const auto color_format = is_depth ? PixelFormat::Invalid : pixel_format;
    const auto depth_format = is_depth ? pixel_format : PixelFormat::Invalid;

    boost::container::small_vector<vk::ImageView, 2> image_views;
    if (sample_count > 1) {
        // Main surface + MSAA surface
        image_views.emplace_back(ImageView(ViewType::Mip0, current));
        image_views.emplace_back(ImageView(ViewType::Mip0, Type::MultiSampled));
    } else {
        image_views.emplace_back(ImageView(ViewType::Mip0, type));
    }

    const vk::FramebufferCreateInfo framebuffer_info = {
        .renderPass =
            runtime.renderpass_cache.GetRenderpass(color_format, depth_format, false, sample_count),
        .attachmentCount = static_cast<u32>(image_views.size()),
        .pAttachments = image_views.data(),
        .width = handle.width,
        .height = handle.height,
        .layers = handle.layers,
    };
    handle.framebuffer = instance.GetDevice().createFramebuffer(framebuffer_info);
    return handle.framebuffer;
}

void Surface::BlitScale(const VideoCore::TextureBlit& blit, bool up_scale) {
    const bool is_depth_stencil = pixel_format == PixelFormat::D24S8;
    if (is_depth_stencil && !traits.blit_support) {
        LOG_WARNING(Render_Vulkan, "Depth scale unsupported by hardware");
        return;
    }

    const auto src_type = up_scale ? Type::Base : Type::Scaled;
    const auto dst_type = up_scale ? Type::Scaled : Type::Base;

    runtime.ResolveClears({this});
    scheduler.RecordIndependent([src_image = Image(src_type), aspect = Aspect(),
                                 filter = vk::Filter::eNearest, dst_image = Image(dst_type),
                                 blit](vk::CommandBuffer render_cmdbuf) {
        const std::array source_offsets = {
            vk::Offset3D{static_cast<s32>(blit.src_rect.left),
                         static_cast<s32>(blit.src_rect.bottom), 0},
            vk::Offset3D{static_cast<s32>(blit.src_rect.right), static_cast<s32>(blit.src_rect.top),
                         1},
        };

        const std::array dest_offsets = {
            vk::Offset3D{static_cast<s32>(blit.dst_rect.left),
                         static_cast<s32>(blit.dst_rect.bottom), 0},
            vk::Offset3D{static_cast<s32>(blit.dst_rect.right), static_cast<s32>(blit.dst_rect.top),
                         1},
        };

        const vk::ImageBlit blit_area = {
            .srcSubresource{
                .aspectMask = aspect,
                .mipLevel = blit.src_level,
                .baseArrayLayer = blit.src_layer,
                .layerCount = 1,
            },
            .srcOffsets = source_offsets,
            .dstSubresource{
                .aspectMask = aspect,
                .mipLevel = blit.dst_level,
                .baseArrayLayer = blit.dst_layer,
                .layerCount = 1,
            },
            .dstOffsets = dest_offsets,
        };

        const std::array read_barriers = {
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eMemoryWrite,
                .dstAccessMask = vk::AccessFlagBits::eTransferRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange = MakeSubresourceRange(aspect, blit.src_level),
            },
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eShaderRead |
                                 vk::AccessFlagBits::eDepthStencilAttachmentRead |
                                 vk::AccessFlagBits::eColorAttachmentRead |
                                 vk::AccessFlagBits::eTransferRead,
                .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_image,
                .subresourceRange = MakeSubresourceRange(aspect, blit.dst_level),
            },
        };
        const std::array write_barriers = {
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eNone,
                .dstAccessMask = vk::AccessFlagBits::eMemoryWrite | vk::AccessFlagBits::eMemoryRead,
                .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange = MakeSubresourceRange(aspect, blit.src_level),
            },
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
                .dstAccessMask = vk::AccessFlagBits::eMemoryWrite | vk::AccessFlagBits::eMemoryRead,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_image,
                .subresourceRange = MakeSubresourceRange(aspect, blit.dst_level),
            },
        };

        render_cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                                      vk::PipelineStageFlagBits::eTransfer,
                                      vk::DependencyFlagBits::eByRegion, {}, {}, read_barriers);

        render_cmdbuf.blitImage(src_image, vk::ImageLayout::eTransferSrcOptimal, dst_image,
                                vk::ImageLayout::eTransferDstOptimal, blit_area, filter);

        render_cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                                      vk::PipelineStageFlagBits::eAllCommands,
                                      vk::DependencyFlagBits::eByRegion, {}, {}, write_barriers);
    });
}

Framebuffer::Framebuffer(TextureRuntime& runtime, const VideoCore::FramebufferParams& params,
                         Surface* color, Surface* depth)
    : VideoCore::FramebufferParams{params}, instance{runtime.GetInstance()},
      res_scale{color ? color->res_scale : (depth ? depth->res_scale : 1u)},
      sample_count{color ? color->sample_count : (depth ? depth->sample_count : u8(1u))} {
    auto& renderpass_cache = runtime.GetRenderpassCache();
    if (shadow_rendering && !color) {
        return;
    }

    width = height = std::numeric_limits<u32>::max();

    u32 num_attachments{};
    std::array<vk::ImageView, 4> attachments;

    const auto prepare = [&](u32 index, Surface* surface) {
        const auto extent = surface->RealExtent();
        width = std::min(width, extent.width);
        height = std::min(height, extent.height);
        formats[index] = surface->pixel_format;
        images[index] = surface->Image();
        aspects[index] = surface->Aspect();
        image_views[index] = surface->FramebufferView();
    };

    if (shadow_rendering) {
        const auto extent = color->RealExtent();
        width = extent.width;
        height = extent.height;
        render_pass = renderpass_cache.GetRenderpass(PixelFormat::Invalid, PixelFormat::Invalid,
                                                     false, sample_count);
        images[0] = color->Image();
        image_views[0] = color->StorageView();
        aspects[0] = vk::ImageAspectFlagBits::eColor;
    } else {
        if (color) {
            prepare(0, color);
            attachments[num_attachments++] = image_views[0];
        }
        if (depth) {
            prepare(1, depth);
            attachments[num_attachments++] = image_views[1];
        }

        // MSAA attachments
        if (sample_count > 1) {
            if (color) {
                images[2] = color->Image(Type::MultiSampled);
                image_views[2] = color->ImageView(ViewType::Mip0, Type::MultiSampled);
                aspects[2] = color->Aspect();
                attachments[num_attachments++] = image_views[2];
            }
            if (depth) {
                images[3] = depth->Image(Type::MultiSampled);
                image_views[3] = depth->ImageView(ViewType::Mip0, Type::MultiSampled);
                aspects[3] = depth->Aspect();
                attachments[num_attachments++] = image_views[3];
            }
        }
        render_pass = renderpass_cache.GetRenderpass(formats[0], formats[1], false, sample_count);
    }

    const vk::FramebufferCreateInfo framebuffer_info = {
        .renderPass = render_pass,
        .attachmentCount = num_attachments,
        .pAttachments = attachments.data(),
        .width = width,
        .height = height,
        .layers = 1,
    };
    framebuffer = instance.GetDevice().createFramebuffer(framebuffer_info);
}

Framebuffer::~Framebuffer() {
    for (const auto& [key, handle] : trimmed) {
        instance.GetDevice().destroyFramebuffer(handle);
    }
    if (framebuffer) {
        instance.GetDevice().destroyFramebuffer(framebuffer);
    }
}

vk::Framebuffer Framebuffer::Trimmed(u32 w, u32 h) const {
    const u64 key = (u64{w} << 32) | h;
    for (const auto& [k, handle] : trimmed) {
        if (k == key) {
            return handle;
        }
    }
    // Never evict a framebuffer while queued GPU work may reference it.
    if (trimmed.size() >= 16) {
        return {};
    }
    std::array<vk::ImageView, 2> attachments{};
    u32 num_attachments = 0;
    for (u32 i = 0; i < 2; i++) {
        if (image_views[i]) {
            attachments[num_attachments++] = image_views[i];
        }
    }
    const vk::FramebufferCreateInfo framebuffer_info = {
        .renderPass = render_pass,
        .attachmentCount = num_attachments,
        .pAttachments = attachments.data(),
        .width = w,
        .height = h,
        .layers = 1,
    };
    const vk::Framebuffer handle = instance.GetDevice().createFramebuffer(framebuffer_info);
    trimmed.emplace_back(key, handle);
    return handle;
}

Sampler::Sampler(TextureRuntime& runtime, const VideoCore::SamplerParams& params) {
    using TextureConfig = VideoCore::SamplerParams::TextureConfig;

    const Instance& instance = runtime.GetInstance();
    const vk::PhysicalDeviceProperties properties = instance.GetPhysicalDevice().getProperties();
    const bool use_border_color =
        instance.IsCustomBorderColorSupported() && (params.wrap_s == TextureConfig::ClampToBorder ||
                                                    params.wrap_t == TextureConfig::ClampToBorder);

    const auto color = PicaToVK::ColorRGBA8(params.border_color);
    const vk::SamplerCustomBorderColorCreateInfoEXT border_color_info = {
        .customBorderColor = MakeClearColorValue(color),
        .format = vk::Format::eUndefined,
    };

    const vk::Filter mag_filter = PicaToVK::TextureFilterMode(params.mag_filter);
    const vk::Filter min_filter = PicaToVK::TextureFilterMode(params.min_filter);
    const vk::SamplerMipmapMode mipmap_mode = PicaToVK::TextureMipFilterMode(params.mip_filter);
    const vk::SamplerAddressMode wrap_u = PicaToVK::WrapMode(params.wrap_s);
    const vk::SamplerAddressMode wrap_v = PicaToVK::WrapMode(params.wrap_t);
    const float lod_min = static_cast<float>(params.lod_min);
    const float lod_max = static_cast<float>(params.lod_max);

    // Do not apply anisotropic filtering if nearest filtering is used at all, as drivers
    // are only recommended (not enforced) to follow the mag/min filter in such cases.
    // Adreno drivers are an example of this, as they force linear filtering when using
    // anisotropic filtering.
    const bool use_anisotropy = instance.IsAnisotropicFilteringSupported() &&
                                mag_filter == vk::Filter::eLinear &&
                                min_filter == vk::Filter::eLinear;

    const vk::SamplerCreateInfo sampler_info = {
        .pNext = use_border_color ? &border_color_info : nullptr,
        .magFilter = mag_filter,
        .minFilter = min_filter,
        .mipmapMode = mipmap_mode,
        .addressModeU = wrap_u,
        .addressModeV = wrap_v,
        .mipLodBias = 0,
        .anisotropyEnable = use_anisotropy,
        .maxAnisotropy = use_anisotropy ? properties.limits.maxSamplerAnisotropy : 1.0f,
        .compareEnable = false,
        .compareOp = vk::CompareOp::eAlways,
        .minLod = lod_min,
        .maxLod = lod_max,
        .borderColor =
            use_border_color ? vk::BorderColor::eFloatCustomEXT : vk::BorderColor::eIntOpaqueBlack,
        .unnormalizedCoordinates = false,
    };
    sampler = instance.GetDevice().createSamplerUnique(sampler_info);
}

Sampler::~Sampler() = default;

DebugScope::DebugScope(TextureRuntime& runtime, Common::Vec4f color, std::string_view label)
    : scheduler{runtime.GetScheduler()},
      has_debug_tool{runtime.GetInstance().HasDebuggingToolAttached()} {
    if (!has_debug_tool) {
        return;
    }
    scheduler.Record([color, label = std::string(label)](vk::CommandBuffer cmdbuf) {
        const vk::DebugUtilsLabelEXT debug_label = {
            .pLabelName = label.data(),
            .color = std::array{color[0], color[1], color[2], color[3]},
        };
        cmdbuf.beginDebugUtilsLabelEXT(debug_label);
    });
}

DebugScope::~DebugScope() {
    if (!has_debug_tool) {
        return;
    }
    scheduler.Record([](vk::CommandBuffer cmdbuf) { cmdbuf.endDebugUtilsLabelEXT(); });
}

} // namespace Vulkan
