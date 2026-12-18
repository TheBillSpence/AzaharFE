// Copyright 2019 yuzu Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>
#include "common/alignment.h"
#include "common/common_funcs.h"
#include "common/polyfill_thread.h"
#include "video_core/renderer_vulkan/vk_master_semaphore.h"
#include "video_core/renderer_vulkan/vk_resource_pool.h"

namespace Vulkan {

enum class StateFlags {
    AllDirty = 0,
    Pipeline = 1 << 0,
    DescriptorSets = 1 << 1,
};
DECLARE_ENUM_FLAG_OPERATORS(StateFlags)

class Instance;

/// The scheduler abstracts command buffer and fence management with an interface that's able to do
/// OpenGL-like operations on Vulkan command buffers.
class Scheduler {
public:
    explicit Scheduler(const Instance& instance);
    ~Scheduler();

    /// Sends the current execution context to the GPU.
    void Flush(vk::Semaphore signal = nullptr, vk::Semaphore wait = nullptr);

    /// Sends the current execution context to the GPU and waits for it to complete.
    void Finish(vk::Semaphore signal = nullptr, vk::Semaphore wait = nullptr);

    /// Waits for the worker thread to finish executing everything. After this function returns it's
    /// safe to touch worker resources.
    void WaitWorker();

#if defined(IOS) && defined(HAVE_LIBRETRO)
    // Wait only for already-dispatched work; never enqueue or block indefinitely.
    bool WaitDispatchedWorkFor(std::chrono::milliseconds timeout);
    // Published only by this scheduler's worker while blocked on a required bind.
    void SetWorkerDependency(std::chrono::steady_clock::time_point deadline);
    // Custom ordered submission for an already-recorded iOS presentation blit.
    void FlushWithSubmit(std::function<void(vk::CommandBuffer, u64)> submit);
#endif

    /// Waits for the given tick to trigger on the GPU.
    void Wait(u64 tick);

    /// Sends currently recorded work to the worker thread.
    void DispatchWork();

    /// Records the command to the current chunk.
    template <typename T>
    void Record(T&& command) {
        // RewindBox: work held back for the next command (the deferred clears of RenderManager)
        // is recorded first, so it keeps its place in the command stream.
        if (before_record_pending) [[unlikely]] {
            RunBeforeRecord();
        }
        if (chunk->Record(command)) {
            return;
        }
        DispatchFullChunk();
        (void)chunk->Record(command);
    }

    /// RewindBox: records a command outside any render pass that touches none of the images
    /// whose clear RenderManager holds back (the caller has recorded those of its own images,
    /// RenderManager::FlushDeferredClears(images)). The other held clears keep waiting for the
    /// render pass that can take them as its load operation: an upload, a copy or a new image
    /// between a frame clear and the first draw no longer costs a separate clear and a reload.
    template <typename T>
    void RecordIndependent(T&& command) {
        if (chunk->Record(command)) {
            return;
        }
        DispatchFullChunk();
        (void)chunk->Record(command);
    }

    /// RewindBox: records the prologue of the render pass about to begin (RenderManager, right
    /// before it records the begin): commands appended to it while that pass is open
    /// (AppendToPrologue) run there, before the pass begins, instead of ending it.
    void RecordPrologue();

    /// RewindBox: appends `command` (outside any render pass) to the prologue of the open render
    /// pass. False when there is none or the worker may already have run it: the caller then ends
    /// the pass and records the command in place, as before.
    template <typename T>
    bool AppendToPrologue(T&& command) {
        if (!prologue) {
            return false;
        }
        std::scoped_lock lock{prologue->mutex};
        if (prologue->executed) {
            return false;
        }
        prologue->commands.emplace_back(std::forward<T>(command));
        return true;
    }

    /// RewindBox: the render pass of the prologue ended: no command can join it any more, and
    /// the chunks held back for it go to the worker, in order.
    void ClosePrologue();

    /// RewindBox: true while work is held back for the next command.
    [[nodiscard]] bool IsBeforeRecordPending() const noexcept {
        return before_record_pending;
    }

    /// RewindBox: `func` runs once right before the next recorded command after
    /// RequestBeforeRecord, on the thread that records it.
    void RegisterBeforeRecord(std::function<void()>&& func) {
        before_record = std::move(func);
    }

    /// RewindBox: the before-record callback is wanted ahead of the next recorded command.
    void RequestBeforeRecord() noexcept {
        before_record_pending = true;
    }

    /// RewindBox: the before-record callback is no longer wanted.
    void CancelBeforeRecord() noexcept {
        before_record_pending = false;
    }

    /// Marks the provided state as non dirty
    void MarkStateNonDirty(StateFlags flag) noexcept {
        state |= flag;
    }

    /// Marks the provided state as dirty
    void MakeDirty(StateFlags flag) noexcept {
        state &= ~flag;
    }

    /// Returns true if the state is dirty
    [[nodiscard]] bool IsStateDirty(StateFlags flag) const noexcept {
        return False(state & flag);
    }

    /// Registers a callback to perform on queue submission.
    void RegisterOnSubmit(std::function<void()>&& func) {
        on_submit = std::move(func);
    }

    /// Registers a callback to perform on queue submission.
    void RegisterOnDispatch(std::function<void()>&& func) {
        on_dispatch = std::move(func);
    }

    /// Returns the current command buffer tick.
    [[nodiscard]] u64 CurrentTick() const noexcept {
        return master_semaphore->CurrentTick();
    }

    /// Returns true when a tick has been triggered by the GPU.
    [[nodiscard]] bool IsFree(u64 tick) const noexcept {
        return master_semaphore->IsFree(tick);
    }

