// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <algorithm>
#include <mutex>
#include <utility>
#include "common/logging/log.h"
#include "common/microprofile.h"
#include "common/thread.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_rewindbox_perf.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#ifdef HAVE_LIBRETRO
#include "citra_libretro/libretro_vk.h"
#endif
#if defined(IOS) && defined(HAVE_LIBRETRO)
#include "citra_libretro/environment.h"
#include "citra_libretro/ios_flight_recorder.h"
#include "video_core/renderer_vulkan/ios_gpu_health.h"
#include "video_core/renderer_vulkan/ios_shader_safety.h"
#endif

MICROPROFILE_DEFINE(Vulkan_WaitForWorker, "Vulkan", "Wait for worker", MP_RGB(255, 192, 192));
MICROPROFILE_DEFINE(Vulkan_Submit, "Vulkan", "Submit Exectution", MP_RGB(255, 192, 255));

namespace Vulkan {

namespace {

std::unique_ptr<MasterSemaphore> MakeMasterSemaphore(const Instance& instance) {
#ifdef HAVE_LIBRETRO
    return CreateLibRetroMasterSemaphore(instance);
#else
    if (instance.IsTimelineSemaphoreSupported()) {
        return std::make_unique<MasterSemaphoreTimeline>(instance);
    } else {
        return std::make_unique<MasterSemaphoreFence>(instance);
    }
#endif
}

} // Anonymous namespace

void Scheduler::CommandChunk::ExecuteAll(vk::CommandBuffer cmdbuf) {
    auto command = first;
    while (command != nullptr) {
        auto next = command->GetNext();
        command->Execute(cmdbuf);
        command->~Command();
        command = next;
    }
    submit = false;
    recorded_counts = 0;
    command_offset = 0;
    first = nullptr;
    last = nullptr;
}

Scheduler::Scheduler(const Instance& instance)
    : master_semaphore{MakeMasterSemaphore(instance)},
      command_pool{instance, master_semaphore.get()}, use_worker_thread{true} {
#if defined(IOS) && defined(HAVE_LIBRETRO)
    const auto depth = LibRetro::FetchVariable("AzaharGpuDepth", "8");
    if (depth.size() == 1 && depth[0] >= '2' && depth[0] <= '8')
        max_pending_submissions = depth[0] - '0';
    InitializeGpuProfile(instance);
#endif
    AllocateWorkerCommandBuffers();
    if (use_worker_thread) {
        AcquireNewChunk();
        worker_thread = std::jthread([this](std::stop_token token) { WorkerThread(token); });
    }
}

Scheduler::~Scheduler() = default;

void Scheduler::Flush(vk::Semaphore signal, vk::Semaphore wait) {
    // When flushing, we only send data to the worker thread; no waiting is necessary.
    SubmitExecution(signal, wait);
}

void Scheduler::Finish(vk::Semaphore signal, vk::Semaphore wait) {
    // When finishing, we need to wait for the submission to have executed on the device.
    const u64 presubmit_tick = CurrentTick();
    SubmitExecution(signal, wait);
    const u64 wait_start = RewindBoxPerf::NowNs();
    Wait(presubmit_tick);
    RewindBoxPerf::counters.finishes++;
    RewindBoxPerf::counters.finish_ns += RewindBoxPerf::NowNs() - wait_start;
}

void Scheduler::WaitWorker() {
    if (!use_worker_thread) {
        return;
    }

    MICROPROFILE_SCOPE(Vulkan_WaitForWorker);
    DispatchWork();

#if defined(IOS) && defined(HAVE_LIBRETRO)
    if (!WaitDispatchedWorkFor(
            std::chrono::duration_cast<std::chrono::milliseconds>(IOSGPU::WaitLimit))) {
        IOSGPU::FailAndPark(IOSGPU::Failure::WorkerDrain, CurrentTick());
    }
    IOSGPU::Check();
#else
    // Ensure the queue is drained.
    {
        std::unique_lock ql{queue_mutex};
        event_cv.wait(ql, [this] { return work_queue.empty(); });
    }

    // Now wait for execution to finish.
    // This needs to be done in the same order as WorkerThread.
    std::scoped_lock el{execution_mutex};
#endif
}

#if defined(IOS) && defined(HAVE_LIBRETRO)
void Scheduler::FlushWithSubmit(std::function<void(vk::CommandBuffer, u64)> submit) {
    SubmitExecution({}, {}, std::move(submit));
}

void Scheduler::SetWorkerDependency(std::chrono::steady_clock::time_point deadline) {
    const auto ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(deadline.time_since_epoch()).count();
    worker_dependency_ns.store(ns, std::memory_order_release);
    AZFlight::Mark(AZFlight::WorkerDependencyDeadline, static_cast<std::uint64_t>(ns));
}

bool Scheduler::WaitDispatchedWorkFor(std::chrono::milliseconds timeout) {
    if (!use_worker_thread) {
        return true;
    }
    AzaharProfile::PicaWaitScope pica_wait{AzaharProfile::Section::PicaWorkerDrain};
    using Budget = ShaderSafety::DrainBudget;
    AZFlight::Scope flight{AZFlight::SchedulerProducer, 5};
    Budget budget{Budget::Clock::now(), timeout};
    auto retry = [&](IOSGPU::DrainPhase phase) {
        if (IOSGPU::Failed()) {
            return false;
        }
        const auto dep = Budget::Time{std::chrono::duration_cast<Budget::Clock::duration>(
            std::chrono::nanoseconds(worker_dependency_ns.load(std::memory_order_acquire)))};
        const auto outcome = budget.OnTimeout(Budget::Clock::now(), dep);
        if (outcome == Budget::Result::Wait) {
            return true;
        }
        IOSGPU::Latch(outcome == Budget::Result::DependencyExpired ? IOSGPU::Failure::ShaderWait
                                                                   : IOSGPU::Failure::WorkerDrain,
                      CurrentTick(), phase);
        return false;
    };
    {
        std::unique_lock lock{queue_mutex};
        if (Budget::Clock::now() >= budget.Next()) {
            AZFlight::Mark(AZFlight::QueueLockLate, CurrentTick());
        }
        while (!event_cv.wait_until(lock, budget.Next(), [this] { return work_queue.empty(); })) {
            if (!retry(IOSGPU::DrainPhase::Queue)) {
                return false;
            }
        }
    }
    flight.Set(6);
    std::unique_lock lock{execution_mutex, std::defer_lock};
    while (!lock.try_lock_until(budget.Next())) {
        if (!retry(IOSGPU::DrainPhase::Execution)) {
            return false;
        }
    }
    return true;
}
#endif

void Scheduler::Wait(u64 tick) {
    if (tick >= master_semaphore->CurrentTick()) {
        // Make sure we are not waiting for the current tick without signalling
        Flush();
    }
#if defined(IOS) && defined(HAVE_LIBRETRO)
    // Keep worker submission and GPU execution as separate bounded phases.
    static_cast<MasterSemaphoreLibRetro*>(master_semaphore.get())
        ->WaitForSubmission(tick, worker_dependency_ns);
#endif
    master_semaphore->Wait(tick);
}

void Scheduler::DispatchWork() {
#if defined(IOS) && defined(HAVE_LIBRETRO)
    IOSGPU::Check();
#endif
    if (!use_worker_thread) {
        return;
    }
    prologue.reset();
    if (chunk->Empty() && held_chunks.empty()) {
        return;
    }

#if defined(IOS) && defined(HAVE_LIBRETRO)
    AZFlight::Scope flight{AZFlight::SchedulerProducer, 2};
#endif
    on_dispatch();

    {
#if defined(IOS) && defined(HAVE_LIBRETRO)
        flight.Set(3);
#endif
        std::unique_lock ql{queue_mutex};
#if defined(IOS) && defined(HAVE_LIBRETRO)
        // Only apply backpressure when a slow worker has accumulated a backlog.
        constexpr std::size_t max_queued_chunks = 64;
        using Budget = ShaderSafety::DrainBudget;
        Budget budget{Budget::Clock::now(), IOSGPU::WaitLimit};
        while (!event_cv.wait_until(ql, budget.Next(),
                                    [this] { return work_queue.size() < max_queued_chunks; })) {
            const auto dep = Budget::Time{std::chrono::duration_cast<Budget::Clock::duration>(
                std::chrono::nanoseconds(worker_dependency_ns.load(std::memory_order_acquire)))};
            const auto result = budget.OnTimeout(Budget::Clock::now(), dep);
            if (IOSGPU::Failed() || result != Budget::Result::Wait) {
                ql.unlock();
                IOSGPU::FailAndPark(result == Budget::Result::DependencyExpired
                                        ? IOSGPU::Failure::ShaderWait
                                        : IOSGPU::Failure::WorkerBackpressure,
                                    CurrentTick());
            }
        }
#endif
        // Preserve submission order and existing iOS queue backpressure for every held chunk.
        for (auto& held : held_chunks) {
#if defined(IOS) && defined(HAVE_LIBRETRO)
            while (!event_cv.wait_until(ql, budget.Next(),
                                        [this] { return work_queue.size() < max_queued_chunks; })) {
                const auto dep = Budget::Time{
                    std::chrono::duration_cast<Budget::Clock::duration>(std::chrono::nanoseconds(
                        worker_dependency_ns.load(std::memory_order_acquire)))};
                const auto result = budget.OnTimeout(Budget::Clock::now(), dep);
                if (IOSGPU::Failed() || result != Budget::Result::Wait) {
                    ql.unlock();
                    IOSGPU::FailAndPark(result == Budget::Result::DependencyExpired
                                            ? IOSGPU::Failure::ShaderWait
                                            : IOSGPU::Failure::WorkerBackpressure,
                                        CurrentTick());
                }
            }
#endif
            work_queue.push(std::move(held));
            event_cv.notify_all();
        }
        if (!chunk->Empty()) {
#if defined(IOS) && defined(HAVE_LIBRETRO)
            while (!event_cv.wait_until(ql, budget.Next(),
                                        [this] { return work_queue.size() < max_queued_chunks; })) {
                const auto dep = Budget::Time{
                    std::chrono::duration_cast<Budget::Clock::duration>(std::chrono::nanoseconds(
                        worker_dependency_ns.load(std::memory_order_acquire)))};
                const auto result = budget.OnTimeout(Budget::Clock::now(), dep);
                if (IOSGPU::Failed() || result != Budget::Result::Wait) {
                    ql.unlock();
                    IOSGPU::FailAndPark(result == Budget::Result::DependencyExpired
                                            ? IOSGPU::Failure::ShaderWait
                                            : IOSGPU::Failure::WorkerBackpressure,
                                        CurrentTick());
                }
            }
#endif
            work_queue.push(std::move(chunk));
        }
    }
    held_chunks.clear();

    event_cv.notify_all();
#if defined(IOS) && defined(HAVE_LIBRETRO)
    flight.Set(4);
#endif
    if (!chunk)
        AcquireNewChunk();
}

void Scheduler::DispatchFullChunk() {
    if (prologue && use_worker_thread && held_chunks.size() < MaxHeldChunks) {
        held_chunks.push_back(std::move(chunk));
        AcquireNewChunk();
        RewindBoxPerf::counters.held_chunks++;
        return;
    }
    DispatchWork();
}

void Scheduler::ReleaseHeldChunks() {
    // Use the same bounded dispatch path on iOS; also sends the current partial
    // chunk in order. The pass prologue is already closed.
    if (!held_chunks.empty())
        DispatchWork();
}

void Scheduler::RecordPrologue() {
    ClosePrologue();
    auto slot = std::make_shared<Prologue>();
    Record([slot](vk::CommandBuffer cmdbuf) {
        std::vector<std::function<void(vk::CommandBuffer)>> commands;
        {
            std::scoped_lock lock{slot->mutex};
            slot->executed = true;
            commands.swap(slot->commands);
        }
        for (const auto& command : commands)
            command(cmdbuf);
    });
    prologue = std::move(slot);
}

void Scheduler::ClosePrologue() {
    prologue.reset();
    ReleaseHeldChunks();
}

void Scheduler::WorkerThread(std::stop_token stop_token) {
    Common::SetCurrentThreadName("VulkanWorker");
#if defined(IOS) && defined(HAVE_LIBRETRO)
    AZFlight::RoleScope role{AZFlight::Role::Worker};
#endif

    const auto TryPopQueue{[this](auto& work) -> bool {
        if (work_queue.empty()) {
            return false;
        }

        work = std::move(work_queue.front());
        work_queue.pop();
        event_cv.notify_all();
        return true;
    }};

    while (!stop_token.stop_requested()) {
#if defined(IOS) && defined(HAVE_LIBRETRO)
        AZFlight::Scope flight{AZFlight::SchedulerWorker, 1};
#endif
        std::unique_ptr<CommandChunk> work;

        {
            std::unique_lock lk{queue_mutex};

#if defined(IOS) && defined(HAVE_LIBRETRO)
            flight.Set(0); // Normal idle wait, not a stall.
#endif
            // Wait for work.
            Common::CondvarWait(event_cv, lk, stop_token, [&] { return TryPopQueue(work); });

            // If we've been asked to stop, we're done.
            if (stop_token.stop_requested()) {
                return;
            }

            // Exchange lock ownership so that we take the execution lock before
            // the queue lock goes out of scope. This allows us to force execution
            // to complete in the next step.
#if defined(IOS) && defined(HAVE_LIBRETRO)
            flight.Set(2);
#endif
            std::unique_lock execution_lock{execution_mutex};
            lk.unlock();

            // Perform the work, tracking whether the chunk was a submission
            // before executing.
            const bool has_submit = work->HasSubmit();
#if defined(IOS) && defined(HAVE_LIBRETRO)
            flight.Set(3);
#endif
            const u64 cpu_start = RewindBoxPerf::ThreadCpuNs();
            work->ExecuteAll(current_cmdbuf);

            // If the chunk was a submission, reallocate the command buffer.
            if (has_submit) {
#if defined(IOS) && defined(HAVE_LIBRETRO)
                flight.Set(4);
#endif
                AllocateWorkerCommandBuffers();
            }
            const u64 cpu_end = RewindBoxPerf::ThreadCpuNs();
            if (cpu_start != 0 && cpu_end >= cpu_start) {
                RewindBoxPerf::worker_cpu_ns.fetch_add(cpu_end - cpu_start,
                                                       std::memory_order_relaxed);
            }
        }

        {
#if defined(IOS) && defined(HAVE_LIBRETRO)
            flight.Set(5);
#endif
            std::scoped_lock rl{reserve_mutex};

            // Recycle the chunk back to the reserve.
            chunk_reserve.emplace_back(std::move(work));
        }
    }
}

#if defined(IOS) && defined(HAVE_LIBRETRO)
void Scheduler::InitializeGpuProfile(const Instance& instance) {
    if (!RewindBoxPerf::Enabled()) {
        return;
    }
    try {
        const auto families = instance.GetPhysicalDevice().getQueueFamilyProperties();
        const auto family = instance.GetGraphicsQueueFamilyIndex();
        if (family >= families.size() || families[family].timestampValidBits == 0) {
            LOG_INFO(Render_Vulkan, "[rb-perf] gpu-timestamp unavailable: queue has no timestamps");
            return;
        }
        gpu_profile_bits = families[family].timestampValidBits;
        gpu_profile_period = instance.GetPhysicalDevice().getProperties().limits.timestampPeriod;
        if (gpu_profile_bits > 64 || !(gpu_profile_period > 0)) {
            LOG_INFO(Render_Vulkan,
                     "[rb-perf] gpu-timestamp unavailable: invalid timestamp properties");
            return;
        }
        gpu_profile_device = instance.GetDevice();
        const vk::QueryPoolCreateInfo info = {
            .queryType = vk::QueryType::eTimestamp,
            .queryCount = GpuProfileSlots * 2,
        };
        gpu_profile_pool = gpu_profile_device.createQueryPoolUnique(info);
        gpu_profile_window = std::chrono::steady_clock::now();
        LOG_INFO(Render_Vulkan, "[rb-perf] gpu-timestamp enabled bits={} period_ns={}",
                 gpu_profile_bits, gpu_profile_period);
    } catch (...) {
        LOG_WARNING(Render_Vulkan,
                    "[rb-perf] gpu-timestamp unavailable: query initialization failed");
    }
}

void Scheduler::BeginGpuProfile() {
    gpu_profile_slot = GpuProfileSlots;
    if (!gpu_profile_pool || gpu_profile_disabled) {
        return;
    }

    // Read only queries whose submission already completed. No WAIT_BIT, no
    // extra semaphore wait, no queue/device idle, and no extra Refresh call.
    const u64 completed = master_semaphore->KnownGpuTick();
    for (u32 slot = 0; slot < GpuProfileSlots; ++slot) {
        if (!gpu_profile_ticks[slot] || gpu_profile_ticks[slot] > completed) {
            continue;
        }
        std::array<u64, 4> values{};
        const auto result = gpu_profile_device.getQueryPoolResults(
            *gpu_profile_pool, slot * 2, 2, sizeof(values), values.data(), sizeof(u64) * 2,
            vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWithAvailability);
        gpu_profile_ticks[slot] = 0;
        if (result == vk::Result::eErrorDeviceLost) {
            IOSGPU::FailAndPark(IOSGPU::Failure::DriverQuery, completed);
        }
        if (result != vk::Result::eSuccess && result != vk::Result::eNotReady) {
            gpu_profile_disabled = true;
            LOG_WARNING(Render_Vulkan, "[rb-perf] gpu-timestamp disabled: query read failed");
            return;
        }
        if (result != vk::Result::eSuccess || !values[1] || !values[3]) {
            ++gpu_profile_missed;
            continue;
        }
        const u64 mask = gpu_profile_bits == 64 ? ~u64{0} : (u64{1} << gpu_profile_bits) - 1;
        const double elapsed =
            static_cast<double>((values[2] - values[0]) & mask) * gpu_profile_period;
        // Discard implausible timestamps, including driver-specific invalid samples.
        if (!(elapsed >= 0 && elapsed <= 60e9)) {
            ++gpu_profile_missed;
            continue;
        }
        AZFlight::Mark(AZFlight::GpuSampleUs, static_cast<u64>(elapsed / 1000.0));
        ++gpu_profile_samples;
        gpu_profile_span_ns += elapsed;
        gpu_profile_max_ns = std::max(gpu_profile_max_ns, elapsed);
    }

    const auto now = std::chrono::steady_clock::now();
    if (now - gpu_profile_window >= std::chrono::seconds(5)) {
        const double wall_ms =
            std::chrono::duration<double, std::milli>(now - gpu_profile_window).count();
        // Top-to-bottom GPU command-buffer spans can overlap and include
        // dependencies; they are not a hardware utilization percentage.
        LOG_INFO(Render_Vulkan,
                 "[rb-perf] gpu-timestamp wall_ms={:.1f} samples={} missed={} "
                 "span_sum_ms={:.2f} span_avg_ms={:.3f} span_max_ms={:.3f} completed_tick={}",
                 wall_ms, gpu_profile_samples, gpu_profile_missed, gpu_profile_span_ns / 1e6,
                 gpu_profile_samples ? gpu_profile_span_ns / (1e6 * gpu_profile_samples) : 0.0,
                 gpu_profile_max_ns / 1e6, completed);
        gpu_profile_window = now;
        gpu_profile_samples = gpu_profile_missed = 0;
        gpu_profile_span_ns = gpu_profile_max_ns = 0;
    }

    if (!RewindBoxPerf::Enabled()) {
        return;
    }
    for (u32 i = 0; i < GpuProfileSlots; ++i) {
        const u32 slot = (gpu_profile_cursor + i) % GpuProfileSlots;
        if (gpu_profile_ticks[slot] != 0) {
            continue;
        }
        gpu_profile_slot = slot;
        gpu_profile_cursor = (slot + 1) % GpuProfileSlots;
        current_cmdbuf.resetQueryPool(*gpu_profile_pool, slot * 2, 2);
        current_cmdbuf.writeTimestamp(vk::PipelineStageFlagBits::eTopOfPipe, *gpu_profile_pool,
                                      slot * 2);
        return;
    }
    ++gpu_profile_missed; // Ring full: skip instrumentation, not GPU work.
}

void Scheduler::EndGpuProfile(u64 tick) {
    if (gpu_profile_slot == GpuProfileSlots) {
        return;
    }
    current_cmdbuf.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, *gpu_profile_pool,
                                  gpu_profile_slot * 2 + 1);
    gpu_profile_ticks[gpu_profile_slot] = tick;
    gpu_profile_slot = GpuProfileSlots;
}
#endif

