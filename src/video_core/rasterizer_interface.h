// Copyright 2015-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <array>
#include <atomic>
#include <functional>
#include "common/common_types.h"

namespace Pica {
struct OutputVertex;
}

namespace Pica {
struct DisplayTransferConfig;
struct MemoryFillConfig;
} // namespace Pica

namespace VideoCore {

enum class LoadCallbackStage {
    Prepare,
    Preload,
    Decompile,
    Build,
    Complete,
};
using DiskResourceLoadCallback =
    std::function<void(LoadCallbackStage, std::size_t, std::size_t, const std::string&)>;

class RasterizerInterface {
public:
    virtual ~RasterizerInterface() = default;

    /// Queues the primitive formed by the given vertices for rendering
    virtual void AddTriangle(const Pica::OutputVertex& v0, const Pica::OutputVertex& v1,
                             const Pica::OutputVertex& v2) = 0;

    /// Draw the current batch of triangles
    virtual void DrawTriangles() = 0;

    /// Notify rasterizer that all caches should be flushed to 3DS memory
    virtual void FlushAll() = 0;

    /// Notify rasterizer that any caches of the specified region should be flushed to 3DS memory
    virtual void FlushRegion(PAddr addr, u32 size) = 0;

    /// Notify rasterizer that any caches of the specified region should be invalidated
    virtual void InvalidateRegion(PAddr addr, u32 size) = 0;

    /// Notify rasterizer that any caches of the specified region should be flushed to 3DS memory
    /// and invalidated
    virtual void FlushAndInvalidateRegion(PAddr addr, u32 size) = 0;

    /// Removes as much state as possible from the rasterizer in preparation for a save/load state
    virtual void ClearAll(bool flush) = 0;

    /// Attempt to use a faster method to perform a display transfer with is_texture_copy = 0
    virtual bool AccelerateDisplayTransfer(const Pica::DisplayTransferConfig&) {
        return false;
    }

    /// Attempt to use a faster method to perform a display transfer with is_texture_copy = 1
    virtual bool AccelerateTextureCopy(const Pica::DisplayTransferConfig&) {
        return false;
    }

    /// Attempt to use a faster method to fill a region
    virtual bool AccelerateFill(const Pica::MemoryFillConfig&) {
        return false;
    }

    /// Attempt to draw using hardware shaders
    virtual bool AccelerateDrawBatch([[maybe_unused]] bool is_indexed) {
        return false;
    }

    /// RewindBox: what the CPU computed of the coverage of the next accelerated draw
    /// (PicaCore::ComputeDrawCover, small draws only). Set right before AccelerateDrawBatch,
    /// which takes it whatever its result.
    struct DrawCover {
        /// Its triangles, every one drawn (culling), cover the whole viewport and every vertex
        /// has w > 0 and -w <= z <= 0: every pixel of the viewport gets a fragment.
        bool covers = false;
        /// Every vertex has the same z/w: the rasterised depth of the identity depth map is
        /// `depth` everywhere.
        bool flat = false;
        /// Every vertex lies inside the depth clip range by a margin: no clipping either way.
        bool inside = false;
        /// Every vertex has the same output colour (`color`, as the hardware vertex shader hands
        /// it to the rasteriser: min(abs(colour), 1)).
        bool uniform_color = false;
        float depth = 0.0f;
        std::array<float, 4> color{};
    };
    virtual void SetDrawCover([[maybe_unused]] const DrawCover& cover) {}
    /// RewindBox: whether the next draw may begin a render pass (the coverage is used only then).
    virtual bool WantsDrawCover() const {
        return false;
    }

    virtual void LoadDefaultDiskResources(
        [[maybe_unused]] const std::atomic_bool& stop_loading,
        [[maybe_unused]] const DiskResourceLoadCallback& callback) {}

    virtual void SwitchDiskResources([[maybe_unused]] u64 title_id) {}

#ifdef ENABLE_FREECAM
    virtual void SetFreeCam([[maybe_unused]] const std::array<f32, 16>& matrix,
                            [[maybe_unused]] bool skip_2d) {}
#endif

    /// Returns true when the emulator crashed the last time it loaded the disk resources of the
    /// title, so loading them again may crash it again.
    virtual bool DiskResourcesLoadCrashed([[maybe_unused]] u64 title_id) {
        return false;
    }

    static void SetSwitchDiskResourcesCallback(const DiskResourceLoadCallback& callback) {
        switch_disk_resources_callback = callback;
    }

    void SetAccurateMul(bool accurate_mul_) {
        accurate_mul = accurate_mul_;
    }

protected:
    bool accurate_mul = false;

    // Rasterizer gets destroyed on reboot, so make the callback
    // static until a better solution is found.
    static DiskResourceLoadCallback switch_disk_resources_callback;
};
} // namespace VideoCore