    /// Returns the master timeline semaphore.
    [[nodiscard]] MasterSemaphore* GetMasterSemaphore() noexcept {
        return master_semaphore.get();
    }

    std::mutex submit_mutex;

private:
    class Command {
    public:
        virtual ~Command() = default;

        virtual void Execute(vk::CommandBuffer cmdbuf) const = 0;

        Command* GetNext() const {
            return next;
        }

        void SetNext(Command* next_) {
            next = next_;
        }

    private:
        Command* next = nullptr;
    };

    template <typename T>
    class TypedCommand final : public Command {
    public:
        explicit TypedCommand(T&& command_) : command{std::move(command_)} {}
        ~TypedCommand() override = default;

        TypedCommand(TypedCommand&&) = delete;
        TypedCommand& operator=(TypedCommand&&) = delete;

        void Execute(vk::CommandBuffer cmdbuf) const override {
            command(cmdbuf);
        }

    private:
        T command;
    };

    class CommandChunk final {
    public:
        void ExecuteAll(vk::CommandBuffer cmdbuf);

        template <typename T>
        bool Record(T& command) {
            using FuncType = TypedCommand<T>;
            static_assert(sizeof(FuncType) < sizeof(data), "Lambda is too large");

            command_offset = Common::AlignUp(command_offset, alignof(FuncType));
            if (command_offset > sizeof(data) - sizeof(FuncType)) {
                return false;
            }
            ++recorded_counts;
            Command* const current_last = last;
            last = new (data.data() + command_offset) FuncType(std::move(command));

            if (current_last) {
                current_last->SetNext(last);
            } else {
                first = last;
            }
            command_offset += sizeof(FuncType);
            return true;
        }

        void MarkSubmit() {
            submit = true;
        }

        bool Empty() const {
            return recorded_counts == 0;
        }

        bool HasSubmit() const {
            return submit;
        }

    private:
        Command* first = nullptr;
        Command* last = nullptr;

        std::size_t recorded_counts = 0;
        std::size_t command_offset = 0;
        bool submit = false;
        alignas(std::max_align_t) std::array<u8, 0x8000> data{};
    };

private:
    void WorkerThread(std::stop_token stop_token);

    void AllocateWorkerCommandBuffers();
#if defined(IOS) && defined(HAVE_LIBRETRO)
    void InitializeGpuProfile(const Instance& instance);
    void BeginGpuProfile();
    void EndGpuProfile(u64 tick);
#endif

    void SubmitExecution(vk::Semaphore signal_semaphore, vk::Semaphore wait_semaphore,
                         std::function<void(vk::CommandBuffer, u64)> submit = {});

    void AcquireNewChunk();

    void RunBeforeRecord() {
        // Cleared first: the callback records commands itself.
        before_record_pending = false;
        if (before_record) {
            before_record();
        }
    }

    /// RewindBox: the current chunk is full. While a prologue is open it is held back (the
    /// worker would run the prologue before the commands of its pass are appended).
    void DispatchFullChunk();

    /// RewindBox: sends the held chunks to the worker, in order, before any later chunk.
    void ReleaseHeldChunks();

    struct Prologue {
        std::mutex mutex;
        bool executed{};
        std::vector<std::function<void(vk::CommandBuffer)>> commands;
    };
#if defined(IOS) && defined(HAVE_LIBRETRO)
    // Bound producer-side hoisting latency on the mobile shared-queue path.
    static constexpr std::size_t MaxHeldChunks = 8;
#else
    static constexpr std::size_t MaxHeldChunks = 64;
#endif

private:
    std::unique_ptr<MasterSemaphore> master_semaphore;
    CommandPool command_pool;
    std::unique_ptr<CommandChunk> chunk;
    std::queue<std::unique_ptr<CommandChunk>> work_queue;
    std::vector<std::unique_ptr<CommandChunk>> chunk_reserve;
    vk::CommandBuffer current_cmdbuf;
    StateFlags state{};
    std::function<void()> on_submit;
    std::function<void()> on_dispatch;
    std::function<void()> before_record;
    bool before_record_pending{};
    std::shared_ptr<Prologue> prologue;
    std::vector<std::unique_ptr<CommandChunk>> held_chunks;
#if defined(IOS) && defined(HAVE_LIBRETRO)
    u64 max_pending_submissions = 8;
    std::timed_mutex execution_mutex;
    std::atomic<std::int64_t> worker_dependency_ns{0};
#else
    std::mutex execution_mutex;
#endif
    std::mutex reserve_mutex;
    std::mutex queue_mutex;
    std::condition_variable_any event_cv;
#if defined(IOS) && defined(HAVE_LIBRETRO)
    // Worker-owned after construction. Destroy the worker before the query pool.
    static constexpr u32 GpuProfileSlots = 16;
    vk::Device gpu_profile_device;
    vk::UniqueQueryPool gpu_profile_pool;
    std::array<u64, GpuProfileSlots> gpu_profile_ticks{};
    u32 gpu_profile_bits{};
    double gpu_profile_period{};
    u32 gpu_profile_slot = GpuProfileSlots;
    u32 gpu_profile_cursor{};
    u64 gpu_profile_samples{};
    u64 gpu_profile_missed{};
    double gpu_profile_span_ns{};
    double gpu_profile_max_ns{};
    bool gpu_profile_disabled{};
    std::chrono::steady_clock::time_point gpu_profile_window{};
#endif
    std::jthread worker_thread;
    bool use_worker_thread;
};

} // namespace Vulkan
