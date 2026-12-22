// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
namespace AZFlight {
enum Slot : unsigned {
    Magic,
    Session,
    Clean,
    FramePhase,
    VideoCount,
    MetalProducer,
    MetalWorker,
    MetalSubmit,
    JitCore0,
    JitCore1,
    JitCore2,
    JitCore3,
    JitBudget,
    Watchdog,
    AllocationBytes,
    AllocationStage,
    AllocationRPCs,
    CorePhase,
    CoreSlices,
    PresentPhase,
    SchedulerProducer,
    SchedulerWorker,
    DriverProducer,
    DriverWorker,
    GpuFailure,
    VideoReturned,
    UIAcknowledged,
    WatchdogPhase,
    FailureContextReady,
    FailureWait,
    FailureWorker,
    FailureDriver,
    FailureMetal,
    WorkerDependencyDeadline,
    FailureDependencyDeadline,
    MetalCombined,
    MetalDirect,
    AllocationDetail,
    AllocationStartedNs,
    QueueLockLate,
    CpuStart,
    PermissionWaitMs,
    AotEntries,
    AotCalls,
    AotTicks,
    AotFallbackTicks,
    AotMisses,
    AotStale,
    // v6. Live waits, warmup and the latest complete renderer profile window.
    PressureTick,
    PressureStage,
    PressureStartNs,
    PressureLastUs,
    PressureMaxUs,
    GpuSampleUs,
    PipelineStartNs,
    PipelineLastUs,
    PipelineMaxUs,
    WarmReady,
    WarmTotal,
    CacheRebuiltMask,
    WindowFrames,
    WindowUs,
    Scale,
    ManagedPasses,
    ClearPasses,
    BlitPasses,
    ScreenPasses,
    PartialFolded,
    FeedbackCopies,
    FeedbackPixels,
    ControlPixels,
    ActualPixels,
    PipelinesBuilt,
    PipelineWaitUs,
    SubmissionWaitUs,
    CompletionWaitUs,
    // v7. Guest work and display-only frames have separate counters.
    NativeAcceleration,
    NativeClock,
    NativeReads,
    NativeWrites,
    NativeRescues,
    CompositeMode,
    CompositeStage,
    CompositeReal,
    CompositeExtra,
    CompositeDropped,
    CompositeFallback,
    CompositeShader,
    CompositeWaitUs,
    CompositeDrawUs,
    CompositePeakUs,
    CompositeLeases,
    // v8. Keep late JIT confirmation separate from a request or a permission bit.
    GameTitle,
    JitRequested,
    JitWaitEnabled,
    LateJitStage,
    LateJitChecks,
    LateJitFrame,
    JitExecuted,
    BundleKind,
    ScanTargets,
    ScanKernels,
    ScanJitBindings,
    ScanInterpBindings,
    StateOperation,
    StateSlot,
    StateResult,
    StateBytes,
    StateFrame,
    StopPhase,
    StopMs,
    StopDelayed,
    // v10. Debug connection, live work and longest sampled stall (survives Stop).
    DebugFlags,
    DebugStableMs,
    DebugStep,
    RunStage,
    RunPC,
    RunService,
    RunEvent,
    StallFrame,
    StallMs,
    StallPhase,
    StallSlices,
    StallStage,
    StallPC,
    StallService,
    StallEvent,
    StallScheduler,
    StallDriver,
    StallMetal,
    StallAvailableMiB,
    LongestRunUs,
    LogDrops,
    Count
};
constexpr std::uint64_t LegacyVersion = 0x415a464c00000001ULL;
constexpr std::uint64_t AllocationVersion = 0x415a464c00000002ULL;
constexpr std::uint64_t CoreVersion = 0x415a464c00000003ULL;
constexpr std::uint64_t GpuVersion = 0x415a464c00000004ULL;
constexpr std::uint64_t NativeVersion = 0x415a464c00000005ULL;
constexpr std::uint64_t RendererVersion = 0x415a464c00000006ULL;
constexpr std::uint64_t CompositeVersion = 0x415a464c00000007ULL;
constexpr std::uint64_t RoutingVersion = 0x415a464c00000008ULL;
constexpr std::uint64_t StateVersion = 0x415a464c00000009ULL;
constexpr std::uint64_t Version = 0x415a464c0000000aULL;
constexpr std::size_t StateBytesV9 = DebugFlags * sizeof(std::uint64_t);
constexpr std::size_t RoutingBytesV8 = StateOperation * sizeof(std::uint64_t);
constexpr std::size_t CompositeBytesV7 = GameTitle * sizeof(std::uint64_t);
constexpr std::size_t RendererBytesV6 = NativeAcceleration * sizeof(std::uint64_t);
constexpr std::size_t NativeBytesV5 = PressureTick * sizeof(std::uint64_t);
constexpr std::size_t GpuBytesV4 = CpuStart * sizeof(std::uint64_t);
enum CpuChoice : unsigned {
    Opening,
    CheckDebugger,
    WaitDebugger,
    ProbeMappings,
    JitReady,
    NoPermission,
    Interpreted,
    CheckBundle,
    BundleReady,
    BundleRunning,
    BundleRejected
};
inline const char* CpuName(std::uint64_t choice) {
    constexpr const char* names[] = {"opening",
                                     "checking",
                                     "waiting",
                                     "mapping",
                                     "jit",
                                     "fastinterp-no-permission",
                                     "fastinterp",
                                     "checking-bundle",
                                     "bundle-ready",
                                     "native",
                                     "bundle-rejected"};
    return choice <= BundleRejected ? names[choice] : "unknown";
}
constexpr std::size_t CoreBytesV3 = FailureContextReady * sizeof(std::uint64_t);
constexpr std::size_t AllocationBytesV2 = CorePhase * sizeof(std::uint64_t);
constexpr std::size_t LegacyBytes = AllocationBytes * sizeof(std::uint64_t);
struct Record {
    alignas(8) std::uint64_t slots[Count];
};
constexpr bool ValidRecord(std::uint64_t version, std::size_t bytes) {
    return (version == Version && bytes == sizeof(Record)) ||
           (version == StateVersion && bytes == StateBytesV9) ||
           (version == RoutingVersion && bytes == RoutingBytesV8) ||
           (version == CompositeVersion && bytes == CompositeBytesV7) ||
           (version == RendererVersion && bytes == RendererBytesV6) ||
           (version == NativeVersion && bytes == NativeBytesV5) ||
           (version == GpuVersion && bytes == GpuBytesV4) ||
           (version == CoreVersion && bytes == CoreBytesV3) ||
           (version == AllocationVersion && bytes == AllocationBytesV2) ||
           (version == LegacyVersion && bytes == LegacyBytes);
}
static_assert(__atomic_always_lock_free(sizeof(std::uint64_t), nullptr));
inline void Put(Record* r, Slot slot, std::uint64_t value) {
    if (r)
        __atomic_store_n(&r->slots[slot], value, __ATOMIC_RELAXED);
}
inline std::uint64_t Get(const Record* r, Slot slot) {
    return r ? __atomic_load_n(&r->slots[slot], __ATOMIC_RELAXED) : 0;
}
inline void Publish(Record* r, Slot slot, std::uint64_t value) {
    if (r)
        __atomic_store_n(&r->slots[slot], value, __ATOMIC_RELEASE);
}
inline std::uint64_t ReadPublished(const Record* r, Slot slot) {
    return r ? __atomic_load_n(&r->slots[slot], __ATOMIC_ACQUIRE) : 0;
}
inline std::uint64_t Frame(std::uint64_t completed, unsigned phase) {
    return (completed << 8) | (phase & 255);
}
inline std::uint64_t Jit(std::uint32_t pc, bool active) {
    return (std::uint64_t{pc} << 1) | unsigned(active);
}
// All old offsets are preserved. The frontend owns the mapping; it registers
// the core pointer before initialization and unregisters after workers join.
inline std::atomic<Record*> core_record{nullptr};
inline void RegisterCore(Record* record) {
    core_record.store(record, std::memory_order_relaxed);
}
inline void Mark(Slot slot, std::uint64_t value) {
    Put(core_record.load(std::memory_order_relaxed), slot, value);
}

inline std::uint64_t ClockNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
// The gameplay observer is the sole writer. Capture live fields before RAII
// scopes unwind. Counters are samples, not a simultaneous thread backtrace.
inline void CaptureStall(Record* r, std::uint64_t frame, std::uint64_t ms,
                         std::uint64_t available) {
    if (!r || !ms || ms <= Get(r, StallMs))
        return;
    auto pack = [r](Slot a, Slot b, Slot c) {
        return (Get(r, a) & 0xffff) | ((Get(r, b) & 0xffff) << 16) | ((Get(r, c) & 0xffff) << 32);
    };
    Put(r, StallFrame, frame);
    Put(r, StallPhase, Get(r, CorePhase));
    Put(r, StallSlices, Get(r, CoreSlices));
    Put(r, StallStage, Get(r, RunStage));
    Put(r, StallPC, Get(r, RunPC));
    Put(r, StallService, Get(r, RunService));
    Put(r, StallEvent, Get(r, RunEvent));
    Put(r, StallScheduler, pack(SchedulerProducer, SchedulerWorker, PressureStage));
    Put(r, StallDriver, pack(DriverProducer, DriverWorker, PresentPhase));
    Put(r, StallMetal, pack(MetalProducer, MetalWorker, MetalSubmit));
    Put(r, StallAvailableMiB, available);
    Publish(r, StallMs, ms);
}

// One writer per wait type. Leave the start time intact on a parked worker.
inline void FinishWait(Slot start, Slot last, Slot peak, std::uint64_t elapsed_ns) {
    auto* r = core_record.load(std::memory_order_relaxed);
    const auto us = elapsed_ns / 1000;
    Put(r, last, us);
    if (us > Get(r, peak))
        Put(r, peak, us);
    Put(r, start, 0);
}

// Scope restores its caller's stage, including nested scheduler calls. Each
// stage slot has one writer thread; unknown driver callers are not attributed
// to the producer or scheduler worker.
enum class Role { Unknown, Producer, Worker };
inline thread_local Role driver_role = Role::Unknown;
class RoleScope {
public:
    explicit RoleScope(Role role) : previous{driver_role} {
        driver_role = role;
    }
    ~RoleScope() {
        driver_role = previous;
    }
    RoleScope(const RoleScope&) = delete;
    RoleScope& operator=(const RoleScope&) = delete;

private:
    Role previous;
};
class Scope {
public:
    Scope(Slot slot_, std::uint64_t stage)
        : record{slot_ == Count ? nullptr : core_record.load(std::memory_order_relaxed)},
          slot{slot_}, previous{Get(record, slot)} {
        Set(stage);
    }
    ~Scope() {
        Set(previous);
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
    void Set(std::uint64_t stage) const {
        Put(record, slot, stage);
    }

private:
    Record* record;
    Slot slot;
    std::uint64_t previous;
};
inline Slot DriverSlot() {
    return driver_role == Role::Producer ? DriverProducer
           : driver_role == Role::Worker ? DriverWorker
                                         : Count;
}
} // namespace AZFlight
