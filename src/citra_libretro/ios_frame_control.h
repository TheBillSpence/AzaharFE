// Shared by the iOS frontend and its bundled libretro core.
#pragma once

#include "ios_slice_control.h"
#include "libretro.h"

namespace LibRetro {
// Private environment query. Older or third-party frontends may decline.
constexpr unsigned GetFrameStopCallback = RETRO_ENVIRONMENT_PRIVATE | 0x415a;
constexpr unsigned GetAcceptedVideoFrame = RETRO_ENVIRONMENT_PRIVATE | 0x415b;
constexpr unsigned GetStopRequested = RETRO_ENVIRONMENT_PRIVATE | 0x415c;
constexpr unsigned EndGameSession = RETRO_ENVIRONMENT_PRIVATE | 0x415d;
constexpr unsigned SetGameTitle = RETRO_ENVIRONMENT_PRIVATE | 0x415e;
constexpr unsigned GetSliceControl = RETRO_ENVIRONMENT_PRIVATE | 0x415f;
struct SessionEnd {
    const char* error; // Null for a guest-requested shutdown. Borrowed for this callback only.
};
enum class ReadbackRecovery { Continue, RetrySoftware, ReportFailure };

constexpr ReadbackRecovery CheckReadback(unsigned failures, bool received_video) {
    if (failures < 3)
        return ReadbackRecovery::Continue;
    return received_video ? ReadbackRecovery::ReportFailure : ReadbackRecovery::RetrySoftware;
}

using FrameStopCallback = bool (*)(uint64_t completed_slices);
} // namespace LibRetro
