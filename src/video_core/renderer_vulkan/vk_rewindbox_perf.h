// Copyright 2026 RewindBox contributors
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include "common/common_types.h"
#ifdef IOS
#include "citra_libretro/ios_perf_profile.h"
#endif

namespace Vulkan::RewindBoxPerf {

/// GPU work of the Vulkan renderer, counted on the emulation thread and written every
/// kFramesPerLine frames as one "[rb-perf] azahar" line of the core log (RendererVulkan). The
/// frontend copies the lines carrying "[rb-perf]" into its session journal, so a device test
/// shows where the time of a frame goes at a high internal resolution.
struct Counters {
    u64 gate_wait_ns{};   ///< portion of submission backpressure before the worker submits
    u64 screen_passes{};  ///< composition passes, including unpaired screens
    u64 partial_held{};   ///< bounded clears eligible to join the next pass
    u64 partial_folded{}; ///< partial attachment clears folded into an existing guest pass
    u64 compiled_runs{};
    u64 replayed_writes{};
    u64 screen_pairs{};
    u64 reuse_candidates{};
    u64 reuse_transfers{};
    u64 reuse_pixels{};
    u64 material_draws{}, material_hits{}, removed_stages{}, lights_elided{};
    u64 alpha_elided{}, rejected_draws{}, fixed_hits{}, index_hits{}, linear_draws{},
        draw_bytes_saved{};
    u64 passes{};        ///< render passes begun (draws, blits, conversions)
    u64 folded{};        ///< deferred clears a render pass took as its load operation
    u64 flushed{};       ///< deferred clears recorded as separate clear commands
    u64 partial{};       ///< clears of part of an image (a render pass of their own)
    u64 kept{};          ///< draws that kept the other attachment of the open render pass
    u64 uploads{};       ///< texture uploads from guest memory
    u64 upload_bytes{};  ///< bytes of those uploads
    u64 downloads{};     ///< surfaces read back to guest memory
    u64 copies{};        ///< image copies
    u64 blits{};         ///< image blits recorded as vkCmdBlitImage (scaling, conversions)
    u64 transfers{};     ///< display transfers asked by the game (one per screen and eye)
    u64 fills{};         ///< memory fills asked by the game (clears of its buffers)
    u64 submits{};       ///< queue submissions
    u64 finishes{};      ///< waits of the CPU for the GPU (Scheduler::Finish)
    u64 finish_ns{};     ///< time of those waits
    u64 sync_ns{};       ///< time in the frontend's wait_sync_index (GetRenderFrame)
    u64 present_ns{};    ///< time in the frontend's video refresh (PresentWindow::Present)
    u64 deferred{};      ///< whole-image clears held back (RenderManager::DeferClear)
    u64 replaced{};      ///< held clears replaced by a later clear of the same image
    u64 touched{};       ///< held clears recorded before a transfer of their own image
    u64 held{};          ///< transfers recorded while clears of other images kept waiting
    u64 missed{};        ///< held clears of an attachment whose render pass could not take them
    u64 created{};       ///< surfaces whose images were allocated (Surface constructor)
    u64 created_bytes{}; ///< estimated bytes of those images (all handles)
    u64 retained{};      ///< render targets kept registered across a memory fill of all of them
    u64 migrated{};      ///< surfaces given storage usage after their creation (shadows)
    u64 fb_copies{};     ///< render target snapshots for a feedback loop or blending
    u64 fb_general{}, fb_split{}, fb_split_pixels{};
    u64 fb_guest_reused{}; ///< guest snapshots used without a transfer
    u64 channel_requests{};
    u64 channel_subset{}; ///< reads demanding fewer than all four channels
    u64 channel_control_copies{};
    u64 channel_actual_copies{};
    u64 channel_control_pixels{};
    u64 channel_actual_pixels{};
    u64 fb_texture_requests{}; ///< guest texture feedback snapshots requested
    u64 fb_shared_blend{};     ///< blend snapshots reused from the last texture unit
    u64 unused_textures{};     ///< enabled 2D units not read by the fragment shader
    u64 uniform_wait_calls{};  ///< uniform subset of stream waits
    u64 uniform_wait_ns{};
    u64 stream_wait_calls{};  ///< stream-ring overlap requests not already completed
    u64 stream_wait_ns{};     ///< inclusive scheduler wait time for stream-ring reuse
    u64 stream_wait_cached{}; ///< overlap requests already known completed
    u64 backpressure_calls{}; ///< outstanding-submission limit checks requiring a wait
    u64 backpressure_ns{};    ///< inclusive submission gate and completion wait time
    u64 fb_blend_requests{};  ///< requested destination-color snapshots for min/max blending
    u64 fb_blend_elided{};    ///< min/max draws with no destination dependency
    u64 fb_partial_copies{};  ///< actual snapshots using less than a full target
    u64 fb_copy_pixels{};     ///< copied texels (all levels)
    u64 fb_full_pixels{};     ///< equivalent full-copy texels for comparison
    u64 worker_ns{}; ///< time the emulation thread waited for the Vulkan worker (TickFrame)
    // Fifth series (29 November 2026).
    u64 rp_blits{};   ///< same-size color blits of a whole image drawn without loading it
    u64 propagated{}; ///< transfers of a held whole-image clear, held as the destination's clear
    u64 discarded{};  ///< held clears dropped because a transfer overwrote their whole image
    u64 cpu_ns{};     ///< CPU time of the emulation thread (CLOCK_THREAD_CPUTIME_ID)
    u64 rt_pixels{};  ///< pixels of the render areas of the render passes begun on guest targets
    u32 rt_width{};   ///< largest render area of a guest target (scaled pixels)
    u32 rt_height{};
    u32 disp_width{}; ///< largest guest framebuffer shown (scaled pixels, portrait storage)
    u32 disp_height{};
    u32 disp_min_width{}; ///< smallest guest framebuffer shown
    u32 disp_min_height{};
    u32 disp_scale{}; ///< smallest resolution scale of a shown framebuffer (0: none shown)
    // Sixth series (30 November 2026).
    u64 cs_blits{};     ///< same-size color blits into part of an RGBA8 image, by compute
    u64 blit_pixels{};  ///< pixels of the destination levels vkCmdBlitImage blits render into
    u64 drawn_pixels{}; ///< pixels of the union of the draw rectangles of each guest render pass
    // Seventh series (30 November 2026).
    u64 draws{};         ///< draws on guest targets
    u64 fs_depth{};      ///< draws whose fragment shader replaces the depth (W-buffer, custom map)
    u64 stencil_draws{}; ///< draws with the stencil test enabled
    u64 alpha_test{};    ///< draws with an alpha test that can discard
    u64 fs_scissor{};    ///< draws with the PICA scissor test (emulated by discard)
    u64 resumed{};       ///< passes begun again on the framebuffer and area of the last one
    u64 split_upload{};  ///< open passes ended by a texture upload
    u64 split_surface{}; ///< open passes ended by the creation of a surface
    u64 split_other{};   ///< open passes ended by a clear, copy, blit, download or feedback copy
    u64 stencil_virtual{}; ///< passes clearing a stencil plane of one value instead of loading it
    u64 stencil_dropped{}; ///< of those, passes that did not store it
    u64 stencil_materialized{}; ///< such planes written into their image before a read
    u64 stencil_splits{};       ///< passes ended because a draw wrote a stencil they did not store
    u64 trimmed{}; ///< passes begun on the extent their draws reached before (not the whole area)
    u64 trim_pixels{};          ///< render-area pixels those passes did not load nor store
    u64 trim_splits{};          ///< trimmed passes ended because a draw reached beyond the extent
    u64 hoisted_copies{};       ///< independent color copies moved before the open render pass
    u64 aliased_eye_resolves{}; ///< duplicate top-screen framebuffer lookups avoided
    u64 hoisted_uploads{};      ///< uploads during a pass recorded in its prologue (pass kept open)
    u64 hoisted_inits{};        ///< new surfaces during a pass initialised in its prologue
    u64 held_chunks{};          ///< full command chunks held back while a prologue was open
    u64 desc_reused{}; ///< draws binding again the last descriptor set of a heap (no writes)
    u64 lod_free{};    ///< 2D texture units of draws sampled at a constant LOD (one level)
    u64 xfer_drawn{};  ///< copies/blits ending a pass while reading one of its attachments
    u64 xfer_other{};  ///< copies/blits ending a pass while reading another surface
    // Eighth series (1 December 2026).
    u64 scissor_excl{};  ///< draws whose PICA scissor keeps the outside of its box (shader discard)
    u64 cover_color{};   ///< passes begun without loading colour: their first draw replaces it all
    u64 cover_depth{};   ///< passes begun without loading depth (not loaded, or cleared to it)
    u64 cover_stencil{}; ///< passes begun clearing the stencil to the value their first draw writes
    u64 cover_pixels{};  ///< render-area pixels of those passes
};

inline Counters counters;

/// Measured on other threads, read and reset by the line (relaxed: totals of a window).
inline std::atomic<u64> worker_cpu_ns{0}; ///< CPU time of the Vulkan worker thread
inline std::atomic<u64> gpu_busy_ns{0};   ///< GPU time of the submissions (fence completions)
/// Graphics pipelines created (pipeline worker threads) and the time their creation took.
inline std::atomic<u64> pipeline_builds{0};
inline std::atomic<u64> pipeline_build_ns{0};
/// Time the Vulkan worker waited for a pipeline still being created before binding it: the stall
/// that reaches the emulation thread through TickFrame (worker_ms) during a frame that compiles.
inline std::atomic<u64> pipeline_wait_ns{0};

inline constexpr u64 kFramesPerLine = 600;

[[nodiscard]] inline bool Enabled() {
#ifdef IOS
    return AzaharProfile::Enabled();
#else
    static const bool enabled = std::getenv("TEXEL_3DS_PERF") != nullptr;
    return enabled;
#endif
}

[[nodiscard]] inline u64 NowNs() {
    if (!Enabled()) {
        return 0;
    }
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

/// CPU time consumed by the calling thread, in nanoseconds (0 when unavailable).
[[nodiscard]] inline u64 ThreadCpuNs() {
    if (!Enabled()) {
        return 0;
    }
#ifdef _WIN32
    return 0; // Thread CPU clock not portable to MSVC.
#else
    timespec ts{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) {
        return 0;
    }
    return static_cast<u64>(ts.tv_sec) * 1'000'000'000ull + static_cast<u64>(ts.tv_nsec);
#endif
}

/// A render pass begins on a guest target with this render area.
inline void NoteRenderArea(u32 width, u32 height) {
    counters.rt_pixels += u64{width} * height;
    if (u64{width} * height > u64{counters.rt_width} * counters.rt_height) {
        counters.rt_width = width;
        counters.rt_height = height;
    }
}

/// A guest framebuffer of width x height scaled pixels, at `scale`, is shown.
inline void NoteDisplay(u32 width, u32 height, u32 scale) {
    const u64 area = u64{width} * height;
    if (area > u64{counters.disp_width} * counters.disp_height) {
        counters.disp_width = width;
        counters.disp_height = height;
    }
    if (counters.disp_min_width == 0 ||
        area < u64{counters.disp_min_width} * counters.disp_min_height) {
        counters.disp_min_width = width;
        counters.disp_min_height = height;
    }
    counters.disp_scale = counters.disp_scale == 0 ? scale : std::min(counters.disp_scale, scale);
}

} // namespace Vulkan::RewindBoxPerf