void Scheduler::AllocateWorkerCommandBuffers() {
    const vk::CommandBufferBeginInfo begin_info = {
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
    };

    current_cmdbuf = command_pool.Commit();
    current_cmdbuf.begin(begin_info);
#if defined(IOS) && defined(HAVE_LIBRETRO)
    BeginGpuProfile();
#endif
}

void Scheduler::SubmitExecution(vk::Semaphore signal_semaphore, vk::Semaphore wait_semaphore,
                                std::function<void(vk::CommandBuffer, u64)> submit) {
    state = StateFlags::AllDirty;
#if defined(IOS) && defined(HAVE_LIBRETRO)
    AZFlight::Scope flight{AZFlight::SchedulerProducer, 1};
    // Bound outstanding GPU submissions (not emulated FPS). Normal frames
    // never wait while the GPU keeps up; preserve asynchronous overlap.
    IOSGPU::Check();
    const u64 tick = master_semaphore->CurrentTick();
    if (tick > max_pending_submissions &&
        !master_semaphore->IsFree(tick - max_pending_submissions)) {
        const u64 target = tick - max_pending_submissions;
        const u64 wait_start = AZFlight::ClockNs();
        AZFlight::Mark(AZFlight::PressureTick, target);
        AZFlight::Mark(AZFlight::PressureStartNs, wait_start);
        AZFlight::Mark(AZFlight::PressureStage, 1);
        static_cast<MasterSemaphoreLibRetro*>(master_semaphore.get())
            ->WaitForSubmission(target, worker_dependency_ns);
        const u64 submitted = AZFlight::ClockNs();
        AZFlight::Mark(AZFlight::PressureStage, 2);
        master_semaphore->Wait(target);
        const u64 elapsed = AZFlight::ClockNs() - wait_start;
        AZFlight::FinishWait(AZFlight::PressureStartNs, AZFlight::PressureLastUs,
                             AZFlight::PressureMaxUs, elapsed);
        AZFlight::Mark(AZFlight::PressureStage, 0);
        if (RewindBoxPerf::Enabled()) {
            ++RewindBoxPerf::counters.backpressure_calls;
            RewindBoxPerf::counters.backpressure_ns += elapsed;
            RewindBoxPerf::counters.gate_wait_ns += submitted - wait_start;
        }
    }
#endif
    const u64 signal_value = master_semaphore->NextTick();
    RewindBoxPerf::counters.submits++;
#if defined(IOS) && defined(HAVE_LIBRETRO)
    IOSGPU::queued_tick.store(signal_value, std::memory_order_relaxed);
#endif

#if defined(IOS) && defined(HAVE_LIBRETRO)
    flight.Set(7);
#endif
    on_submit();

    Record([signal_semaphore, wait_semaphore, signal_value, this,
            submit = std::move(submit)](vk::CommandBuffer cmdbuf) {
        MICROPROFILE_SCOPE(Vulkan_Submit);
#if defined(IOS) && defined(HAVE_LIBRETRO)
        AZFlight::Scope flight{AZFlight::SchedulerWorker, 6};
        EndGpuProfile(signal_value);
#endif
        std::scoped_lock lock{submit_mutex};
#if defined(IOS) && defined(HAVE_LIBRETRO)
        flight.Set(7);
#endif
        if (submit) {
            submit(cmdbuf, signal_value);
        } else {
            master_semaphore->SubmitWork(cmdbuf, wait_semaphore, signal_semaphore, signal_value);
        }
    });

#if defined(IOS) && defined(HAVE_LIBRETRO)
    flight.Set(8);
#endif
    master_semaphore->Refresh();

    if (!use_worker_thread) {
        AllocateWorkerCommandBuffers();
    } else {
        chunk->MarkSubmit();
        DispatchWork();
    }
}

void Scheduler::AcquireNewChunk() {
    std::scoped_lock lock{reserve_mutex};
    if (chunk_reserve.empty()) {
        chunk = std::make_unique<CommandChunk>();
        return;
    }

    chunk = std::move(chunk_reserve.back());
    chunk_reserve.pop_back();
}

} // namespace Vulkan
