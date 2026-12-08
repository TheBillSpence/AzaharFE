// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <mutex>
#include <utility>
#include "common/microprofile.h"
#include "common/thread.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_rewindbox_perf.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#ifdef HAVE_LIBRETRO
#include "citra_libretro/libretro_vk.h"
#endif
#if defined(IOS) && defined(HAVE_LIBRETRO)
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
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        deadline.time_since_epoch()).count();
    worker_dependency_ns.store(ns, std::memory_order_release);
    AZFlight::Mark(AZFlight::WorkerDependencyDeadline, static_cast<std::uint64_t>(ns));
}

bool Scheduler::WaitDispatchedWorkFor(std::chrono::milliseconds timeout) {
    if (!use_worker_thread) {
        return true;
    }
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
        IOSGPU::Latch(outcome == Budget::Result::DependencyExpired
                          ? IOSGPU::Failure::ShaderWait : IOSGPU::Failure::WorkerDrain,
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
                                        : IOSGPU::Failure::WorkerBackpressure, CurrentTick());
            }
        }
#endif
        // Preserve submission order and existing iOS queue backpressure for every held chunk.
        for (auto& held : held_chunks) {
#if defined(IOS) && defined(HAVE_LIBRETRO)
            while (!event_cv.wait_until(ql, budget.Next(),
                                        [this] { return work_queue.size() < max_queued_chunks; })) {
                const auto dep = Budget::Time{std::chrono::duration_cast<Budget::Clock::duration>(
                    std::chrono::nanoseconds(worker_dependency_ns.load(std::memory_order_acquire)))};
                const auto result = budget.OnTimeout(Budget::Clock::now(), dep);
                if (IOSGPU::Failed() || result != Budget::Result::Wait) {
                    ql.unlock();
                    IOSGPU::FailAndPark(result == Budget::Result::DependencyExpired
                                            ? IOSGPU::Failure::ShaderWait
                                            : IOSGPU::Failure::WorkerBackpressure, CurrentTick());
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
                const auto dep = Budget::Time{std::chrono::duration_cast<Budget::Clock::duration>(
                    std::chrono::nanoseconds(worker_dependency_ns.load(std::memory_order_acquire)))};
                const auto result = budget.OnTimeout(Budget::Clock::now(), dep);
                if (IOSGPU::Failed() || result != Budget::Result::Wait) {
                    ql.unlock();
                    IOSGPU::FailAndPark(result == Budget::Result::DependencyExpired
                                            ? IOSGPU::Failure::ShaderWait
                                            : IOSGPU::Failure::WorkerBackpressure, CurrentTick());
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
    if (!chunk) AcquireNewChunk();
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
    if (!held_chunks.empty()) DispatchWork();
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
        for (const auto& command : commands) command(cmdbuf);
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

void Scheduler::AllocateWorkerCommandBuffers() {
    const vk::CommandBufferBeginInfo begin_info = {
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
    };

    current_cmdbuf = command_pool.Commit();
    current_cmdbuf.begin(begin_info);
}

void Scheduler::SubmitExecution(vk::Semaphore signal_semaphore, vk::Semaphore wait_semaphore,
                                std::function<void(vk::CommandBuffer, u64)> submit) {
    state = StateFlags::AllDirty;
#if defined(IOS) && defined(HAVE_LIBRETRO)
    AZFlight::Scope flight{AZFlight::SchedulerProducer, 1};
    // Bound outstanding GPU submissions (not emulated FPS). Normal frames
    // never wait while the GPU keeps up; preserve asynchronous overlap.
    IOSGPU::Check();
    constexpr u64 max_pending_submissions = 8;
    const u64 tick = master_semaphore->CurrentTick();
    if (tick > max_pending_submissions &&
        !master_semaphore->IsFree(tick - max_pending_submissions)) {
        master_semaphore->Wait(tick - max_pending_submissions);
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
