// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once
#include <atomic>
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
    Count
};
constexpr std::uint64_t LegacyVersion = 0x415a464c00000001ULL;
constexpr std::uint64_t AllocationVersion = 0x415a464c00000002ULL;
constexpr std::uint64_t CoreVersion = 0x415a464c00000003ULL;
constexpr std::uint64_t GpuVersion = 0x415a464c00000004ULL;
constexpr std::uint64_t Version = 0x415a464c00000005ULL;
constexpr std::size_t GpuBytesV4 = CpuStart * sizeof(std::uint64_t);
enum CpuChoice : unsigned {
    Opening, CheckDebugger, WaitDebugger, ProbeMappings, JitReady,
    NoPermission, Interpreted, CheckBundle, BundleReady, BundleRunning, BundleRejected
};
inline const char* CpuName(std::uint64_t choice) {
    constexpr const char* names[] = {"opening", "checking", "waiting", "mapping", "jit",
        "fastinterp-no-permission", "fastinterp", "checking-bundle", "bundle-ready",
        "native", "bundle-rejected"};
    return choice <= BundleRejected ? names[choice] : "unknown";
}
constexpr std::size_t CoreBytesV3 = FailureContextReady * sizeof(std::uint64_t);
constexpr std::size_t AllocationBytesV2 = CorePhase * sizeof(std::uint64_t);
constexpr std::size_t LegacyBytes = AllocationBytes * sizeof(std::uint64_t);
struct Record {
    alignas(8) std::uint64_t slots[Count];
};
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
