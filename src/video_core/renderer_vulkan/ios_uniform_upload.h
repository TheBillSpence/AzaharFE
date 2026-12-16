// Copyright 2026 AzaharFE contributors
// Licensed under GPLv2 or any later version

#pragma once

#include "common/common_types.h"

namespace Vulkan {

struct UniformUploadPlan {
    bool pica;
    bool vertex;
    bool fragment;

    // Keeping an unchanged block at the head of the ring alive across submissions can
    // force a wait for the newest draw when the writer wraps to the oldest allocation.
    // Give each submission its own bindings, then reuse clean blocks within it.
    static constexpr UniformUploadPlan ForDraw(bool initialized, u64 last_use, u64 tick,
                                               bool pica_dirty, bool vs_dirty, bool fs_dirty) {
        const bool renew = !initialized || last_use != tick;
        return {renew || pica_dirty, renew || vs_dirty, renew || fs_dirty};
    }
};

} // namespace Vulkan
