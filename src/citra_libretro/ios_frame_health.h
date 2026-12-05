// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once

#include <cstdint>

namespace LibRetro {
// Only the iOS frontend opts into ending a session on a terminal core result.
template <typename Status>
constexpr bool ShouldEndSession(Status result) {
    return result != Status::Success && result != Status::ErrorShaderCacheCrash &&
           result != Status::ErrorSavestate && result != Status::ErrorSavestateBuildMismatch;
}

// Sample on the utility queue. A Metal present is queue acceptance, not scanout.
struct DisplayProgress {
    std::uint64_t images = 0;
    unsigned presents = 0;
    unsigned misses = 0;

    constexpr DisplayProgress Next(std::uint64_t cpu, unsigned metal, bool advancing,
                                   bool paused) const {
        const bool stalled = advancing && !paused && cpu == images && metal == presents;
        return {cpu, metal, stalled ? misses + 1 : 0};
    }

    constexpr bool Report() const {
        return misses == 2 || (misses && misses % 5 == 0);
    }
};

// Protected by the bridge's async_mutex. The fallback producer stops future
// acquisition under that same mutex before testing for outstanding presents.
enum class AsyncPresentationPhase {
    Idle,
    AcquireRequested,
    Acquiring,
    Ready,
    SubmitQueued,
    PresentRequested,
    Presenting,
    Failed,
};

constexpr bool DeferReadback(bool shared, AsyncPresentationPhase phase) {
    using Phase = AsyncPresentationPhase;
    return shared && (phase == Phase::SubmitQueued || phase == Phase::PresentRequested ||
                      phase == Phase::Presenting);
}
} // namespace LibRetro
