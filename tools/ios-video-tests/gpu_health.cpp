// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.

#include <cassert>
#include <initializer_list>
#include <thread>
#include "video_core/renderer_vulkan/vk_async_handle.h"
#include "citra_libretro/ios_frame_health.h"
#include "video_core/shader/generator/tev_operand_count.h"
#include "video_core/renderer_vulkan/ios_gpu_health.h"
#include "video_core/renderer_vulkan/ios_shader_safety.h"
#include "video_core/pica/ordinary_register_write.h"
#include "video_core/shader/generator/blend_dependency.h"

enum class Result {
    Success,
    ErrorShaderCacheCrash,
    ErrorSavestate,
    ErrorSavestateBuildMismatch,
    ErrorNotInitialized,
    ErrorCoreExceptionRaised,
    ShutdownRequested,
};

enum class TevOp {
    Replace, Modulate, Add, AddSigned, Subtract, Dot3_RGB, Dot3_RGBA, Lerp,
    MultiplyThenAdd, AddThenMultiply, Unknown
};

enum class Factor {
    Zero, One, SourceColor, OneMinusSourceColor, DestColor, OneMinusDestColor,
    SourceAlpha, OneMinusSourceAlpha, DestAlpha, OneMinusDestAlpha,
    ConstantColor, OneMinusConstantColor, ConstantAlpha, OneMinusConstantAlpha, Unknown
};

