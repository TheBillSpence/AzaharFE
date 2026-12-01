// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.

#include <cassert>
#include "video_core/renderer_vulkan/ios_gpu_health.h"

int main() {
    namespace GPU = Vulkan::IOSGPU;
    std::uint64_t values[8]{};
    assert(!GPU::Snapshot(nullptr, 8));
    assert(!GPU::Snapshot(values, 7));
    assert(GPU::Snapshot(values, 8));
    assert(!GPU::Failed() && values[0] == 0);
    GPU::queued_tick.store(21);
    GPU::submitted_tick.store(20);
    GPU::completed_tick.store(13);
    GPU::waiting_tick.store(14);
    GPU::submit_stage.store(2);
    GPU::acquire_deferred.store(5);
    GPU::Latch(GPU::Failure::TimelineWait, 14);
    GPU::Latch(GPU::Failure::QueueSubmit, 20);
    assert(GPU::Failed());
    assert(GPU::Snapshot(values, 8));
    assert(values[0] == 1 && values[1] == 14);
    assert(values[2] == 21 && values[3] == 20 && values[4] == 13);
    assert(values[5] == 14 && values[6] == 2 && values[7] == 5);
    GPU::ResetCompletedSessionCounters();
    assert(GPU::Snapshot(values, 8));
    assert(GPU::Failed() && values[0] == 1 && values[1] == 14);
    for (unsigned i = 2; i < 8; ++i) assert(values[i] == 0);
}