int main() {
    std::uint32_t reg = 0x11223344;
    assert(!Pica::UpdateOrdinaryRegister(reg, 0xFFFFFFFF, 0));
    assert(!Pica::UpdateOrdinaryRegister(reg, 0x11223344, 0xFFFFFFFF));
    assert(!Pica::UpdateOrdinaryRegister(reg, 0xAB22CD44, 0x00FF00FF));
    assert(Pica::UpdateOrdinaryRegister(reg, 0xAB99CD88, 0x00FF00FF));
    assert(reg == 0x11993388);
    assert(Pica::UpdateOrdinaryRegister(reg, 0, 0xFFFFFFFF) && reg == 0);
    using Pica::Shader::IsSourceOnlyMinMax;
    static_assert(IsSourceOnlyMinMax(Factor::One, Factor::Zero));
    static_assert(IsSourceOnlyMinMax(Factor::SourceAlpha, Factor::Zero));
    static_assert(IsSourceOnlyMinMax(Factor::ConstantColor, Factor::Zero));
    static_assert(!IsSourceOnlyMinMax(Factor::DestAlpha, Factor::Zero));
    static_assert(!IsSourceOnlyMinMax(Factor::OneMinusDestColor, Factor::Zero));
    static_assert(!IsSourceOnlyMinMax(Factor::One, Factor::One));
    static_assert(!IsSourceOnlyMinMax(Factor::Unknown, Factor::Zero));
    Common::AsyncHandle pending;
    assert(!pending.IsDone() && !pending.IsReady());
    std::thread complete([&] { pending.MarkDone(false); });
    assert(pending.WaitDoneFor(std::chrono::seconds(2)));
    complete.join();
    pending.MarkDone(true);
    assert(pending.IsDone() && !pending.IsReady());
    Common::AsyncHandle ready;
    ready.MarkDone(true);
    ready.MarkDone(false);
    assert(ready.IsDone() && ready.IsReady());
    using Vulkan::ShaderSafety::HasSpirvHeader;
    using Budget = Vulkan::ShaderSafety::DrainBudget;
    using namespace std::chrono_literals;
    const auto start = Budget::Time{} + 1s;
    Budget ordinary{start, 5s};
    assert(ordinary.OnTimeout(start + 5s, {}) == Budget::Result::DrainExpired);
    Budget compile{start, 5s};
    assert(compile.OnTimeout(start + 5s, start + 30s) == Budget::Result::Wait);
    assert(compile.Next() <= start + 5050ms);
    assert(compile.OnTimeout(start + 6s, {}) == Budget::Result::Wait);
    assert(compile.Next() == start + 11s);
    assert(compile.OnTimeout(start + 11s, {}) == Budget::Result::DrainExpired);
    Budget cap{start, 5s};
    assert(cap.OnTimeout(start + 5s, start + 60s) == Budget::Result::Wait);
    assert(cap.OnTimeout(start + 30s, start + 60s) == Budget::Result::DrainExpired);
    Budget expired{start, 5s};
    assert(expired.OnTimeout(start + 5s, start + 4s) == Budget::Result::DependencyExpired);
    // Successful target publication wakes the waiter without draining later
    // commands. Earlier submissions never satisfy a later target.
    using Gate = Vulkan::ShaderSafety::SubmissionGate;
    static_assert(static_cast<std::uint64_t>(Vulkan::IOSGPU::Failure::SubmissionWait) == 13);
    static_assert(static_cast<std::uint64_t>(Vulkan::IOSGPU::DrainPhase::Submission) == 3);
    Gate gate;
    const auto no_failure = [] { return false; };
    const auto no_dependency = [] { return Budget::Time{}; };
    assert(!gate.IsSubmitted(1));
    gate.Publish(5);
    gate.Publish(3); // publication never regresses
    assert(gate.IsSubmitted(5) && !gate.IsSubmitted(6));
    assert(gate.Wait(5, 0ms, no_failure, no_dependency) == Gate::Result::Submitted);
    assert(gate.Wait(6, 0ms, no_failure, no_dependency) == Gate::Result::SubmitExpired);
    assert(gate.Wait(6, 0ms, no_failure, [] {
        return Budget::Clock::now() - 1s;
    }) == Gate::Result::DependencyExpired);
    assert(gate.Wait(6, 2s, [] { return true; }, no_dependency) == Gate::Result::Failed);
    std::thread submit([&] { gate.Publish(6); });
    assert(gate.Wait(6, 2s, no_failure, no_dependency) == Gate::Result::Submitted);
    submit.join();
    assert(!gate.IsSubmitted(7));
    Gate fresh;
    assert(!fresh.IsSubmitted(6)); // independent scheduler/session
    constexpr std::uint32_t valid_spirv[]{0x07230203, 0x00010300, 0, 1, 0};
    constexpr std::uint32_t bad_magic[]{0, 0x00010300, 0, 1, 0};
    constexpr std::uint32_t bad_bound[]{0x07230203, 0x00010300, 0, 0, 0};
    static_assert(HasSpirvHeader(valid_spirv));
    static_assert(!HasSpirvHeader(bad_magic));
    static_assert(!HasSpirvHeader(bad_bound));
    static_assert(!HasSpirvHeader({}));
    static_assert(!HasSpirvHeader(std::span{valid_spirv}.first(4)));
    using Pica::Shader::Generator::TevOperandCount;
    static_assert(TevOperandCount(TevOp::Replace) == 1);
    for (auto op : {TevOp::Modulate, TevOp::Add, TevOp::AddSigned, TevOp::Subtract,
                    TevOp::Dot3_RGB, TevOp::Dot3_RGBA}) {
        assert(TevOperandCount(op) == 2);
    }
    for (auto op : {TevOp::Lerp, TevOp::MultiplyThenAdd, TevOp::AddThenMultiply, TevOp::Unknown}) {
        assert(TevOperandCount(op) == 3);
    }
    using namespace LibRetro;
    static_assert(!ShouldEndSession(Result::Success));
    static_assert(!ShouldEndSession(Result::ErrorShaderCacheCrash));
    static_assert(!ShouldEndSession(Result::ErrorSavestate));
    static_assert(!ShouldEndSession(Result::ErrorSavestateBuildMismatch));
    static_assert(ShouldEndSession(Result::ErrorNotInitialized));
    static_assert(ShouldEndSession(Result::ErrorCoreExceptionRaised));
    static_assert(ShouldEndSession(Result::ShutdownRequested));
    using Phase = AsyncPresentationPhase;
    static_assert(DeferReadback(true, Phase::SubmitQueued));
    static_assert(DeferReadback(true, Phase::PresentRequested));
    static_assert(DeferReadback(true, Phase::Presenting));
    static_assert(!DeferReadback(true, Phase::Idle));
    static_assert(!DeferReadback(true, Phase::AcquireRequested));
    static_assert(!DeferReadback(true, Phase::Acquiring));
    static_assert(!DeferReadback(true, Phase::Ready));
    static_assert(!DeferReadback(true, Phase::Failed));
    for (auto phase : {Phase::Idle, Phase::AcquireRequested, Phase::Acquiring, Phase::Ready,
                       Phase::SubmitQueued, Phase::PresentRequested, Phase::Presenting,
                       Phase::Failed}) {
        assert(!DeferReadback(false, phase));
    }
    // A submitted blit may become a present after fallback is requested.
    // Defer throughout the entire transition, not just inside the driver.
    for (auto phase : {Phase::SubmitQueued, Phase::PresentRequested, Phase::Presenting}) {
        assert(DeferReadback(true, phase));
    }
    assert(!DeferReadback(true, Phase::Idle));

    DisplayProgress p{};
    p = p.Next(0, 1, true, false);
    assert(!p.misses);
    p = p.Next(0, 1, true, false);
    assert(!p.Report());
    p = p.Next(0, 1, true, false);
    assert(p.Report());
    assert(!p.Next(0, 1, false, false).misses);
    assert(!p.Next(0, 1, true, true).misses);
    assert(!p.Next(1, 1, true, false).misses);
    assert(!p.Next(0, 2, true, false).misses);
    assert(!p.Next(0, 1, true, false).Report());
    for (unsigned i = 0; i < 3; ++i) {
        p = p.Next(0, 1, true, false);
    }
    assert(p.Report());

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
#ifdef IOS
    AZFlight::Record failure_record{};
    AZFlight::RegisterCore(&failure_record);
    AZFlight::Mark(AZFlight::SchedulerWorker, 3);
#endif
    std::thread first([] { GPU::Latch(GPU::Failure::TimelineWait, 14, GPU::DrainPhase::Execution); });
    std::thread second([] { GPU::Latch(GPU::Failure::QueueSubmit, 20, GPU::DrainPhase::Queue); });
    first.join();
    second.join();
    assert(GPU::Snapshot(values, 8));
    const auto reason = values[0], tick = values[1];
    assert((reason == 1 && tick == 14) || (reason == 4 && tick == 20));
#ifdef IOS
    assert(AZFlight::ReadPublished(&failure_record, AZFlight::FailureContextReady) == (tick << 8 | reason));
    assert(AZFlight::Get(&failure_record, AZFlight::FailureWait) == (reason == 1 ? 2 : 1));
    assert(AZFlight::Get(&failure_record, AZFlight::FailureWorker) == 3);
    AZFlight::RegisterCore(nullptr);
#endif
    assert(GPU::Failed());
    assert(GPU::Snapshot(values, 8));
    assert(values[0] == reason && values[1] == tick);
    assert(values[2] == 21 && values[3] == 20 && values[4] == 13);
    assert(values[5] == 14 && values[6] == 2 && values[7] == 5);
    GPU::ResetCompletedSessionCounters();
    assert(GPU::Snapshot(values, 8));
    assert(GPU::Failed() && values[0] == reason && values[1] == tick);
    for (unsigned i = 2; i < 8; ++i) assert(values[i] == 0);
}
