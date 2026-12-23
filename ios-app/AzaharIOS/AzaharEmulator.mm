#import "AzaharEmulator.h"
#import "AZStateArchive.h"
#import "AZPreferences.h"
#import "AZOptions.h"
#import "AZAudioOutput.h"
#import <QuartzCore/CAMetalLayer.h>
#import "AZDisplayGeometry.h"
#include "AZMetalProgress.h"
#include <algorithm>
#include <array>
#include <cstring>

#import <Foundation/Foundation.h>
#import <dlfcn.h>
#import <CommonCrypto/CommonDigest.h>
#import <os/proc.h>
#import <os/log.h>
#import <stdarg.h>
#import <stdio.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <exception>
#include <mutex>
#include <new>
#include <thread>
#include <vector>
#include <mach/mach.h>
#include <mach/vm_map.h>
#include <libkern/OSCacheControl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include "../../src/citra_libretro/ios_flight_recorder.h"
#include "../../src/citra_libretro/ios_benchmark.h"
#include "../../src/core/arm/dynarmic/ios_jit_cache_sizes.h"
#include "../../src/core/arm/ios_cpu_switch.h"
#include "AZControllerInput.h"
#include "AZJITMemoryPool.h"
#include "../../src/citra_libretro/ios_frame_control.h"
#include "../../src/citra_libretro/ios_game_profile.h"
#include "../../src/citra_libretro/ios_frame_health.h"
#include "../../src/citra_libretro/ios_moltenvk_bridge.h"

// File-backed last-stage recorder: no per-frame file I/O or fsync.
static NSURL *AZFlightURL(BOOL previous) {
    return [AZLogURL().URLByDeletingLastPathComponent URLByAppendingPathComponent:
        previous ? @"AzaharFlight.previous.bin" : @"AzaharFlight.bin"];
}

static NSString *AZDescribeFlight(NSURL *url) {
    int fd = open(url.fileSystemRepresentation, O_RDONLY);
    if (fd < 0) return nil;
    struct stat info = {};
    if (fstat(fd, &info) != 0 || (info.st_size != static_cast<off_t>(sizeof(AZFlight::Record)) &&
        info.st_size != static_cast<off_t>(AZFlight::StateBytesV9) &&
        info.st_size != static_cast<off_t>(AZFlight::RoutingBytesV8) &&
        info.st_size != static_cast<off_t>(AZFlight::CompositeBytesV7) &&
        info.st_size != static_cast<off_t>(AZFlight::RendererBytesV6) &&
        info.st_size != static_cast<off_t>(AZFlight::NativeBytesV5) &&
        info.st_size != static_cast<off_t>(AZFlight::GpuBytesV4) &&
        info.st_size != static_cast<off_t>(AZFlight::LegacyBytes) &&
        info.st_size != static_cast<off_t>(AZFlight::AllocationBytesV2) &&
        info.st_size != static_cast<off_t>(AZFlight::CoreBytesV3))) {
        close(fd);
        return nil;
    }
    const auto bytes = static_cast<size_t>(info.st_size);
    void *mapping = mmap(nullptr, bytes, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (mapping == MAP_FAILED) return nil;
    const auto *r = static_cast<const AZFlight::Record *>(mapping);
    using namespace AZFlight;
    NSString *result = nil;
    const auto version = Get(r, Magic);
    if (ValidRecord(version, bytes)) {
        const auto frame = Get(r, FramePhase);
        const auto j0 = Get(r, JitCore0), j1 = Get(r, JitCore1);
        const auto j2 = Get(r, JitCore2), j3 = Get(r, JitCore3);
        result = [NSString stringWithFormat:
            @"FLIGHT27 session=%llu clean=%llu completedFrames=%llu phase=%llu videos=%llu metalProducer=%llu metalWorker=%llu metalSubmit=%llu jitBudget=%llu watchdog=%llu\n"
            @"FLIGHT27 JIT core0=0x%08llx active=%llu core1=0x%08llx active=%llu core2=0x%08llx active=%llu core3=0x%08llx active=%llu",
            (unsigned long long)Get(r, Session), (unsigned long long)Get(r, Clean),
            (unsigned long long)(frame >> 8), (unsigned long long)(frame & 255),
            (unsigned long long)Get(r, VideoCount), (unsigned long long)Get(r, MetalProducer),
            (unsigned long long)Get(r, MetalWorker), (unsigned long long)Get(r, MetalSubmit),
            (unsigned long long)Get(r, JitBudget), (unsigned long long)Get(r, Watchdog),
            (unsigned long long)(j0 >> 1), (unsigned long long)(j0 & 1),
            (unsigned long long)(j1 >> 1), (unsigned long long)(j1 & 1),
            (unsigned long long)(j2 >> 1), (unsigned long long)(j2 & 1),
            (unsigned long long)(j3 >> 1), (unsigned long long)(j3 & 1)];
    }
    if (result && version >= AllocationVersion) {
        result = [result stringByAppendingFormat:@"\nFLIGHT27 allocationBytes=%llu allocationStage=%llu allocationRPCs=%llu",
            (unsigned long long)Get(r, AllocationBytes), (unsigned long long)Get(r, AllocationStage),
            (unsigned long long)Get(r, AllocationRPCs)];
    }
    if (result && version >= CoreVersion) {
        const auto failure = Get(r, GpuFailure);
        result = [result stringByAppendingFormat:
            @"\nFLIGHT27 v3 corePhase=%llu slices=%llu presentPhase=%llu schedulerProducer=%llu schedulerWorker=%llu driverProducer=%llu driverWorker=%llu gpuFailure=%llu failedTick=%llu videoReturned=%llu uiAck=%llu watchdogPhase=%llu",
            (unsigned long long)Get(r, CorePhase), (unsigned long long)Get(r, CoreSlices),
            (unsigned long long)Get(r, PresentPhase), (unsigned long long)Get(r, SchedulerProducer),
            (unsigned long long)Get(r, SchedulerWorker), (unsigned long long)Get(r, DriverProducer),
            (unsigned long long)Get(r, DriverWorker), (unsigned long long)(failure & 255),
            (unsigned long long)(failure >> 8), (unsigned long long)Get(r, VideoReturned),
            (unsigned long long)Get(r, UIAcknowledged), (unsigned long long)Get(r, WatchdogPhase)];
    }
    if (result && version >= GpuVersion) {
        const auto ready = ReadPublished(r, FailureContextReady);
        const bool valid = ready && ready == Get(r, GpuFailure);
        result = [result stringByAppendingFormat:
            @"\nFLIGHT27 v4 failureContext=%d wait=%llu worker=%llu driver=%llu metal=%llu dependencyDeadline=%llu workerDependency=%llu combined=%llu direct=%llu allocationDetail=%llu allocationStartedNs=%llu queueLockLateTick=%llu",
            (int)valid, (unsigned long long)(valid ? Get(r, FailureWait) : 0),
            (unsigned long long)(valid ? Get(r, FailureWorker) : 0),
            (unsigned long long)(valid ? Get(r, FailureDriver) : 0),
            (unsigned long long)(valid ? Get(r, FailureMetal) : 0),
            (unsigned long long)(valid ? Get(r, FailureDependencyDeadline) : 0),
            (unsigned long long)Get(r, WorkerDependencyDeadline),
            (unsigned long long)Get(r, MetalCombined), (unsigned long long)Get(r, MetalDirect),
            (unsigned long long)Get(r, AllocationDetail), (unsigned long long)Get(r, AllocationStartedNs),
            (unsigned long long)Get(r, QueueLockLate)];
    }
    if (result && version >= NativeVersion) {
        result = [result stringByAppendingFormat:
            @"\nFLIGHT27 v5 cpu=%s permissionWaitMs=%llu aotEntries=%llu aotCalls=%llu nativeTicks=%llu fallbackTicks=%llu misses=%llu stale=%llu",
            CpuName(Get(r, CpuStart)), (unsigned long long)Get(r, PermissionWaitMs),
            (unsigned long long)Get(r, AotEntries), (unsigned long long)Get(r, AotCalls),
            (unsigned long long)Get(r, AotTicks), (unsigned long long)Get(r, AotFallbackTicks),
            (unsigned long long)Get(r, AotMisses), (unsigned long long)Get(r, AotStale)];
    }
    if (result && version >= RendererVersion) {
        const auto value = [r](AZFlight::Slot slot) {
            return static_cast<unsigned long long>(AZFlight::Get(r, slot));
        };
        result = [result stringByAppendingFormat:
            @"\nFLIGHT27 v6 pressureTick=%llu pressureStage=%llu pressureStartNs=%llu pressureLastUs=%llu pressureMaxUs=%llu gpuSampleUs=%llu",
            value(AZFlight::PressureTick), value(AZFlight::PressureStage), value(AZFlight::PressureStartNs),
            value(AZFlight::PressureLastUs), value(AZFlight::PressureMaxUs), value(AZFlight::GpuSampleUs)];
        result = [result stringByAppendingFormat:
            @"\nFLIGHT27 v6 pipelineStartNs=%llu pipelineLastUs=%llu pipelineMaxUs=%llu warmReady=%llu warmTotal=%llu cacheRebuiltMask=%llu",
            value(AZFlight::PipelineStartNs), value(AZFlight::PipelineLastUs),
            value(AZFlight::PipelineMaxUs), value(AZFlight::WarmReady), value(AZFlight::WarmTotal),
            value(AZFlight::CacheRebuiltMask)];
        result = [result stringByAppendingFormat:
            @"\nFLIGHT27 v6 windowFrames=%llu windowUs=%llu scale=%llu managedPasses=%llu clearPasses=%llu blitPasses=%llu screenPasses=%llu partialFolded=%llu",
            value(AZFlight::WindowFrames), value(AZFlight::WindowUs), value(AZFlight::Scale),
            value(AZFlight::ManagedPasses), value(AZFlight::ClearPasses), value(AZFlight::BlitPasses),
            value(AZFlight::ScreenPasses), value(AZFlight::PartialFolded)];
        result = [result stringByAppendingFormat:
            @"\nFLIGHT27 v6 feedbackCopies=%llu feedbackPixels=%llu controlPixels=%llu actualPixels=%llu pipelinesBuilt=%llu pipelineWaitUs=%llu submissionWaitUs=%llu completionWaitUs=%llu",
            value(AZFlight::FeedbackCopies), value(AZFlight::FeedbackPixels), value(AZFlight::ControlPixels),
            value(AZFlight::ActualPixels), value(AZFlight::PipelinesBuilt), value(AZFlight::PipelineWaitUs),
            value(AZFlight::SubmissionWaitUs), value(AZFlight::CompletionWaitUs)];
    }
    if (result && version >= CompositeVersion) {
        const auto n = [r](AZFlight::Slot s) { return static_cast<unsigned long long>(AZFlight::Get(r, s)); };
        result = [result stringByAppendingFormat:
            @"\nFLIGHT27 v7 accelerated=%llu clockCalls=%llu directReads=%llu directWrites=%llu cacheRescues=%llu"
             "\nFLIGHT27 v7 compositeMode=%llu stage=%llu real=%llu extra=%llu dropped=%llu fallback=%llu shader=%llu"
             "\nFLIGHT27 v7 fenceUs=%llu drawUs=%llu peakUs=%llu leases=%llu",
            n(NativeAcceleration), n(NativeClock), n(NativeReads), n(NativeWrites), n(NativeRescues),
            n(CompositeMode), n(CompositeStage), n(CompositeReal), n(CompositeExtra), n(CompositeDropped),
            n(CompositeFallback), n(CompositeShader), n(CompositeWaitUs), n(CompositeDrawUs),
            n(CompositePeakUs), n(CompositeLeases)];
    }
    if (result && version >= RoutingVersion) {
        const auto n = [r](AZFlight::Slot s) { return static_cast<unsigned long long>(AZFlight::Get(r, s)); };
        result = [result stringByAppendingFormat:
            @"\nFLIGHT27 v8 gameID=%016llX requestedJIT=%llu waitEnabled=%llu lateStage=%llu lateChecks=%llu lateFrame=%llu guestJIT=%llu"
             "\nFLIGHT27 v8 bundleKind=%llu scanTargets=%llu scanKernels=%llu jitBindings=%llu interpBindings=%llu",
            n(GameTitle), n(JitRequested), n(JitWaitEnabled), n(LateJitStage), n(LateJitChecks),
            n(LateJitFrame), n(JitExecuted), n(BundleKind), n(ScanTargets), n(ScanKernels),
            n(ScanJitBindings), n(ScanInterpBindings)];
    }
    if (result && version >= StateVersion) {
        const auto n = [r](AZFlight::Slot s) { return static_cast<unsigned long long>(AZFlight::Get(r, s)); };
        result = [result stringByAppendingFormat:
            @"\nFLIGHT27 v9 stateAction=%llu stateSlot=%llu stateResult=%llu stateBytes=%llu stateFrame=%llu"
             "\nFLIGHT27 v9 stopPhase=%llu stopMs=%llu stopDelayed=%llu",
            n(StateOperation), n(StateSlot), n(StateResult), n(StateBytes), n(StateFrame),
            n(StopPhase), n(StopMs), n(StopDelayed)];
    }
    if (result && version == Version) {
        const auto n = [r](AZFlight::Slot s) { return static_cast<unsigned long long>(AZFlight::Get(r, s)); };
        result = [result stringByAppendingFormat:
            @"\nFLIGHT27 v10 debugFlags=%llu stableMs=%llu prep=%llu run=%llu entryPC=0x%08llx svc=%llu event=%016llx"
             "\nFLIGHT27 v10 stallFrame=%llu observedMs=%llu core=%llu slices=%llu run=%llu entryPC=0x%08llx svc=%llu event=%016llx"
             "\nFLIGHT27 v10 scheduler=%llx driver=%llx metal=%llx availableMiB=%llu longestRunUs=%llu logDrops=%llu",
            n(DebugFlags), n(DebugStableMs), n(DebugStep), n(RunStage), n(RunPC), n(RunService), n(RunEvent),
            n(StallFrame), n(StallMs), n(StallPhase), n(StallSlices), n(StallStage), n(StallPC),
            n(StallService), n(StallEvent), n(StallScheduler), n(StallDriver), n(StallMetal),
            n(StallAvailableMiB), n(LongestRunUs), n(LogDrops)];
    }
    munmap(mapping, bytes);
    return result;
}

NSString *AZFlightDiagnostics(void) {
    return [NSString stringWithFormat:@"\n\nCurrent flight recorder:\n%@\n\nPrevious flight recorder:\n%@",
        AZDescribeFlight(AZFlightURL(NO)) ?: @"Unavailable",
        AZDescribeFlight(AZFlightURL(YES)) ?: @"Unavailable"];
}

class AZFlightMapping {
public:
    AZFlight::Record *record = nullptr;
    ~AZFlightMapping() { if (record) munmap(record, sizeof(AZFlight::Record)); }
    bool Open(NSURL *url, std::uint64_t session) {
        if (record) munmap(record, sizeof(AZFlight::Record));
        record = nullptr;
        // Never truncate an inode that an existing reader might have mapped.
        int fd = open(url.fileSystemRepresentation, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd < 0) return false;
        void *mapping = MAP_FAILED;
        if (ftruncate(fd, sizeof(AZFlight::Record)) == 0)
            mapping = mmap(nullptr, sizeof(AZFlight::Record), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        if (mapping == MAP_FAILED) return false;
        record = static_cast<AZFlight::Record *>(mapping);
        AZFlight::Put(record, AZFlight::Session, session);
        AZFlight::Put(record, AZFlight::Magic, AZFlight::Version);
        return true;
    }
};

// CS_DEBUGGED also covers a previous connection. It cannot authorize a new script call alone.
static bool AzaharDebuggerIsEnabled() {
    using CSOps = int (*)(pid_t, unsigned int, void *, size_t);
    auto csopsFn = reinterpret_cast<CSOps>(dlsym(RTLD_DEFAULT, "csops"));
    uint32_t flags = 0;
    constexpr uint32_t kCSDebugged = 0x10000000;
    return csopsFn && csopsFn(getpid(), 0, &flags, sizeof(flags)) == 0 &&
           (flags & kCSDebugged) != 0;
}

// Query only this process. Fail closed on a missing or short kernel response.
static unsigned AZDebuggerFlags(bool active) {
    using Gate = AZJIT::Attachment;
    unsigned flags = active ? Gate::Active : 0u;
    if (!AzaharDebuggerIsEnabled()) return flags;
    flags |= Gate::Permission;
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
    struct kinfo_proc process{};
    size_t bytes = sizeof(process);
    if (sysctl(mib, 4, &process, &bytes, nullptr, 0) == 0 && bytes == sizeof(process)) {
        flags |= Gate::QueryOK;
        if (process.kp_proc.p_flag & P_TRACED) flags |= Gate::Traced;
    }
    return flags;
}

// On iOS 27, TXM requires universal.js even on iPhone 11 / A13.
__attribute__((noinline, optnone, naked))
static void *AzaharUniversalJITRegion(void *, size_t) {
    __asm__ volatile("mov x16, #1\n"
                     "brk #0xf00d\n"
                     "ret\n");
}
// Finish a universal.js batch with successful preparations before guest execution.
// Never call this on a permission observation or a pool-only launch.
__attribute__((noinline, optnone, naked))
static void AZFinishUniversalBatch() {
    __asm__ volatile("mov x16, #0\n"
                     "brk #0xf00d\n"
                     "ret\n");
}
// The frontend owns executable-memory leases for the whole app process.
static AZJIT::MemoryPool sJITMemoryPool;
static std::atomic<AZFlight::Record *> sAllocationFlight{nullptr};
static std::atomic<uint64_t> sAllocationStartedNs{0};
static std::atomic<unsigned> sAllocationDetail{0};
static std::atomic<uint64_t> sAllocationReportedNs{0};

static uint64_t AZMonotonicNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
static void AZAllocationDetail(unsigned detail) {
    sAllocationDetail.store(detail, std::memory_order_relaxed);
    AZFlight::Put(sAllocationFlight.load(std::memory_order_relaxed), AZFlight::AllocationDetail, detail);
}
// Called under the pool mutex, only after the new mapping's ownership is resolved.
static void AZAllocationResolved() {
    if (!sAllocationStartedNs.load(std::memory_order_relaxed)) return;
    AZAllocationDetail(7);
    AZFlight::Put(sAllocationFlight.load(std::memory_order_relaxed), AZFlight::AllocationStartedNs, 0);
    sAllocationStartedNs.store(0, std::memory_order_release);
}

static void AZAllocationStage(unsigned stage, size_t bytes = 0) {
    auto *record = sAllocationFlight.load(std::memory_order_relaxed);
    if (stage == 1) {
        AZFlight::Put(record, AZFlight::AllocationBytes, bytes);
        AZFlight::Put(record, AZFlight::AllocationRPCs,
                      AZFlight::Get(record, AZFlight::AllocationRPCs) + 1);
    }
    AZFlight::Put(record, AZFlight::AllocationStage, stage);
}

static void AzaharDestroyMapping(AZJIT::Mapping mapping) {
    vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(mapping.rw),
                  static_cast<vm_size_t>(mapping.capacity));
    munmap(mapping.rx, mapping.capacity);
}

struct AZPreparation {
    const std::atomic<bool>& stopping;
    const std::atomic<bool>& paused;
    bool warm;
    bool prepared = false;

    bool Connected() const {
        auto flags = AZDebuggerFlags(!stopping.load() && !paused.load());
        AZFlight::Put(sAllocationFlight.load(), AZFlight::DebugFlags, flags);
        return !warm && AZJIT::Attachment::CanRequest(flags);
    }
};

static AZJIT::Mapping AzaharCreateMapping(size_t size, AZPreparation& batch,
                                        void (^report)(NSString *)) {
    if (!size || size % 16384 || !batch.Connected()) return {};
    const auto started = AZMonotonicNs();
    AZAllocationDetail(1);
    AZFlight::Put(sAllocationFlight.load(std::memory_order_relaxed), AZFlight::AllocationStartedNs, started);
    sAllocationStartedNs.store(started, std::memory_order_release);
    if (report) report([NSString stringWithFormat:@"JIT27POOL rpc-begin bytes=%zu", size]);
    // A pause or detach may have happened while flushing the diagnostic.
    if (!batch.Connected()) {
        AZAllocationStage(6);
        if (report) report(@"JIT27POOL request cancelled before dispatch");
        return {};
    }
    AZAllocationStage(1, size);
    AZAllocationDetail(2);
    void *rx = AzaharUniversalJITRegion(nullptr, size);
    AZAllocationDetail(3);
    AZAllocationStage(2);
    if (report) report([NSString stringWithFormat:@"JIT27POOL rpc-return bytes=%zu", size]);
    const uintptr_t addr = reinterpret_cast<uintptr_t>(rx);
    if (!rx || rx == MAP_FAILED || (addr & 0x3fff) ||
        addr == 0x690000e0ULL || addr == 0xcccccccc690000e0ULL) {
        AZAllocationStage(6);
        return {};
    }
    vm_address_t rw = 0;
    vm_prot_t cur = 0, max = 0;
    AZAllocationDetail(4);
    AZAllocationStage(3);
    if (report) report(@"JIT27POOL alias-begin");
    const kern_return_t result = vm_remap(mach_task_self(), &rw, (vm_size_t)size, 0,
                                         VM_FLAGS_ANYWHERE, mach_task_self(),
                                         reinterpret_cast<vm_address_t>(rx),
                                         FALSE, &cur, &max, VM_INHERIT_NONE);
    if (result != KERN_SUCCESS) {
        if (report) report([NSString stringWithFormat:@"JIT27POOL vm_remap failed=%d", result]);
        munmap(rx, size);
        AZAllocationStage(6);
        return {};
    }
    AZAllocationDetail(5);
    AZAllocationStage(4);
    if (vm_protect(mach_task_self(), rw, (vm_size_t)size, FALSE,
                   VM_PROT_READ | VM_PROT_WRITE) != KERN_SUCCESS) {
        AzaharDestroyMapping({rx, reinterpret_cast<void*>(rw), size});
        if (report) report(@"JIT27POOL writable alias protection failed");
        AZAllocationStage(6);
        return {};
    }
    AZAllocationDetail(6);
    AZAllocationStage(5);
    batch.prepared = true;
    if (report) report(@"JIT27POOL alias-ready");
    return {rx, reinterpret_cast<void*>(rw), size};
}

static bool AzaharAcquireMapping(size_t size, AZJIT::Mapping& mapping,
                                 void (^report)(NSString *), bool shader = false) {
    bool reused = false;
    if (report) report([NSString stringWithFormat:@"JIT27POOL acquire bytes=%zu", size]);
    // Code generation can only draw from preallocated leases, even on a pool miss.
    const bool ok = sJITMemoryPool.Acquire(size, [](size_t) { return AZJIT::Mapping{}; },
                                           mapping, reused, nullptr, shader, true);
    if (report) report([NSString stringWithFormat:@"JIT27POOL %@ bytes=%zu capacity=%zu",
        ok ? (reused ? @"reuse" : @"new") : @"failed", size, mapping.capacity]);
    return ok;
}

// Reserve the worst-case initial and first mapped address spaces before
// entering retro_init. Same cache-size policy as Dynarmic itself.
static std::array<size_t, 8> AZCachePlan(NSString *mode, bool compact) {
    const std::string_view selected = mode.UTF8String ?: "fast";
    std::array<size_t, 8> sizes{};
    for (unsigned core = 0; core < 4; ++core) {
        sizes[core] = Core::IOSJitCoreCacheSize(selected, false, core, compact);
        sizes[core + 4] = Core::IOSJitCoreCacheSize(selected, true, core, compact);
    }
    std::sort(sizes.begin(), sizes.end());
    return sizes;
}

static bool AzaharPrewarmJITMappings(const std::array<size_t, 8>& sizes, AZPreparation& batch,
                                     void (^report)(NSString *)) {
    using Result = AZJIT::MemoryPool::ReserveResult;
    for (size_t first = 0; first < sizes.size();) {
        if (batch.stopping.load() || batch.paused.load()) return false;
        size_t last = first + 1;
        while (last < sizes.size() && sizes[last] == sizes[first]) ++last;
        if (report) report([NSString stringWithFormat:@"JIT27POOL prewarm count=%zu each=%zu", last-first, sizes[first]]);
        const auto result = sJITMemoryPool.Reserve(sizes[first], last-first,
            [&](size_t bytes) { return AzaharCreateMapping(bytes, batch, report); }, AzaharDestroyMapping,
            AZAllocationResolved);
        if (result == Result::AllocationFailed) {
            if (report) report(@"JIT27POOL prewarm allocation failed; using interpreter");
            return false;
        }
        if (result == Result::Capacity) {
            if (report) report(@"JIT27POOL insufficient reserve capacity; using interpreter");
            return false;
        }
        first = last;
    }
    if (report) report(@"JIT27POOL prewarm finished");
    return true;
}

static bool AzaharProbeJITMapping(void (^report)(NSString *)) {
    if (!AzaharDebuggerIsEnabled()) return false;
    if (@available(iOS 27.0, *)) {
        constexpr size_t size = 16384;
        AZJIT::Mapping mapping;
        if (!AzaharAcquireMapping(size, mapping, report)) return false;
        if (report) report(@"2b/7 RW/RX mappings ready; writing ARM64 test");
        auto *code = reinterpret_cast<uint32_t *>(mapping.rw);
        code[0] = 0xD2800540U;
        code[1] = 0xD65F03C0U;
        sys_icache_invalidate(mapping.rw, 8);
        sys_icache_invalidate(mapping.rx, 8);
        if (report) report(@"2c/7 Executing ARM64 test in RX memory");
        using JITTest = uint64_t (*)();
        const uint64_t value = reinterpret_cast<JITTest>(mapping.rx)();
        if (report) report([NSString stringWithFormat:
            @"2d/7 ARM64 RX test returned %llu (expected 42)",
            static_cast<unsigned long long>(value)]);
        code[0] = code[1] = 0;
        sys_icache_invalidate(mapping.rw, 8);
        sys_icache_invalidate(mapping.rx, 8);
        const bool ok = value == 42;
        sJITMemoryPool.Release(mapping.rx, mapping.rw, size, ok, AzaharDestroyMapping);
        return ok;
    }
    return false;
}

@class AzaharEmulator;

static __weak AzaharEmulator *sCurrentEmulator;
static unsigned long long sSessionNumber = 0;
// Dynarmic has a process-wide detached Mach exception server. Do not unload
// its executable image while that server can still be running.
static void *sPinnedCoreLibrary = nullptr;
// A failed execution test takes precedence over the passive debugger flag.
static std::atomic<bool> sJITProbeFailed{false};

@interface AzaharEmulator () {
    void *_libraryHandle;
    std::mutex _jitBridgeMutex;
    AZAudioOutput *_audioOutput;
    dispatch_queue_t _audioControlQueue;
    std::atomic<bool> _audioInterrupted;
    std::atomic<bool> _audioSessionRunning;
    uint64_t _appliedAudioRoute;
    void (*_requestJITHalt)(void);
    bool (*_jitStatus)(std::uint64_t*, std::size_t);
    std::atomic<bool> _stopping;
    std::atomic<bool> _paused;
    std::atomic<uint64_t> _audioEpoch;
    std::atomic<uint64_t> _audioRouteEpoch;
    std::atomic<bool> _pauseAcknowledged;
    std::atomic<bool> _frameQueued;
    AZInput::State _input;
    std::atomic<bool> _jitEnabled;
    NSDictionary<NSString *, NSString *> *_gameOptions;
    bool _recoveringBoot;
    NSURL *_bootMarker;
    std::atomic<bool> _guestRan;
    std::atomic<bool> _jitPending;
    Core::IOSCPU::LatePermission _latePermission;
    AZJIT::Attachment _attachment;
    bool _reuseJIT;
    std::atomic<bool> _stalePermission;
    std::atomic<bool> _watchingPermission;
    std::atomic<uint64_t> _runBeganNs;
    bool (*_promoteJIT)();
    std::atomic<unsigned> _nativeStatus;
    std::atomic<uint64_t> _completedSlices;
    std::atomic<bool> _waitingForFirstFrame;
    std::atomic<unsigned> _startupPhase;
    std::atomic<unsigned> _shutdownPhase;
    std::atomic<bool> _shutdownDelayed;
    std::atomic<uint64_t> _stopStarted;
    std::atomic<bool> _stateReady, _stateRequest;
    BOOL _stateBusy;
    AZStateAction _stateAction;
    NSUInteger _stateSlot;
    AZStateReply _stateReply;
    AZState::Key _stateKey;
    uint64_t _nextBenchmarkScene;
    bool (*_benchmark)(LibRetro::IOSBench::Counters *);
    bool (*_stateIdentity)(uint64_t *, uint64_t *);
    decltype(&retro_serialize_size) _stateSize;
    decltype(&retro_serialize) _stateCopy;
    decltype(&retro_unserialize) _stateLoad;
    std::atomic<bool> _startupMonitoring;
    std::atomic<bool> _gameplayMonitoring;
    std::atomic<unsigned> _gameplayPhase;
    std::atomic<uint64_t> _returnedFrames;
    std::atomic<uint64_t> _videoCallbacks;
    decltype(&azahar_ios_vk_present_stage) _vkPresentStage;
    decltype(&azahar_ios_vk_shader_status) _vkShaderStatus;
    decltype(&azahar_ios_vk_gpu_status) _vkGPUStatus;
    std::atomic<bool> _gpuFailureReported;
    decltype(&azahar_ios_vk_set_presentation_suspended) _vkSuspendPresentation;
    NSObject *_playSession;
    BOOL _receivedFirstVideo;
    std::atomic<uint64_t> _deliveredImages;
    FILE *_diagnosticsFile;
    AZFlightMapping _flight;
    void (*_flightCoreRegister)(AZFlight::Record *);
    void (*_flightJitRegister)(AZFlight::Record *);
    void (*_flightMetalRegister)(AZFlight::Record *);
    NSString *_systemDirectory;
    NSString *_saveDirectory;
    NSString *_lastMessage;
    BOOL _coreEnded;
    NSString *_coreError;
    BOOL _sharedMetalQueue;
    std::atomic<unsigned> _uiProbeAge;

    // Experimental libretro Vulkan/MoltenVK bridge, deliberately optional.
    struct retro_hw_render_callback _vkRenderCallback;
    const void *_vkNegotiation;
    void *_vkInterface;
    bool _vkRequested;
    unsigned _readbackFailures;
    unsigned _readbackAttempts;
    double _readbackMilliseconds;
    decltype(&azahar_ios_vk_start) _vkStart;
    decltype(&azahar_ios_vk_get_interface) _vkGetInterface;
    decltype(&azahar_ios_vk_readback) _vkReadback;
    decltype(&azahar_ios_vk_readback_frame) _vkReadbackFrame;
    unsigned _readbackPending;
    decltype(&azahar_ios_vk_set_metal_layer) _vkSetMetalLayer;
    decltype(&azahar_ios_vk_set_async_present) _vkSetAsyncPresent;
    decltype(&azahar_ios_vk_native_mode) _vkNativeMode;
    decltype(&azahar_ios_vk_set_split_present) _vkSetSplitPresent;
    decltype(&azahar_ios_vk_separate_present_queue) _vkSeparatePresentQueue;
    decltype(&azahar_ios_vk_present_frame) _vkPresentFrame;
    decltype(&azahar_ios_vk_present_extent) _vkPresentExtent;
    decltype(&azahar_ios_vk_presented_count) _vkPresentedCount;
    decltype(&azahar_ios_vk_take_present_stats) _vkTakePresentStats;
    unsigned _lastSurfaceWidth, _lastSurfaceHeight;
    CGSize _lastRequestedSurface;
    bool _metalActive;
    unsigned _metalAttempts, _metalSubmitted, _metalWidth, _metalHeight;
    std::atomic<unsigned> _metalObserved;
    unsigned _metalQueuedWidth, _metalQueuedHeight;
    AZMetalProgress _metalProgress;
    CGSize _metalDisplaySize;
    BOOL _displayLandscape;
    NSDictionary *_displayOptions;
    uint64_t _displayRevision;
    // Worker-owned presentation cache; main thread only publishes geometry inputs.
    uint64_t _cachedDisplayRevision;
    unsigned _cachedFrameWidth, _cachedFrameHeight, _cachedRectCount;
    float _cachedPresentRects[16];
    decltype(&azahar_ios_vk_readback_failed) _vkReadbackFailed;
    decltype(&azahar_ios_vk_drain_readback) _vkDrainReadback;
    decltype(&azahar_ios_vk_shutdown) _vkShutdown;
    decltype(&azahar_ios_vk_game_loaded) _vkGameLoaded;

    decltype(&retro_set_environment) _setEnvironment;
    decltype(&retro_set_video_refresh) _setVideoRefresh;
    decltype(&retro_set_audio_sample) _setAudioSample;
    decltype(&retro_set_audio_sample_batch) _setAudioBatch;
    decltype(&retro_set_input_poll) _setInputPoll;
    decltype(&retro_set_input_state) _setInputState;
    decltype(&retro_init) _initCore;
    decltype(&retro_deinit) _deinitCore;
    decltype(&retro_load_game) _loadGame;
    decltype(&retro_unload_game) _unloadGame;
    decltype(&retro_run) _runFrame;
    decltype(&retro_get_system_av_info) _getAVInfo;
}
- (BOOL)handleEnvironment:(unsigned)command data:(void *)data;
- (void)receiveVideo:(const void *)data width:(unsigned)width
               height:(unsigned)height pitch:(size_t)pitch;
- (void)pollInput;
- (void)receiveAudio:(const int16_t *)data frames:(size_t)frames;
- (int16_t)inputStateForDevice:(unsigned)device index:(unsigned)index identifier:(unsigned)identifier;
- (void)runGameAtURL:(NSURL *)url;
- (BOOL)startVulkanRenderer;
- (void)runLoadedGame;
- (void)recordGPUStatus;
- (void)sampleGPUStatusLoggingHealthy:(BOOL)logHealthy;
- (void)setGameplayPhase:(unsigned)phase;
- (void)recordJITStatus;
- (void)replaceAudioWithSampleRate:(double)rate;
- (void)updateAudioForSampleRate:(double)rate epoch:(uint64_t)epoch retries:(unsigned)retries;
- (void)reportJITStage:(NSString *)message;
- (void)writeDiagnostic:(NSString *)message;
- (BOOL)shouldStopAfterSlices:(uint64_t)slices;
- (void)requestJITHalt;
- (void)scheduleStartupCheck:(NSObject *)session previousPhase:(unsigned)previousPhase;
- (void)scheduleShutdownCheck:(NSObject *)session elapsed:(unsigned)elapsed;
- (void)reportDelayedAllocation:(NSObject *)session;
@end

static bool AzaharCorePoolAcquire(size_t size, void **rx, void **rw) {
    if (!rx || !rw) return false;
    *rx = *rw = nullptr;
    AZJIT::Mapping mapping;
    AzaharEmulator *host = sCurrentEmulator;
    const bool shader = (size & AZJIT::MemoryPool::ShaderRequest) != 0;
    size &= ~AZJIT::MemoryPool::ShaderRequest;
    if (!host || !AzaharAcquireMapping(size, mapping, ^(NSString *message) {
        [host writeDiagnostic:message];
    }, shader)) return false;
    *rx = mapping.rx;
    *rw = mapping.rw;
    return true;
}

static void AzaharCorePoolRelease(void *rx, void *rw, size_t size) {
    const bool ok = sJITMemoryPool.Release(rx, rw, size, true, AzaharDestroyMapping);
    [sCurrentEmulator writeDiagnostic:[NSString stringWithFormat:
        @"JIT27POOL release bytes=%zu accepted=%d idleBytes=%zu",
        size, (int)ok, sJITMemoryPool.IdleBytes()]];
}

static bool AzaharEnvironment(unsigned command, void *data) {
    AzaharEmulator *host = sCurrentEmulator;
    return host ? [host handleEnvironment:command data:data] : false;
}

static bool AzaharShouldStop(uint64_t slices) {
    AzaharEmulator *host = sCurrentEmulator;
    return !host || [host shouldStopAfterSlices:slices];
}

static void AzaharVideo(const void *data, unsigned width, unsigned height, size_t pitch) {
    AzaharEmulator *host = sCurrentEmulator;
    if (host) {
        [host receiveVideo:data width:width height:height pitch:pitch];
    }
}

static void AzaharAudioSample(int16_t left, int16_t right) {
    const int16_t stereo[] = {left, right};
    [sCurrentEmulator receiveAudio:stereo frames:1];
}

static size_t AzaharAudioBatch(const int16_t *data, size_t frames) {
    [sCurrentEmulator receiveAudio:data frames:frames];
    // Never stall the guest when the device falls behind.
    return frames;
}

static void AzaharInputPoll(void) {
    [sCurrentEmulator pollInput];
}

static int16_t AzaharInputState(unsigned port, unsigned device, unsigned index, unsigned id) {
    AzaharEmulator *host = sCurrentEmulator;
    return port == 0 && host ? [host inputStateForDevice:device index:index identifier:id] : 0;
}

static void AzaharLog(enum retro_log_level level, const char *format, ...) {
    // A redirected stderr pipe can block indefinitely in a container. Keep
    // actionable diagnostics and route errors to the system log without stdio.
    if (!format || level < RETRO_LOG_INFO) return;
    char line[4096];
    va_list args;
    va_start(args, format);
    const int length = vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (length <= 0) return;
    if (level == RETRO_LOG_ERROR) os_log_error(OS_LOG_DEFAULT, "%{private}s", line);
    const char *selected = std::strstr(line, "[rb-perf]");
    if (!selected) selected = std::strstr(line, "Experimental FP16 TEV RGB arithmetic:");
    if (!selected) selected = std::strstr(line, "Negotiated dynamic states:");
    if (!selected) selected = std::strstr(line, "Frame-end asynchronous dispatch:");
    if (!selected) return;
    @autoreleasepool {
        AzaharEmulator *host = sCurrentEmulator;
        if (!host) return;
        NSString *message = [NSString stringWithUTF8String:selected];
        if (message) [host writeDiagnostic:
            [message stringByTrimmingCharactersInSet:NSCharacterSet.newlineCharacterSet]];
    }
}

@implementation AzaharEmulator

+ (BOOL)hasActiveSession {
    @synchronized (AzaharEmulator.class) { return sCurrentEmulator != nil; }
}

+ (BOOL)shutdownDelayed {
    @synchronized (AzaharEmulator.class) {
        AzaharEmulator *host = sCurrentEmulator;
        return host && host->_stopping.load() && host->_shutdownDelayed.load();
    }
}

+ (NSString *)sessionJITStatus {
    AzaharEmulator *host = sCurrentEmulator;
    if (host) {
        if (host->_stopping.load()) return host->_shutdownDelayed.load() ? @"Reopen app" : @"Closing…";
        switch (host->_nativeStatus.load()) {
            case 1: return @"ARM64 library verified";
            case 2: return @"Native ARM64 code ran";
            case 3: return @"Native code unavailable. Using FastInterp.";
            default: break;
        }
        if (host->_guestRan.load()) return @"JIT is active";
        if (host->_watchingPermission.load()) {
            if (host->_stalePermission.load())
                return @"FastInterp · reconnect StikDebug";
            return @"FastInterp · checking for StikDebug";
        }
        return host->_jitPending.load() ? @"Checking JIT…" : @"JIT is inactive";
    }
    if (AzaharDebuggerIsEnabled()) {
        if (sJITProbeFailed.load()) return @"JIT unavailable";
        if (AZJIT::Attachment::CanRequest(AZDebuggerFlags(true))) return @"Debugger attached";
        return @"JIT check at launch";
    }
    sJITProbeFailed.store(false);
    return @"JIT is inactive";
}

- (NSDictionary<NSString *, NSString *> *)launchOptions { @synchronized (self) { return _gameOptions; } }

- (BOOL)jitActive { return _jitEnabled; }
- (void)setDisplaySize:(CGSize)size landscape:(BOOL)landscape options:(NSDictionary *)options {
    @synchronized (self) {
        if (CGSizeEqualToSize(_metalDisplaySize, size) && _displayLandscape == landscape &&
            (_displayOptions == options || [_displayOptions isEqual:options])) return;
        _metalDisplaySize = size;
        _displayLandscape = landscape;
        _displayOptions = [options copy];
        ++_displayRevision;
    }
}

// Persist each stage before risky JIT debugger operations, because a stalled
// breakpoint may stop every process thread before a UI message can repaint.
- (void)writeDiagnostic:(NSString *)message {
    os_log_info(OS_LOG_DEFAULT, "Azahar JIT27 %{private}@", message);
    @synchronized (self) {
        if (_diagnosticsFile) {
            fprintf(_diagnosticsFile, "%.3f %s\n", NSDate.date.timeIntervalSince1970,
                    message.UTF8String);
            fflush(_diagnosticsFile);
        }
    }
}

- (void)recordFrontendEvent:(NSString *)event {
    [self writeDiagnostic:[NSString stringWithFormat:@"%@; frames=%llu video=%llu phase=%u paused=%d",
        event, (unsigned long long)_returnedFrames.load(), (unsigned long long)_videoCallbacks.load(),
        _gameplayPhase.load(), (int)_paused.load()]];
}

- (void)reportJITStage:(NSString *)message {
    BOOL changed = NO;
    if (([message containsString:@"JIT27TRACE step 1/512"] ||
         [message containsString:@"JIT27TRACE first full Dynarmic::Run"] ||
         [message containsString:@"JIT27TRACE turbo first full Run"]) &&
        [message hasSuffix:@"returned"]) {
        changed = !_guestRan.exchange(true);
        AZFlight::Put(_flight.record, AZFlight::JitExecuted, 1);
        if (AZFlight::Get(_flight.record, AZFlight::LateJitStage) == 4)
            AZFlight::Put(_flight.record, AZFlight::LateJitStage, 5);
        _jitPending.store(false);
    } else if ([message containsString:@"using interpreter"] ||
               [message containsString:@"Starting FastInterp"]) {
        changed = _jitPending.exchange(false);
    }
    if (changed) dispatch_async(dispatch_get_main_queue(), ^{
        [NSNotificationCenter.defaultCenter postNotificationName:@"AzaharSessionStatusChanged" object:nil];
    });
    [self writeDiagnostic:message];
    // Preserve the trace without queuing hundreds of startup label updates.
    if (!changed && [message hasPrefix:@"JIT27TRACE "] &&
        ![message containsString:@"watchdog"]) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        [self.delegate azaharEmulatorDidChangeJITStatus:message];
    });
}

- (instancetype)init {
    self = [super init];
    if (!self) return nil;

    _requestJITHalt = nullptr;
    _jitStatus = nullptr;
    _vkPresentStage = nullptr;
    _vkShaderStatus = nullptr;
    _vkGPUStatus = nullptr;
    _gpuFailureReported.store(false);
    _vkSuspendPresentation = nullptr;
    _startupPhase.store(0);
    _shutdownPhase.store(0);
    _shutdownDelayed.store(false);
    _startupMonitoring.store(false);
    _gameplayMonitoring.store(false);
    _gameplayPhase.store(0);
    _returnedFrames.store(0);
    _videoCallbacks.store(0);
    _audioRouteEpoch.store(0);
    _audioControlQueue = dispatch_queue_create("org.azahar.audio-control", DISPATCH_QUEUE_SERIAL);
    _audioInterrupted.store(false);
    _audioSessionRunning.store(false);
    _appliedAudioRoute = UINT64_MAX;
    _pauseAcknowledged.store(false);
    _vkRenderCallback = {};
    _vkNegotiation = nullptr;
    _vkInterface = nullptr;
    _vkRequested = false;
    _readbackFailures = 0;
    _vkStart = nullptr;
    _vkNativeMode = nullptr;
    _vkGetInterface = nullptr;
    _vkReadback = nullptr;
    _vkReadbackFrame = nullptr;
    _vkReadbackFailed = nullptr;
    _vkDrainReadback = nullptr;
    _vkShutdown = nullptr;
    _vkGameLoaded = nullptr;
    _stopping.store(false);
    _paused.store(false);
    _audioEpoch.store(0);
    _frameQueued.store(false);
    _input.Enable(false);

    NSFileManager *fm = NSFileManager.defaultManager;
    NSString *support = NSSearchPathForDirectoriesInDomains(
        NSApplicationSupportDirectory, NSUserDomainMask, YES).firstObject;
    NSString *documents = NSSearchPathForDirectoriesInDomains(
        NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    _systemDirectory = [support stringByAppendingPathComponent:@"AzaharSystem"];
    _saveDirectory = [documents stringByAppendingPathComponent:@"Saves"];
    [fm createDirectoryAtPath:_systemDirectory
 withIntermediateDirectories:YES attributes:nil error:NULL];
    [fm createDirectoryAtPath:_saveDirectory
 withIntermediateDirectories:YES attributes:nil error:NULL];
    return self;
}

- (BOOL)loadLibrary:(NSError **)error {
    NSString *frameworks = NSBundle.mainBundle.privateFrameworksPath;
    NSString *path = [frameworks stringByAppendingPathComponent:@"azahar_libretro.dylib"];
    _libraryHandle = sPinnedCoreLibrary ?: dlopen(path.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL);

    if (!_libraryHandle) {
        NSString *detail = [NSString stringWithUTF8String:dlerror() ?: "Unknown dlopen error"];
        if (error) *error = [NSError errorWithDomain:@"AzaharIOS" code:1
            userInfo:@{NSLocalizedDescriptionKey: detail}];
        return NO;
    }

#define LOAD_SYMBOL(variable, name) \
    variable = reinterpret_cast<decltype(variable)>(dlsym(_libraryHandle, #name)); \
    if (!variable) { \
        if (error) *error = [NSError errorWithDomain:@"AzaharIOS" code:2 \
            userInfo:@{NSLocalizedDescriptionKey: @"Missing libretro symbol: " @#name}]; \
        if (_libraryHandle != sPinnedCoreLibrary) dlclose(_libraryHandle); \
        _libraryHandle = nullptr; \
        return NO; \
    }

    LOAD_SYMBOL(_setEnvironment, retro_set_environment);
    LOAD_SYMBOL(_setVideoRefresh, retro_set_video_refresh);
    LOAD_SYMBOL(_setAudioSample, retro_set_audio_sample);
    LOAD_SYMBOL(_setAudioBatch, retro_set_audio_sample_batch);
    LOAD_SYMBOL(_setInputPoll, retro_set_input_poll);
    LOAD_SYMBOL(_setInputState, retro_set_input_state);
    LOAD_SYMBOL(_initCore, retro_init);
    LOAD_SYMBOL(_deinitCore, retro_deinit);
    LOAD_SYMBOL(_loadGame, retro_load_game);
    LOAD_SYMBOL(_unloadGame, retro_unload_game);
    LOAD_SYMBOL(_runFrame, retro_run);
    LOAD_SYMBOL(_benchmark, azahar_ios_benchmark);
    LOAD_SYMBOL(_stateIdentity, azahar_ios_state_identity);
    LOAD_SYMBOL(_stateSize, retro_serialize_size);
    LOAD_SYMBOL(_stateCopy, retro_serialize);
    LOAD_SYMBOL(_stateLoad, retro_unserialize);
    LOAD_SYMBOL(_getAVInfo, retro_get_system_av_info);
#undef LOAD_SYMBOL
    sPinnedCoreLibrary = _libraryHandle;
    return YES;
}

// Only the session worker touches the marker until it has been joined.
// A process exit leaves the last completed write. A clean stop clears it.
- (void)markBoot:(NSString *)stage {
    if (_bootMarker && ![stage writeToURL:_bootMarker atomically:YES
                                 encoding:NSUTF8StringEncoding error:NULL])
        [self writeDiagnostic:@"BOOT27 could not persist stage"];
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    const bool measured = task_info(mach_task_self(), TASK_VM_INFO,
        reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS;
    const auto available = os_proc_available_memory();
    [self writeDiagnostic:[NSString stringWithFormat:
        @"BOOT27 stage=%@ recovery=%d footprintMiB=%lld availableMiB=%lld",
        stage, (int)_recoveringBoot,
        measured ? (long long)(info.phys_footprint >> 20) : -1LL,
        available ? (long long)(available >> 20) : -1LL]];
}

- (void)finishBoot {
    if (!_bootMarker) return;
    [NSFileManager.defaultManager removeItemAtURL:_bootMarker error:NULL];
    _bootMarker = nil;
}

// Run on the game worker. A tiny cartridge-header probe avoids asking for
// debugger access on native launches. The loader independently checks the
// actual parsed title and the patched executable against the compiled library.
- (void)selectBundledCPU:(NSURL *)url {
    if (![self.launchOptions[@"AzaharAOT"] isEqual:@"on"]) return;
    NSString *folder = NSBundle.mainBundle.privateFrameworksPath;
    NSString *library = [folder stringByAppendingPathComponent:@"AZNative.dylib"];
    if (!folder.length) return;
    NSString *index = [NSBundle.mainBundle.bundlePath stringByAppendingPathComponent:@"AZNative.txt"];
    NSString *expected = [NSString stringWithContentsOfFile:index encoding:NSUTF8StringEncoding error:NULL];

    FILE *rom = fopen(url.fileSystemRepresentation, "rb");
    if (!rom) return;
    uint8_t header[512]{};
    bool ok = fread(header, 1, sizeof(header), rom) == sizeof(header);
    if (ok && !memcmp(header + 0x100, "NCSD", 4)) {
        uint32_t offset = 0;
        memcpy(&offset, header + 0x120, sizeof(offset));
        ok = offset && fseeko(rom, (off_t)offset * 512, SEEK_SET) == 0 &&
             fread(header, 1, sizeof(header), rom) == sizeof(header);
    }
    fclose(rom);
    if (!ok || memcmp(header + 0x100, "NCCH", 4)) return;
    uint64_t title = 0;
    memcpy(&title, header + 0x118, sizeof(title));
    if (!title) return;
    NSString *gameID = [NSString stringWithFormat:@"%016llX", (unsigned long long)title];
    NSString *named = [folder stringByAppendingPathComponent:
        [NSString stringWithFormat:@"AZNative-%@.dylib", gameID]];
    const bool indexed = [NSFileManager.defaultManager fileExistsAtPath:named];
    if (!indexed && (![expected isEqual:gameID] ||
        ![NSFileManager.defaultManager fileExistsAtPath:library])) return;
    AZFlight::Put(_flight.record, AZFlight::BundleKind, indexed ? 2 : 1);
    AZFlight::Put(_flight.record, AZFlight::GameTitle, title);
    NSMutableDictionary *options = [self.launchOptions mutableCopy];
    options[@"AzaharExperimentalJIT"] = @"off";
    options[@"AzaharShaderJIT"] = @"off";
    options[@"AzaharJITPreset"] = @"off";
    options[@"AzaharAOTSelected"] = @"on";
    options[@"AzaharAOTTitle"] = gameID;
    options[@"AzaharAOTIndexed"] = indexed ? @"on" : @"off";
    @synchronized (self) { _gameOptions = [options copy]; }
    self.experimentalJITEnabled = NO;
    _jitPending.store(false);
    [self writeDiagnostic:[NSString stringWithFormat:
        @"AOT27 selected=%@ indexed=%d cpu=native precedence=bundle checking executable", gameID, indexed]];
}

- (void)prepareBoot:(NSURL *)url {
    // Match the game's preference key without using untrusted paths as filenames.
    NSData *key = [url.lastPathComponent dataUsingEncoding:NSUTF8StringEncoding];
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(key.bytes, (CC_LONG)key.length, digest);
    NSMutableString *name = [NSMutableString stringWithString:@"boot-"];
    for (unsigned char byte : digest) [name appendFormat:@"%02x", (unsigned)byte];
    _bootMarker = [NSURL fileURLWithPath:[_systemDirectory stringByAppendingPathComponent:name]];
    NSDictionary *options = self.launchOptions;
    if (![options[@"AzaharCompactStartup"] isEqual:@"on"]) {
        [self finishBoot];
    } else {
        NSString *prior = [NSString stringWithContentsOfURL:_bootMarker
                                                   encoding:NSUTF8StringEncoding error:NULL];
        NSDictionary *retry = AZRecoveryOptions(options, prior);
        if (retry != options) {
            _recoveringBoot = true;
            @synchronized (self) { _gameOptions = retry; }
            self.experimentalJITEnabled = [retry[@"AzaharExperimentalJIT"] isEqual:@"on"];
            _jitPending.store(self.experimentalJITEnabled);
            [self reportJITStage:[NSString stringWithFormat:
                @"BOOT27 Previous launch interrupted at %@. Using lighter settings for this session.", prior]];
        }
    }
    [self markBoot:@"opening"];
}

- (BOOL)startGameAtURL:(NSURL *)url error:(NSError **)error {
    return [self startGameAtURL:url options:AZLaunchOptions(url) error:error];
}

- (BOOL)startGameAtURL:(NSURL *)url options:(NSDictionary<NSString *, NSString *> *)options error:(NSError **)error {
    unsigned long long sessionNumber;
    @synchronized (AzaharEmulator.class) {
        if (sCurrentEmulator || sAllocationStartedNs.load(std::memory_order_acquire)) {
            if (error) *error = [NSError errorWithDomain:@"AzaharIOS" code:3
                userInfo:@{NSLocalizedDescriptionKey: @"The previous game is still running or stopping."}];
            return NO;
        }
        _stopping.store(false);
        _shutdownPhase.store(0);
        _stopStarted.store(0);
        _stateReady.store(false);
        _stateRequest.store(false);
        _shutdownDelayed.store(false);
        _gpuFailureReported.store(false);
        _paused.store(false);
        _audioEpoch.store(0);
        _audioInterrupted.store(false);
        _frameQueued.store(false);
        _input.Enable(false);
        _guestRan.store(false);
        _latePermission = {};
        _runBeganNs.store(0);
        _attachment = {};
        _reuseJIT = false;
        _stalePermission.store(false);
        _watchingPermission.store(false);
        _promoteJIT = nullptr;
        _nativeStatus.store(0);
        @synchronized (self) { _gameOptions = [options copy]; }
        _recoveringBoot = false;
        self.experimentalJITEnabled = [options[@"AzaharExperimentalJIT"] isEqual:@"on"];
        _jitPending.store(self.experimentalJITEnabled);
        _vkRenderCallback = {};
        _vkNegotiation = nullptr;
        _vkInterface = nullptr;
        _vkRequested = false;
        _metalActive = false;
        _metalAttempts = _metalSubmitted = _metalWidth = _metalHeight = 0;
        _metalObserved.store(0);
        _metalQueuedWidth = _metalQueuedHeight = 0;
        _uiProbeAge.store(0);
        _metalProgress.Reset();
        _lastSurfaceWidth = _lastSurfaceHeight = 0;
        _lastRequestedSurface = CGSizeZero;
        _cachedDisplayRevision = UINT64_MAX;
        _cachedFrameWidth = _cachedFrameHeight = _cachedRectCount = 0;
        _readbackFailures = 0;
        _playSession = [NSObject new];
        _completedSlices.store(0);
        _waitingForFirstFrame.store(false);
        _startupPhase.store(1);
        _startupMonitoring.store(true);
        _receivedFirstVideo = NO;
        _deliveredImages.store(0, std::memory_order_relaxed);
        @synchronized (self) { _lastMessage = nil; }
        _jitEnabled = NO;
        NSString *path = [[_saveDirectory stringByDeletingLastPathComponent]
            stringByAppendingPathComponent:@"AzaharJITDiagnostics.txt"];
        // Preserve the previous diagnostic session so another run cannot
        // destroy the only evidence of a JIT stall.
        NSString *previousPath = [[path stringByDeletingPathExtension]
            stringByAppendingString:@".previous.txt"];
        NSFileManager *fm = NSFileManager.defaultManager;
        if ([fm fileExistsAtPath:path]) {
            [fm removeItemAtPath:previousPath error:NULL];
            [fm moveItemAtPath:path toPath:previousPath error:NULL];
        }
        _diagnosticsFile = fopen(path.fileSystemRepresentation, "w");
        if (!_diagnosticsFile) NSLog(@"Could not open AzaharJITDiagnostics.txt");
        sCurrentEmulator = self;
        sessionNumber = ++sSessionNumber;
        NSURL *currentFlight = AZFlightURL(NO), *previousFlight = AZFlightURL(YES);
        if ([fm fileExistsAtPath:currentFlight.path]) {
            [fm removeItemAtURL:previousFlight error:NULL];
            [fm moveItemAtURL:currentFlight toURL:previousFlight error:NULL];
        }
        _flight.Open(currentFlight, sessionNumber);
        _flightCoreRegister = _flightJitRegister = _flightMetalRegister = nullptr;
    }

    [self scheduleStartupCheck:_playSession previousPhase:0];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        // A dedicated native thread owns the libretro session. Its thread-local
        // JIT/Vulkan session state must be destroyed before a new session.
        std::thread worker;
        try {
            worker = std::thread([self, url, sessionNumber] {
                @autoreleasepool {
                    AZFlight::Put(_flight.record, AZFlight::JitRequested, self.experimentalJITEnabled);
                    AZFlight::Put(_flight.record, AZFlight::JitWaitEnabled, [self.launchOptions[@"AzaharWaitForJIT"] isEqual:@"on"]);
                    [self prepareBoot:url];
                    [self selectBundledCPU:url];
                    [self writeDiagnostic:[NSString stringWithFormat:
                        @"LIFECYCLE session %llu launch options=%@", sessionNumber, self.launchOptions]];
                    [self writeDiagnostic:[NSString stringWithFormat:
                        @"BUILD27 version=%@ build=%@ renderer_log_export=1",
                        [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"] ?: @"unknown",
                        [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleVersion"] ?: @"unknown"]];
                    [self writeDiagnostic:@"LIFECYCLE opening core library"];
                    [self reportJITStage:@"Opening core library…"];
                    NSError *loadError = nil;
                    if ([self loadLibrary:&loadError]) {
                        _startupPhase.store(2);
                        [self writeDiagnostic:@"LIFECYCLE core library opened"];
                        _flightCoreRegister = reinterpret_cast<decltype(_flightCoreRegister)>(dlsym(_libraryHandle, "azahar_ios_core_set_flight"));
                        _flightJitRegister = reinterpret_cast<decltype(_flightJitRegister)>(dlsym(_libraryHandle, "azahar_ios_jit_set_flight"));
                        _flightMetalRegister = reinterpret_cast<decltype(_flightMetalRegister)>(dlsym(_libraryHandle, "azahar_ios_vk_set_flight"));
                        sAllocationFlight.store(_flight.record, std::memory_order_relaxed);
                        if (_flightCoreRegister) _flightCoreRegister(_flight.record);
                        if (_flightJitRegister) _flightJitRegister(_flight.record);
                        if (_flightMetalRegister) _flightMetalRegister(_flight.record);
                        [self writeDiagnostic:[NSString stringWithFormat:@"FLIGHT27 enabled=%d jit=%d metal=%d core=%d version=10", _flight.record != nullptr, _flightJitRegister != nullptr, _flightMetalRegister != nullptr, _flightCoreRegister != nullptr]];
                        [self runGameAtURL:url];
                    } else if (!_stopping.load()) {
                        NSString *message = loadError.localizedDescription ?: @"Unable to load core.";
                        dispatch_async(dispatch_get_main_queue(), ^{
                            if (!self->_stopping.load()) [self.delegate azaharEmulatorDidFail:message];
                        });
                    }
                    _startupMonitoring.store(false);
                    [self writeDiagnostic:@"LIFECYCLE native worker exiting"];
                }
            });
        } catch (const std::exception& ex) {
            _startupMonitoring.store(false);
            NSString *message = [NSString stringWithFormat:@"Unable to create emulation thread: %s", ex.what()];
            [self writeDiagnostic:message];
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!self->_stopping.load()) [self.delegate azaharEmulatorDidFail:message];
            });
        }
        if (worker.joinable()) worker.join();
        [self finishBoot];
        sAllocationFlight.store(nullptr, std::memory_order_relaxed);
        if (_flightCoreRegister) _flightCoreRegister(nullptr);
        if (_flightJitRegister) _flightJitRegister(nullptr);
        if (_flightMetalRegister) _flightMetalRegister(nullptr);
        _flightCoreRegister = _flightJitRegister = _flightMetalRegister = nullptr;
        _shutdownPhase.store(6);
        AZFlight::Put(_flight.record, AZFlight::StopPhase, 6);
        [self writeDiagnostic:@"LIFECYCLE native worker joined; releasing audio and core library"];
        dispatch_sync(_audioControlQueue, ^{ [self replaceAudioWithSampleRate:0]; });
        _shutdownPhase.store(7);
        AZFlight::Put(_flight.record, AZFlight::StopPhase, 7);
        {
            // No stop callback may outlive the dynamic library containing it.
            std::lock_guard<std::mutex> lock(_jitBridgeMutex);
            _requestJITHalt = nullptr;
            _jitStatus = nullptr;
            _vkPresentStage = nullptr;
            _vkShaderStatus = nullptr;
            _vkGPUStatus = nullptr;
            _vkSuspendPresentation = nullptr;
            if (_libraryHandle) {
                // retro_deinit has completed and the native worker has joined.
                // Keep the image resident for the Mach exception server; no live
                // game, JIT object, GPU device or session callback is retained.
                _libraryHandle = nullptr;
                [self writeDiagnostic:@"LIFECYCLE core session released; library pinned for JIT server"];
            }
        }
        _shutdownPhase.store(8);
        AZFlight::Put(_flight.record, AZFlight::StopPhase, 8);
        if (const auto began = _stopStarted.load()) {
            const auto ms = (AZFlight::ClockNs() - began) / 1000000;
            AZFlight::Put(_flight.record, AZFlight::StopMs, ms);
            [self writeDiagnostic:[NSString stringWithFormat:@"STOP27 complete elapsedMs=%llu", (unsigned long long)ms]];
        }
        AZFlight::Put(_flight.record, AZFlight::Clean, 1);
        [self writeDiagnostic:@"LIFECYCLE session teardown finished; library launch may resume"];
        @synchronized (self) {
            if (_diagnosticsFile) fclose(_diagnosticsFile);
            _diagnosticsFile = nullptr;
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            @synchronized (AzaharEmulator.class) {
                if (sCurrentEmulator == self) sCurrentEmulator = nil;
            }
            [NSNotificationCenter.defaultCenter postNotificationName:@"AzaharSessionStatusChanged" object:nil];
            id<AzaharEmulatorDelegate> delegate = self.delegate;
            if ([delegate respondsToSelector:@selector(azaharEmulatorDidFinish:)])
                [delegate azaharEmulatorDidFinish:self];
        });
    });
    return YES;
}

- (void)reportDelayedAllocation:(NSObject *)session {
    const auto started = sAllocationStartedNs.load(std::memory_order_acquire);
    if (!started || AZMonotonicNs() - started < 12'000'000'000ULL ||
        sAllocationReportedNs.load(std::memory_order_relaxed) == started) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        @synchronized (AzaharEmulator.class) {
            if (sCurrentEmulator != self || self->_playSession != session ||
                sAllocationStartedNs.load(std::memory_order_acquire) != started) return;
            if (sAllocationReportedNs.exchange(started) == started) return;
        }
        NSString *message = [NSString stringWithFormat:
            @"JIT allocation has not resolved (stage %u). If it does not resume, check the debugger and reopen AzaharFE. Do not start another game.",
            sAllocationDetail.load(std::memory_order_relaxed)];
        [self.delegate azaharEmulatorDidChangeJITStatus:message];
    });
}

- (void)scheduleShutdownCheck:(NSObject *)session elapsed:(unsigned)elapsed {
    __weak AzaharEmulator *weakHost = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC),
                   dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        AzaharEmulator *host = weakHost;
        if (!host || !host->_stopping.load() || host->_shutdownPhase.load() >= 8) return;
        @synchronized (AzaharEmulator.class) {
            if (sCurrentEmulator != host || host->_playSession != session) return;
        }
        const unsigned phase = host->_shutdownPhase.load();
        const auto began = host->_stopStarted.load();
        if (began) AZFlight::Put(host->_flight.record, AZFlight::StopMs, (AZFlight::ClockNs() - began) / 1000000);
        // Report a terminal driver stall even when a diagnostic callback itself blocks.
        if (elapsed >= 5 && !host->_shutdownDelayed.exchange(true)) {
            AZFlight::Put(host->_flight.record, AZFlight::StopDelayed, 1);
            dispatch_async(dispatch_get_main_queue(), ^{
                [NSNotificationCenter.defaultCenter postNotificationName:@"AzaharSessionStatusChanged" object:nil];
            });
        }
        [host reportDelayedAllocation:session];
        unsigned metalStage = 0;
        {
            std::unique_lock<std::mutex> lock(host->_jitBridgeMutex, std::try_to_lock);
            if (lock.owns_lock() && host->_vkPresentStage) metalStage = host->_vkPresentStage();
        }
        NSArray<NSString *> *phases = @[@"waiting for emulation or startup", @"stopping audio",
            @"draining Metal/Vulkan", @"unloading game", @"deinitializing core",
            @"destroying graphics device", @"joining worker / releasing audio",
            @"closing core library"];
        NSString *stage = phases[MIN(phase, 7u)];
        [host writeDiagnostic:[NSString stringWithFormat:
            @"STOP27 elapsed=%u phase=%u (%@) metalStage=%u startupPhase=%u gameplayPhase=%u",
            elapsed, phase, stage, metalStage, host->_startupPhase.load(), host->_gameplayPhase.load()]];
        [host recordGPUStatus];
        [host recordShaderStatus];
        [host recordJITStatus];
        if (elapsed < 20) [host scheduleShutdownCheck:session elapsed:elapsed+5];
    });
}

- (void)scheduleStartupCheck:(NSObject *)session previousPhase:(unsigned)previousPhase {
    __weak AzaharEmulator *weakHost = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC),
                   dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        AzaharEmulator *host = weakHost;
        if (!host || !host->_startupMonitoring.load() || host->_stopping.load()) return;
        @synchronized (AzaharEmulator.class) {
            if (host->_playSession != session) return;
        }
        [host reportDelayedAllocation:session];
        unsigned phase = host->_startupPhase.load();
        if (phase == previousPhase) {
            [host writeDiagnostic:[NSString stringWithFormat:
                @"STARTUP27 slow startup phase=%u; previous core released before launch", phase]];
            [host recordGPUStatus];
            [host recordJITStatus];
            // Precompilation can legitimately take time. Never interrupt it
            // or unload the library from this watchdog.
            if (phase != 5 && phase != 6) {
                [host reportJITStage:[NSString stringWithFormat:
                    @"Startup stalled at phase %u. Export diagnostics if it does not resume.", phase]];
            }
        }
        [host scheduleStartupCheck:session previousPhase:phase];
    });
}

- (void)scheduleFirstFrameCheckForSession:(NSObject *)session
                                  started:(std::chrono::steady_clock::time_point)started
                            previousSlices:(uint64_t)previousSlices
                                  initial:(BOOL)initial {
    __weak AzaharEmulator *weakHost = self;
    // A busy main queue delayed both watchdog callbacks by ~11 seconds on
    // device. Poll on a utility queue; reportJITStage dispatches UI changes
    // back to the main queue and persists the trace under its own lock.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (initial ? 3 : 7) * (int64_t)NSEC_PER_SEC),
                   dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        AzaharEmulator *host = weakHost;
        if (!host) return;
        @synchronized (AzaharEmulator.class) {
            if (host->_playSession != session) return;
        }
        if (host->_stopping.load() || !host->_waitingForFirstFrame.load()) return;
        [host recordGPUStatus];
        [host recordJITStatus];
        if (host->_gpuFailureReported.load()) return;
        {
            const uint64_t slices = host->_completedSlices.load();
            if (host->_paused.load()) {
                [host scheduleFirstFrameCheckForSession:session started:started previousSlices:slices initial:NO];
                return;
            }
            const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now() - started).count();
            [host reportJITStage:[NSString stringWithFormat:
                @"First frame pending after %lld s; completed scheduler slices: %llu",
                (long long)elapsed, (unsigned long long)slices]];
            if (!initial && slices == previousSlices) {
                [host reportJITStage:@"JIT27TRACE watchdog: scheduler stalled; request CPU safe-exit"];
                [host requestJITHalt];
            }
            [host scheduleFirstFrameCheckForSession:session started:started previousSlices:slices initial:NO];
        }
    });
}

// Runs only between retro_run calls on the emulation thread. Off means
// no delay at launch. A foreground return triggers an immediate recheck.
- (bool)observeJITAttachment {
    using Gate = AZJIT::Attachment;
    auto flags = AZDebuggerFlags(!_paused.load() && !_stopping.load());
    const auto old = AZFlight::Get(_flight.record, AZFlight::DebugFlags);
    _reuseJIT = false;
    if ((flags & Gate::Permission) && !(flags & Gate::Traced) &&
        sJITMemoryPool.Covers(AZCachePlan(self.launchOptions[@"AzaharJITSpeed"],
            [self.launchOptions[@"AzaharCompactStartup"] isEqual:@"on"]))) {
        flags |= Gate::Warm;
        _reuseJIT = true;
    }
    const auto now = AZMonotonicNs() / 1000000;
    const bool ready = _attachment.Observe(flags, now);
    _stalePermission.store((flags & Gate::Permission) && !(flags & Gate::Traced) && !_reuseJIT);
    AZFlight::Put(_flight.record, AZFlight::DebugFlags, flags);
    AZFlight::Put(_flight.record, AZFlight::DebugStableMs,
        _attachment.samples ? now - _attachment.first : 0);
    if (flags != old || ready) {
        [self writeDiagnostic:[NSString stringWithFormat:
            @"JIT27LINK permission=%d query=%d attached=%d active=%d warm=%d ready=%d",
            !!(flags & Gate::Permission), !!(flags & Gate::QueryOK), !!(flags & Gate::Traced),
            !!(flags & Gate::Active), (int)_reuseJIT, (int)ready]];
    }
    return ready;
}

- (bool)prepareJITForLaunch:(bool)late {
    if (@available(iOS 27.0, *)) {
        using Pool = AZJIT::MemoryPool;
        auto *flight = _flight.record;
        AZPreparation batch{_stopping, _paused, _reuseJIT};
        const auto sizes = AZCachePlan(self.launchOptions[@"AzaharJITSpeed"],
            [self.launchOptions[@"AzaharCompactStartup"] isEqual:@"on"]);
        void (^report)(NSString *) = ^(NSString *message) { [self reportJITStage:message]; };
        AZFlight::Put(flight, AZFlight::DebugStep, 1);
        bool ready = AzaharPrewarmJITMappings(sizes, batch, report);
        if (ready && !late && !batch.warm && !_stopping.load() && !_paused.load() &&
            [self.launchOptions[@"AzaharShaderJIT"] isEqual:@"on"]) {
            AZFlight::Put(flight, AZFlight::DebugStep, 2);
            const auto result = sJITMemoryPool.Reserve(Pool::ShaderSlab, Pool::ShaderSlabs,
                [&](size_t bytes) { return AzaharCreateMapping(bytes, batch, report); },
                AzaharDestroyMapping, AZAllocationResolved, true);
            [self writeDiagnostic:result == Pool::ReserveResult::Ready
                ? @"JIT27POOL shader reserve ready" : @"JIT27POOL shader reserve limited"];
        }
        if (batch.prepared && batch.Connected()) {
            AZFlight::Put(flight, AZFlight::DebugStep, 3);
            [self writeDiagnostic:@"JIT27LINK finishing memory preparation"];
            if (!batch.Connected()) {
                AZFlight::Put(flight, AZFlight::DebugStep, 6);
                return false;
            }
            AZFinishUniversalBatch();
            [self writeDiagnostic:@"JIT27LINK preparation returned"];
        }
        if (ready && !_stopping.load() && !_paused.load()) {
            // The 16 KB execution check borrows a scrubbed CPU lease. No probe RPC.
            AZFlight::Put(flight, AZFlight::DebugStep, 4);
            ready = AzaharProbeJITMapping(report);
        } else {
            ready = false;
        }
        AZFlight::Put(flight, AZFlight::DebugStep, ready ? 5 : 6);
        return ready;
    }
    return false;
}

- (void)checkLateJIT:(bool)resumed {
    if (!_latePermission.Due(std::chrono::steady_clock::now(), resumed,
                             _paused.load(), _stopping.load())) return;
    auto* flight = _flight.record;
    const auto checks = AZFlight::Get(flight, AZFlight::LateJitChecks) + 1;
    AZFlight::Put(flight, AZFlight::LateJitChecks, checks);
    if (resumed) _attachment = {};
    if (![self observeJITAttachment]) return;

    _latePermission.armed = false;
    _watchingPermission.store(false);
    _jitPending.store(true);
    const auto frame = _returnedFrames.load();
    AZFlight::Put(flight, AZFlight::LateJitFrame, frame);
    AZFlight::Put(flight, AZFlight::LateJitStage, 2);
    AZFlight::Put(flight, AZFlight::CpuStart, AZFlight::ProbeMappings);
    [self writeDiagnostic:[NSString stringWithFormat:
        @"CPU27 late=permission frame=%llu checks=%llu", (unsigned long long)frame,
        (unsigned long long)checks]];
    [self markBoot:@"jit"];
    bool ready = [self prepareJITForLaunch:true];
    if (_stopping.load()) return;
    if (_paused.load()) {
        _latePermission.armed = true;
        _watchingPermission.store(true);
        _jitPending.store(false);
        AZFlight::Put(flight, AZFlight::LateJitStage, 1);
        AZFlight::Put(flight, AZFlight::CpuStart, AZFlight::Interpreted);
        [self markBoot:frame ? @"playing" : @"first-frame"];
        return;
    }
    sJITProbeFailed.store(!ready);
    if (ready && AzaharDebuggerIsEnabled()) {
        AZFlight::Put(flight, AZFlight::LateJitStage, 3);
        ready = _promoteJIT && _promoteJIT();
    } else {
        ready = false;
    }
    _jitEnabled.store(ready);
    AZFlight::Put(flight, AZFlight::LateJitStage, ready ? 4 : 6);
    AZFlight::Put(flight, AZFlight::CpuStart, ready ? AZFlight::JitReady : AZFlight::Interpreted);
    [self markBoot:frame ? @"playing" : @"first-frame"];
    [self writeDiagnostic:ready ? @"CPU27 backend=dynarmic late=1 shader=unchanged" :
                                  @"CPU27 backend=fastinterp late=failed"];
    [self reportJITStage:ready ? @"StikDebug connected. CPU JIT prepared." :
                                 @"JIT activation failed, using interpreter (FastInterp)."];
}

- (void)runGameAtURL:(NSURL *)url {
    @autoreleasepool {
        using SetPool = bool (*)(bool (*)(size_t, void**, void**), void (*)(void*, void*, size_t));
        const auto setPool = reinterpret_cast<SetPool>(dlsym(_libraryHandle, "azahar_ios_jit_set_pool"));
        const bool poolReady = setPool && setPool(AzaharCorePoolAcquire, AzaharCorePoolRelease);
        [self writeDiagnostic:poolReady ? @"JIT27POOL frontend registered" : @"JIT27POOL bridge unavailable"];
        _promoteJIT = reinterpret_cast<decltype(_promoteJIT)>(dlsym(_libraryHandle, "azahar_ios_jit_promote"));
        if (self.experimentalJITEnabled && poolReady) {
            // A custom speed or shader preset does not imply permission to wait.
            // Leave a separate marker so suspending here never lowers graphics
            // settings or disables a matching package on the next launch.
            [self markBoot:@"permission"];
            AZFlight::Put(_flight.record, AZFlight::CpuStart, AZFlight::CheckDebugger);
            const bool allowWait = [self.launchOptions[@"AzaharWaitForJIT"] isEqual:@"on"];
            bool debugged = [self observeJITAttachment];
            using Clock = std::chrono::steady_clock;
            const auto start = Clock::now();
            const auto deadline = start + std::chrono::seconds(15);
            unsigned shown = 0;
            // With waiting off, an absent debugger immediately starts FastInterp.
            // An already attached script still gets a short stabilization window.
            while (!debugged && !_stopping.load() && Clock::now() < deadline &&
                   (allowWait || (_attachment.samples && Clock::now() - start < std::chrono::seconds(1)))) {
                const auto now = Clock::now();
                const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();
                AZFlight::Put(_flight.record, AZFlight::CpuStart, AZFlight::WaitDebugger);
                AZFlight::Put(_flight.record, AZFlight::PermissionWaitMs, ms);
                const unsigned left = ms < 15000 ? 15u - static_cast<unsigned>(ms / 1000) : 0u;
                if (allowWait && left && left != shown) {
                    shown = left;
                    [self reportJITStage:[NSString stringWithFormat:
                        @"Waiting for StikDebug. FastInterp starts in %u s.", left]];
                }
                std::this_thread::sleep_until(std::min(deadline, now + std::chrono::milliseconds(100)));
                debugged = [self observeJITAttachment];
            }
            const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
            AZFlight::Put(_flight.record, AZFlight::PermissionWaitMs, waited);
            if (_stopping.load()) return;
            [self writeDiagnostic:[NSString stringWithFormat:
                @"CPU27 connectionReady=%d waitEnabled=%d waitedMs=%lld", (int)debugged,
                (int)allowWait, (long long)waited]];
            if (debugged) {
                AZFlight::Put(_flight.record, AZFlight::CpuStart, AZFlight::ProbeMappings);
                [self markBoot:@"jit"];
                [self reportJITStage:_reuseJIT ? @"2/7 Checking cached JIT memory" : @"2/7 Preparing JIT memory"];
            } else {
                AZFlight::Put(_flight.record, AZFlight::CpuStart, AZFlight::NoPermission);
                _latePermission.armed = _promoteJIT != nullptr;
                _watchingPermission.store(_latePermission.armed);
                AZFlight::Put(_flight.record, AZFlight::LateJitStage, _latePermission.armed ? 1 : 0);
                [self reportJITStage:_latePermission.armed ?
                    @"Starting FastInterp. JIT will be checked again during play." :
                    @"No debugger permission. Starting FastInterp."];
            }
            _jitEnabled = debugged && [self prepareJITForLaunch:false];
            if (debugged && !_jitEnabled && _paused.load() && !_stopping.load()) {
                _latePermission.armed = _promoteJIT != nullptr;
                _watchingPermission.store(_latePermission.armed);
                AZFlight::Put(_flight.record, AZFlight::LateJitStage, _latePermission.armed ? 1 : 0);
            }
            if (debugged)
                AZFlight::Put(_flight.record, AZFlight::CpuStart,
                              _jitEnabled.load() ? AZFlight::JitReady : AZFlight::Interpreted);
            sJITProbeFailed.store(debugged && !_jitEnabled.load());
            if (_jitEnabled) {
                [self reportJITStage:@"3/7 JIT mapping prepared; initializing core"];
            } else if (debugged) {
                [self reportJITStage:@"Universal JIT memory failed; using interpreter (FastInterp)"];
            }
        } else {
            AZFlight::Put(_flight.record, AZFlight::CpuStart,
                [self.launchOptions[@"AzaharAOTSelected"] isEqual:@"on"] ?
                AZFlight::CheckBundle : AZFlight::Interpreted);
            [self reportJITStage:[self.launchOptions[@"AzaharAOTSelected"] isEqual:@"on"] ?
                @"Checking native code with FastInterp fallback" : !self.experimentalJITEnabled ? @"JIT OFF; initializing FastInterp" : @"JIT pool unavailable; using interpreter (FastInterp)"];
        }

        if (_stopping.load()) return;
        [self markBoot:@"core"];
        _startupPhase.store(3);
        _setEnvironment(AzaharEnvironment);
        _vkStart = reinterpret_cast<decltype(_vkStart)>(
            dlsym(_libraryHandle, "azahar_ios_vk_start"));
        _vkGetInterface = reinterpret_cast<decltype(_vkGetInterface)>(
            dlsym(_libraryHandle, "azahar_ios_vk_get_interface"));
        _vkReadback = reinterpret_cast<decltype(_vkReadback)>(
            dlsym(_libraryHandle, "azahar_ios_vk_readback"));
        _vkReadbackFrame = reinterpret_cast<decltype(_vkReadbackFrame)>(
            dlsym(_libraryHandle, "azahar_ios_vk_readback_frame"));
        _vkSetMetalLayer = reinterpret_cast<decltype(_vkSetMetalLayer)>(
            dlsym(_libraryHandle, "azahar_ios_vk_set_metal_layer"));
        _vkSetAsyncPresent = reinterpret_cast<decltype(_vkSetAsyncPresent)>(
            dlsym(_libraryHandle, "azahar_ios_vk_set_async_present"));
        _vkNativeMode = reinterpret_cast<decltype(_vkNativeMode)>(
            dlsym(_libraryHandle, "azahar_ios_vk_native_mode"));
        _vkSetSplitPresent = reinterpret_cast<decltype(_vkSetSplitPresent)>(
            dlsym(_libraryHandle, "azahar_ios_vk_set_split_present"));
        _vkSeparatePresentQueue = reinterpret_cast<decltype(_vkSeparatePresentQueue)>(
            dlsym(_libraryHandle, "azahar_ios_vk_separate_present_queue"));
        _vkPresentFrame = reinterpret_cast<decltype(_vkPresentFrame)>(
            dlsym(_libraryHandle, "azahar_ios_vk_present_frame"));
        _vkPresentExtent = reinterpret_cast<decltype(_vkPresentExtent)>(
            dlsym(_libraryHandle, "azahar_ios_vk_present_extent"));
        _vkPresentedCount = reinterpret_cast<decltype(_vkPresentedCount)>(
            dlsym(_libraryHandle, "azahar_ios_vk_presented_count"));
        _vkTakePresentStats = reinterpret_cast<decltype(_vkTakePresentStats)>(
            dlsym(_libraryHandle, "azahar_ios_vk_take_present_stats"));
        _vkReadbackFailed = reinterpret_cast<decltype(_vkReadbackFailed)>(
            dlsym(_libraryHandle, "azahar_ios_vk_readback_failed"));
        _vkDrainReadback = reinterpret_cast<decltype(_vkDrainReadback)>(
            dlsym(_libraryHandle, "azahar_ios_vk_drain_readback"));
        _vkShutdown = reinterpret_cast<decltype(_vkShutdown)>(
            dlsym(_libraryHandle, "azahar_ios_vk_shutdown"));
        _vkGameLoaded = reinterpret_cast<decltype(_vkGameLoaded)>(
            dlsym(_libraryHandle, "azahar_ios_vk_game_loaded"));
        {
            std::lock_guard<std::mutex> lock(_jitBridgeMutex);
            _vkPresentStage = reinterpret_cast<decltype(_vkPresentStage)>(
                dlsym(_libraryHandle, "azahar_ios_vk_present_stage"));
            _vkShaderStatus = reinterpret_cast<decltype(_vkShaderStatus)>(
                dlsym(_libraryHandle, "azahar_ios_vk_shader_status"));
            _vkGPUStatus = reinterpret_cast<decltype(_vkGPUStatus)>(
                dlsym(_libraryHandle, "azahar_ios_vk_gpu_status"));
            _vkSuspendPresentation = reinterpret_cast<decltype(_vkSuspendPresentation)>(
                dlsym(_libraryHandle, "azahar_ios_vk_set_presentation_suspended"));
            if (_vkSuspendPresentation) _vkSuspendPresentation(_paused.load());
            _requestJITHalt = reinterpret_cast<void (*)(void)>(
                dlsym(_libraryHandle, "azahar_jit_request_halt"));
            _jitStatus = reinterpret_cast<decltype(_jitStatus)>(
                dlsym(_libraryHandle, "azahar_ios_jit_status"));
            if (!_requestJITHalt) {
                [self reportJITStage:@"JIT27TRACE core does not export the halt bridge"];
            }
        }
        _setVideoRefresh(AzaharVideo);
        _setAudioSample(AzaharAudioSample);
        _setAudioBatch(AzaharAudioBatch);
        _setInputPoll(AzaharInputPoll);
        _setInputState(AzaharInputState);
        struct retro_game_info game = {};
        game.path = url.fileSystemRepresentation;
        while (!_stopping.load()) {
            _coreEnded = NO;
            _coreError = nil;
            _startupPhase.store(4);
            [self reportJITStage:@"4/7 Calling retro_init"];
            _initCore();
            _startupPhase.store(5);
            [self reportJITStage:@"5/7 Core initialized; loading game"];
            BOOL loaded = NO;
            bool allocationFailed = false;
            try {
                @autoreleasepool { loaded = _loadGame(&game); }
            } catch (const std::bad_alloc&) {
                allocationFailed = true;
                @synchronized (self) { _lastMessage = @"Low memory while loading the game."; }
                [self writeDiagnostic:@"CPU27 startup allocation failed"];
            }
            // Vulkan load initially only negotiates a context. If Stop was
            // requested, do not create a new device just to tear it down.
            BOOL retrySoftware = !allocationFailed && _vkRequested &&
                (!loaded || _stopping.load() || ![self startVulkanRenderer]);
            NSString *failure = nil;
            if (!retrySoftware && loaded) {
                _startupMonitoring.store(false);
                [self reportJITStage:@"6/7 Game loaded; starting first frame"];
                [self markBoot:@"first-frame"];
                [self runLoadedGame];
                [self finishStateSession];
                _shutdownPhase.store(1);
                AZFlight::Put(_flight.record, AZFlight::StopPhase, 1);
                if (_vkSuspendPresentation) _vkSuspendPresentation(true);
                [self writeDiagnostic:@"LIFECYCLE stopping audio"];
                // Audio owns copies. Stop admission now and overlap the audio queue
                // with the GPU drain. The owner joins audio after the game exits.
                _audioSessionRunning.store(false);
                dispatch_async(_audioControlQueue, ^{ [self replaceAudioWithSampleRate:0]; });
                _shutdownPhase.store(2);
                AZFlight::Put(_flight.record, AZFlight::StopPhase, 2);
                if (_vkRequested && _vkDrainReadback && !_vkDrainReadback()) {
                    [self reportJITStage:@"Vulkan worker or GPU copy is still pending. Restart is blocked until safe teardown; if it remains stuck, export diagnostics and reopen the app."];
                    // Never unload the core or free a source image while the
                    // driver's submission could still access it. Keep the
                    // session owned and the UI responsive if the GPU is stuck.
                    const auto drainStarted = std::chrono::steady_clock::now();
                    unsigned attempts = 0;
                    while (!_vkDrainReadback()) {
                        const auto elapsed = std::chrono::steady_clock::now() - drainStarted;
                        if (elapsed >= std::chrono::seconds(5) && !_shutdownDelayed.exchange(true)) {
                            AZFlight::Put(_flight.record, AZFlight::StopDelayed, 1);
                            [self writeDiagnostic:@"STALL27 Vulkan drain delayed. Retaining in-flight work."];
                        }
                        // Keep ownership if a driver no longer makes progress. Back off
                        // once the foreground has returned to the library.
                        std::this_thread::sleep_for(std::chrono::milliseconds(++attempts < 8 ? 5 : 500));
                    }
                    [self writeDiagnostic:@"LIFECYCLE pending Vulkan copy drained"];
                }
                _shutdownPhase.store(3);
                AZFlight::Put(_flight.record, AZFlight::StopPhase, 3);
                [self writeDiagnostic:@"LIFECYCLE unloading game"];
                _unloadGame();
                [self writeDiagnostic:@"LIFECYCLE game unloaded"];
                const auto recovery = LibRetro::CheckReadback(_readbackFailures, _receivedFirstVideo);
                retrySoftware = recovery == LibRetro::ReadbackRecovery::RetrySoftware;
                if (recovery == LibRetro::ReadbackRecovery::ReportFailure)
                    failure = @"Vulkan stopped returning video. Select Software in this game's Graphics API settings and reopen the game.";
            } else if (!retrySoftware) {
                @synchronized (self) { failure = _lastMessage; }
                if (!failure) failure = @"Azahar couldn't load this game. Check the ROM format and whether it is decrypted.";
            }
            _shutdownPhase.store(4);
            AZFlight::Put(_flight.record, AZFlight::StopPhase, 4);
            [self writeDiagnostic:@"LIFECYCLE deinitializing core"];
            _deinitCore();
            _shutdownPhase.store(5);
            AZFlight::Put(_flight.record, AZFlight::StopPhase, 5);
            [self writeDiagnostic:@"LIFECYCLE shutting down Vulkan bridge"];
            if (_vkShutdown) _vkShutdown();
            [self writeDiagnostic:@"LIFECYCLE core and graphics teardown complete"];
            _vkInterface = nullptr;
            _metalActive = false;
            if (_stopping.load()) break;
            if (failure) {
                dispatch_async(dispatch_get_main_queue(), ^{
                    [self.delegate azaharEmulatorDidFail:failure];
                });
                break;
            }
            if (!retrySoftware) break;
            [self reportJITStage:@"MoltenVK failed to start or return pixels; retrying with Software"];
            @synchronized (self) {
                NSMutableDictionary *options = [_gameOptions mutableCopy];
                options[@"citra_graphics_api"] = @"Software";
                _gameOptions = [options copy];
                _lastMessage = nil;
            }
            @synchronized (AzaharEmulator.class) {
                _playSession = [NSObject new];
                _uiProbeAge.store(0);
            }
            _shutdownPhase.store(0);
            _startupPhase.store(4);
            _startupMonitoring.store(true);
            [self scheduleStartupCheck:_playSession previousPhase:0];
            _completedSlices.store(0);
            _vkRequested = false;
            _vkNegotiation = nullptr;
            _vkRenderCallback = {};
            _readbackFailures = 0;
        }
    }
}

- (void)receiveAudio:(const int16_t *)data frames:(size_t)frames {
    if (_stopping.load() || _paused.load() || _audioInterrupted.load()) return;
    AZAudioOutput *output;
    @synchronized (self) { output = _audioOutput; }
    [output appendSamples:data frames:frames];
}

- (AZState::Key)activeStateKey {
    @synchronized (self) { return _stateKey; }
}

- (NSURL *)slotRoot {
    NSURL *support = [NSFileManager.defaultManager URLsForDirectory:NSApplicationSupportDirectory
         inDomains:NSUserDomainMask].firstObject;
    return [support URLByAppendingPathComponent:@"State Slots" isDirectory:YES];
}

- (BOOL)stateSlotsReady {
    return _stateReady.load() && !_stopping.load() && !_gpuFailureReported.load();
}

- (NSDate *)stateDateInSlot:(NSUInteger)slot {
    if (!self.stateSlotsReady) return nil;
    auto key = [self activeStateKey];
    NSURL *file = key.File(self.slotRoot, slot);
    return file ? [NSFileManager.defaultManager attributesOfItemAtPath:file.path error:nullptr].fileModificationDate : nil;
}

- (void)performState:(AZStateAction)action slot:(NSUInteger)slot completion:(AZStateReply)reply {
    @synchronized (self) {
        if (self.stateSlotsReady && _paused.load() && !_stateRequest.load() && !_stateBusy &&
            action >= AZStateSave && action <= AZStateDelete && _stateKey.Valid(slot)) {
            _stateAction = action;
            _stateSlot = slot;
            _stateReply = [reply copy];
            _stateRequest.store(true);
            return;
        }
    }
    reply(NO, @"Wait for the game to finish starting, then try again.");
}

- (void)finishStateSession {
    AZStateReply pending = nil;
    @synchronized (self) {
        _stateReady.store(false);
        _stateRequest.store(false);
        pending = _stateReply;
        _stateReply = nil;
        _stateBusy = NO;
        _stateKey = {};
    }
    if (pending) dispatch_async(dispatch_get_main_queue(), ^{ pending(NO, @"Session ended."); });
}

// Called only by the emulation thread between retro_run calls. Menu pause
// stays in effect during I/O. No callbacks run on the main thread here.
- (void)processStateRequest {
    AZStateReply reply;
    AZStateAction action;
    NSUInteger slot;
    AZState::Key key;
    @synchronized (self) {
        if (!_stateRequest.exchange(false)) return;
        reply = _stateReply;
        _stateReply = nil;
        action = _stateAction;
        slot = _stateSlot;
        key = _stateKey;
        _stateBusy = YES;
    }
    auto* record = _flight.record;
    const auto start = AZFlight::ClockNs();
    AZFlight::Put(record, AZFlight::StateOperation, action);
    AZFlight::Put(record, AZFlight::StateSlot, slot);
    AZFlight::Put(record, AZFlight::StateFrame, _returnedFrames.load());
    AZFlight::Put(record, AZFlight::StateBytes, 0);
    AZFlight::Put(record, AZFlight::StateResult, 1);
    [self writeDiagnostic:[NSString stringWithFormat:@"STATE27 begin=%ld slot=%lu frame=%llu",
        (long)action, (unsigned long)slot, (unsigned long long)_returnedFrames.load()]];
    NSError *error = nil;
    BOOL ok = NO;
    NSString *reason = @"This state is unavailable or damaged.";
    NSURL *root = self.slotRoot;
    AZState::Key live{};
    size_t bytes = 0;
    const auto available = os_proc_available_memory();
    if (!_paused.load() || _stopping.load() || _gpuFailureReported.load() ||
        !_stateIdentity(&live.title, &live.code) || live.title != key.title || live.code != key.code) {
        reason = @"Game session changed. Try again after launching.";
    } else if (action == AZStateDelete) {
        NSURL *file = key.File(root, slot);
        ok = file && [NSFileManager.defaultManager removeItemAtURL:file error:&error];
    } else if (available < (256ull << 20) || (action == AZStateSave && available < (512ull << 20))) {
        reason = @"Too little free memory for a state. Close other apps and try again.";
    } else if (action == AZStateSave) {
        reason = @"The game is busy or memory is low. Your previous state is unchanged.";
        bytes = _stateSize();
        if (!_stopping.load() && bytes > 256 && bytes <= AZState::MaxBytes &&
            os_proc_available_memory() >= bytes + (128ull << 20)) {
            NSMutableData *data = [NSMutableData dataWithLength:AZState::Header + bytes];
            if (data && _stateCopy(static_cast<uint8_t*>(data.mutableBytes) + AZState::Header, bytes))
                ok = AZState::Write(root, key, slot, data, &error);
        }
        if (!ok) _stateCopy(nullptr, 0);
    } else {
        NSData *data = AZState::Read(root, key, slot, &error);
        if (data && !_stopping.load()) {
            bytes = data.length - AZState::Header;
            AZFlight::Put(record, AZFlight::StateResult, 2);
            ok = _stateLoad(static_cast<const uint8_t*>(data.bytes) + AZState::Header, bytes);
            reason = @"The core could not restore this state. Reopen the game before trying again.";
            if (ok) {
                // Match the identical saved scene across launches. Only include
                // a short prefix of the verified envelope digest in local logs.
                std::memcpy(&_nextBenchmarkScene, static_cast<const uint8_t*>(data.bytes) +
                            AZState::Header - CC_SHA256_DIGEST_LENGTH, sizeof(_nextBenchmarkScene));
                _input.Enable(false);
                _metalProgress.Reset();
                _audioRouteEpoch.fetch_add(1);
                _audioEpoch.fetch_add(1);
                _readbackFailures = 0;
            } else if (!_stateIdentity(&live.title, &live.code)) {
                // An exception after the core began replacing memory must never
                // resume execution against a partially restored machine.
                [self writeDiagnostic:@"STATE27 restore interrupted during core initialization"];
                [self stop];
            }
        }
    }
    if (_coreEnded) {
        reason = _coreError ?: @"Game stopped while preparing the state.";
        [self stop];
    }
    AZFlight::Put(record, AZFlight::StateBytes, bytes);
    AZFlight::Put(record, AZFlight::StateResult, ok ? 3 : 4);
    [self writeDiagnostic:[NSString stringWithFormat:@"STATE27 operation=%ld slot=%lu ok=%d bytes=%llu elapsedMs=%llu error=%ld",
        (long)action, (unsigned long)slot, (int)ok, (unsigned long long)bytes,
        (unsigned long long)((AZFlight::ClockNs() - start) / 1000000), (long)error.code]];
    @synchronized (self) { _stateBusy = NO; }
    if (error) reason = error.localizedDescription;
    NSString *result = ok ? [NSString stringWithFormat:@"Slot %lu %@", (unsigned long)slot,
        action == AZStateSave ? @"saved" : action == AZStateLoad ? @"loaded" : @"deleted"] : reason;
    dispatch_async(dispatch_get_main_queue(), ^{ reply(ok, result); });
}

- (void)setPaused:(BOOL)paused {
    if (_stopping.load()) return;
    if (_paused.exchange(paused != NO) != (paused != NO)) {
        {
            // Do not block UIKit on an in-flight JIT halt or core unload.
            std::unique_lock<std::mutex> lock(_jitBridgeMutex, std::try_to_lock);
            if (lock.owns_lock() && _vkSuspendPresentation)
                _vkSuspendPresentation(paused != NO);
        }
        _audioEpoch.fetch_add(1);
        [self recordFrontendEvent:paused ? @"LIFECYCLE pause requested" : @"LIFECYCLE resume requested"];
        if (paused) {
            _input.Enable(false);
            // The core checks the frame-stop callback at scheduler boundaries.
            // Normal menu pauses never call into generated code from a second thread.
        }
    }
}

- (void)refreshAudioRoute {
    _audioRouteEpoch.fetch_add(1);
    _audioEpoch.fetch_add(1);
}

- (void)setAudioInterrupted:(BOOL)interrupted {
    if (_audioInterrupted.exchange(interrupted != NO) != (interrupted != NO)) {
        [self refreshAudioRoute];
    }
}

// AudioQueue/AVAudioSession calls can block across interruptions. Serialize them
// on a dedicated control queue rather than holding up retro_run or the UI.
- (void)replaceAudioWithSampleRate:(double)rate {
    AZAudioOutput *old;
    @synchronized (self) { old = _audioOutput; _audioOutput = nil; }
    [old stop];
    if (rate <= 0 || _stopping.load() || _paused.load() || _audioInterrupted.load()) return;
    AZAudioOutput *output = [AZAudioOutput new];
    if ([output startWithSampleRate:rate]) {
        @synchronized (self) { _audioOutput = output; }
        [self writeDiagnostic:[NSString stringWithFormat:@"Audio: stereo PCM at %.0f Hz", rate]];
    } else {
        [self writeDiagnostic:@"Audio output unavailable; continuing without sound"];
    }
}

- (void)updateAudioForSampleRate:(double)rate epoch:(uint64_t)epoch retries:(unsigned)retries {
    if (!_audioSessionRunning.load() || _stopping.load() || epoch != _audioEpoch.load()) return;
    AZAudioOutput *output;
    @synchronized (self) { output = _audioOutput; }
    if (_paused.load() || _audioInterrupted.load()) {
        [output setMuted:YES];
        return;
    }
    const auto route = _audioRouteEpoch.load();
    if (output && _appliedAudioRoute == route) {
        [output setMuted:NO];
        return;
    }
    [self replaceAudioWithSampleRate:rate];
    @synchronized (self) { output = _audioOutput; }
    if (output) {
        _appliedAudioRoute = route;
    } else if (retries && _audioSessionRunning.load() && !_stopping.load()) {
        __weak AzaharEmulator *weakSelf = self;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), _audioControlQueue, ^{
            [weakSelf updateAudioForSampleRate:rate epoch:epoch retries:retries-1];
        });
    }
}

- (BOOL)startVulkanRenderer {
    if (!_vkStart || !_vkGetInterface || !_vkReadback || !_vkReadbackFailed ||
        !_vkDrainReadback || !_vkShutdown || !_vkGameLoaded ||
        !_vkNegotiation || !_vkRenderCallback.context_reset) return NO;
    [self markBoot:@"vulkan"];
    try {
        NSString *presentation = self.launchOptions[@"AzaharPresentation"];
        const bool split = [presentation isEqual:@"metal_split"];
        const bool wantsAsync = [presentation isEqual:@"metal"] || (split && _vkSetSplitPresent);
        // Older cores cannot report completed asynchronous presents; retain sync compatibility.
        const bool asynchronous = wantsAsync && _vkPresentedCount && _vkSetAsyncPresent;
        _metalActive = _vkSetMetalLayer && _vkPresentFrame && self.metalLayer &&
            (wantsAsync || split || [presentation isEqual:@"metal_sync"]);
        if (!_metalActive && (wantsAsync || split || [presentation isEqual:@"metal_sync"])) {
            [self writeDiagnostic:[NSString stringWithFormat:
                @"METAL27 requested=%@ unavailable; using CPU readback (layer=%d setLayer=%d present=%d)",
                presentation, self.metalLayer != nil, _vkSetMetalLayer != nullptr, _vkPresentFrame != nullptr]];
        } else if (_metalActive && split && !asynchronous) {
            [self writeDiagnostic:@"METAL27 split bridge unavailable; using synchronous Metal"];
        }
        if (_vkSetAsyncPresent) _vkSetAsyncPresent(asynchronous);
        if (_vkSetSplitPresent) _vkSetSplitPresent(asynchronous && split);
        if (_vkNativeMode) {
            NSDictionary *runtime = self.launchOptions;
            NSString *mode = runtime[@"AzaharNativeMode"];
            const bool eligible = !_recoveringBoot && _metalActive && split && asynchronous &&
                [runtime[@"AzaharGameTuning"] isEqual:@"on"] &&
                [runtime[@"AzaharDrawPaths"] intValue] != 0;
            const unsigned requested = !eligible ? 0 : [mode isEqual:@"smooth"] ? 2 :
                [mode isEqual:@"metal_native"] ? 1 : 0;
            _vkNativeMode(requested);
            [self writeDiagnostic:[NSString stringWithFormat:
                @"AOT27 mode=%@ eligible=%d compositor_requested=%u bundled=%d", mode, eligible, requested,
                [runtime[@"AzaharAOTSelected"] isEqual:@"on"]]];
        }
        if (_metalActive) _vkSetMetalLayer((__bridge void *)self.metalLayer);
        if (_vkSuspendPresentation) _vkSuspendPresentation(_paused.load());
        if (!_vkStart(_vkNegotiation)) return NO;
        _vkInterface = const_cast<void *>(_vkGetInterface());
        if (!_vkInterface) return NO;
        [self reportJITStage:@"MoltenVK device ready; initializing Vulkan PICA200"];
        if (_metalActive) {
            _sharedMetalQueue = !(_vkSeparatePresentQueue && _vkSeparatePresentQueue());
            // The frontend learns the queue configuration after selecting the
            // game profile and before context_reset constructs the scheduler.
            NSMutableDictionary *options = [self.launchOptions mutableCopy];
            const unsigned planned = static_cast<unsigned>([options[@"AzaharGpuDepth"] intValue]);
            const unsigned depth = LibRetro::IOSGame::PresentationDepth(
                planned ? planned : 8u, [options[@"AzaharDrawPaths"] intValue] != 0,
                _sharedMetalQueue, asynchronous && split);
            if (planned && planned != depth) {
                options[@"AzaharGpuDepth"] = @(depth).stringValue;
                @synchronized (self) { _gameOptions = [options copy]; }
            }
            [self writeDiagnostic:[NSString stringWithFormat:@"METAL27 mode=%@ queue=%@ effectiveDepth=%u",
                asynchronous ? (split ? @"async-split" : @"async-combined") : @"sync",
                _sharedMetalQueue ? @"shared" : @"separate", depth]];
        }
        _startupPhase.store(6);
        @autoreleasepool { _vkRenderCallback.context_reset(); }
        return _vkGameLoaded();
    } catch (const std::exception& ex) {
        [self reportJITStage:[NSString stringWithFormat:@"Vulkan initialization failed: %s", ex.what()]];
    } catch (...) {
        [self reportJITStage:@"Vulkan initialization raised an exception"];
    }
    return NO;
}

- (void)recordShaderStatus {
    unsigned values[14] = {};
    {
        std::unique_lock<std::mutex> lock(_jitBridgeMutex, std::try_to_lock);
        if (!lock.owns_lock() || !_vkShaderStatus || !_vkShaderStatus(values, 14)) return;
    }
    [self writeDiagnostic:[NSString stringWithFormat:
        @"SHADER27TRACE active/completed GLSL=%u/%u module=%u/%u shaderWait=%u/%u pipelineDriver=%u/%u pipelineWait=%u/%u cacheSnapshot=%u/%u timelineWait=%u/%u",
        values[0], values[1], values[2], values[3], values[4], values[5], values[6],
        values[7], values[8], values[9], values[10], values[11], values[12], values[13]]];
}

- (void)recordJITStatus {
    std::uint64_t values[9] = {};
    {
        std::unique_lock<std::mutex> lock(_jitBridgeMutex, std::try_to_lock);
        if (!lock.owns_lock() || !_jitStatus || !_jitStatus(values, 9)) return;
    }
    [self writeDiagnostic:[NSString stringWithFormat:
        @"JIT27HEALTH active=%llu entered=%llu returned=%llu core=%llu entryPC=0x%08llx compiled=%llu cacheClears=%llu lastUsed=%llu lastCapacity=%llu",
        (unsigned long long)values[0], (unsigned long long)values[1],
        (unsigned long long)values[2], (unsigned long long)values[3],
        (unsigned long long)values[4], (unsigned long long)values[5],
        (unsigned long long)values[6], (unsigned long long)values[7],
        (unsigned long long)values[8]]];
}

- (void)recordGPUStatus { [self sampleGPUStatusLoggingHealthy:YES]; }

- (void)sampleGPUStatusLoggingHealthy:(BOOL)logHealthy {
    std::uint64_t values[8] = {};
    {
        std::unique_lock<std::mutex> lock(_jitBridgeMutex, std::try_to_lock);
        if (!lock.owns_lock() || !_vkGPUStatus || !_vkGPUStatus(values, 8)) return;
    }
    if (!logHealthy && !values[0]) return;
    [self writeDiagnostic:[NSString stringWithFormat:
        @"GPU27TRACE failure=%llu failedTick=%llu queued=%llu submitted=%llu completed=%llu waiting=%llu submitStage=%llu acquireDeferred=%llu",
        (unsigned long long)values[0], (unsigned long long)values[1],
        (unsigned long long)values[2], (unsigned long long)values[3],
        (unsigned long long)values[4], (unsigned long long)values[5],
        (unsigned long long)values[6], (unsigned long long)values[7]]];
    if (values[0] && !_gpuFailureReported.exchange(true)) {
        _audioSessionRunning.store(false);
        _audioEpoch.fetch_add(1);
        _input.Enable(false);
        dispatch_async(_audioControlQueue, ^{ [self replaceAudioWithSampleRate:0]; });
        NSArray<NSString *> *reasons = @[@"unknown", @"timeline wait", @"fence wait",
            @"queue lock", @"queue submission", @"worker drain", @"worker backlog",
            @"drawable acquisition", @"presentation", @"driver query",
            @"shader compilation", @"pipeline compilation", @"shader/pipeline wait"];
        NSString *reason = values[0] < reasons.count ? reasons[values[0]] : @"unknown";
        NSString *message = [NSString stringWithFormat:
            @"GPU session halted during %@ (reason %llu, tick %llu). The core and GPU resources are retained for safety. Export diagnostics, then force-close and reopen AzaharFE. Unsaved game progress may be lost.",
            reason, (unsigned long long)values[0], (unsigned long long)values[1]];
        [self reportJITStage:message];
        dispatch_async(dispatch_get_main_queue(), ^{
            [self.delegate azaharEmulatorDidFail:message];
        });
    }
}

// Low-frequency observation only: never halt JIT, reset a GPU queue, or
// destroy resources from a watchdog thread during an active gameplay stall.
- (void)scheduleGameplayCheck:(NSObject *)session frames:(uint64_t)previous
                       videos:(uint64_t)previousVideos misses:(unsigned)misses
                      display:(LibRetro::DisplayProgress)display {
    __weak AzaharEmulator *weakHost = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC),
                   dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        AzaharEmulator *host = weakHost;
        if (!host || !host->_gameplayMonitoring.load()) return;
        @synchronized (AzaharEmulator.class) {
            if (host->_playSession != session) return;
            AZFlight::Put(host->_flight.record, AZFlight::Watchdog,
                AZFlight::Get(host->_flight.record, AZFlight::Watchdog) + 1);
            AZFlight::Put(host->_flight.record, AZFlight::WatchdogPhase, 1);
        }
        [host reportDelayedAllocation:session];
        if (host->_stopping.load()) {
            [host recordGPUStatus];
            if (host->_gameplayMonitoring.load() && !host->_gpuFailureReported.load())
                [host scheduleGameplayCheck:session frames:previous videos:previousVideos misses:misses display:display];
            return;
        }
        // A failed GPU worker can be parked even while paused or before video.
        AZFlight::Put(host->_flight.record, AZFlight::WatchdogPhase, 2);
        [host sampleGPUStatusLoggingHealthy:NO];
        AZFlight::Put(host->_flight.record, AZFlight::WatchdogPhase, 3);
        if (host->_gpuFailureReported.load()) return;
        const uint64_t frames = host->_returnedFrames.load();
        const uint64_t videos = host->_videoCallbacks.load();
        const unsigned phase = host->_gameplayPhase.load();
        const bool paused = host->_paused.load();
        // A pause is expected when idle, but an in-flight frame can still be
        // stuck after an interruption. Startup has its own watchdog.
        const bool stuck = !host->_waitingForFirstFrame.load() &&
            (!paused || phase != 0) && frames == previous;
        const unsigned count = stuck ? misses + 1 : 0;
        const auto began = host->_runBeganNs.load(std::memory_order_acquire);
        if (began && phase && frames == host->_returnedFrames.load()) {
            const auto ms = (AZFlight::ClockNs() - began) / 1000000;
            if (ms >= 1000 && began == host->_runBeganNs.load(std::memory_order_acquire)) {
                using namespace AZFlight;
                auto *r = host->_flight.record;
                const auto available = os_proc_available_memory() >> 20;
                CaptureStall(r, frames, ms, available);
                const auto n = [r](Slot s) { return static_cast<unsigned long long>(Get(r, s)); };
                char event[9]{};
                const auto name = n(RunEvent);
                std::memcpy(event, &name, 8);
                [host writeDiagnostic:[NSString stringWithFormat:
                    @"STALL27 sample frame=%llu ms=%llu core=%llu slices=%llu run=%llu entryPC=0x%08llx svc=%llu event=%.8s scheduler=%llu/%llu driver=%llu/%llu present=%llu pressure=%llu availableMiB=%llu logDrops=%llu",
                    (unsigned long long)frames, (unsigned long long)ms, n(CorePhase), n(CoreSlices),
                    n(RunStage), n(RunPC), n(RunService), event, n(SchedulerProducer),
                    n(SchedulerWorker), n(DriverProducer), n(DriverWorker), n(PresentPhase),
                    n(PressureStage), (unsigned long long)available, n(LogDrops)]];
            }
        }
        const auto progress = display.Next(host->_deliveredImages.load(std::memory_order_relaxed),
            host->_metalObserved.load(std::memory_order_relaxed), frames != previous, paused);
        // Keep at most one ping queued even if UIKit is completely blocked.
        if (!paused) {
            unsigned age;
            @synchronized (AzaharEmulator.class) {
                if (sCurrentEmulator != host || host->_playSession != session ||
                    !host->_gameplayMonitoring.load() || host->_stopping.load()) return;
                age = host->_uiProbeAge.fetch_add(1);
            }
            if (age == 0) {
                dispatch_async(dispatch_get_main_queue(), ^{
                    AzaharEmulator *current = weakHost;
                    if (!current) return;
                    unsigned acknowledged;
                    @synchronized (AzaharEmulator.class) {
                        if (sCurrentEmulator != current || current->_playSession != session ||
                            !current->_gameplayMonitoring.load() || current->_stopping.load()) return;
                        acknowledged = current->_uiProbeAge.exchange(0);
                        AZFlight::Put(current->_flight.record, AZFlight::UIAcknowledged,
                            AZFlight::Get(current->_flight.record, AZFlight::Watchdog));
                    }
                    if (acknowledged > 1)
                        [current writeDiagnostic:@"STALL27 main queue responded after delay"];
                });
            } else if (age == 1 || age % 5 == 0) {
                [host writeDiagnostic:@"STALL27 main queue has not acknowledged watchdog probe"];
            }
        }
        if ((count >= 2 && count % 2 == 0) || progress.Report()) {
            unsigned metalStage = 0;
            {
                std::unique_lock<std::mutex> lock(host->_jitBridgeMutex, std::try_to_lock);
                if (lock.owns_lock() && host->_vkPresentStage)
                    metalStage = host->_vkPresentStage();
            }
            if (progress.Report()) {
                [host writeDiagnostic:[NSString stringWithFormat:
                    @"STALL27 emulation advancing without display delivery for ~%u s; frames=%llu video=%llu CPUImages=%llu MetalAccepted=%u metalStage=%u",
                    progress.misses*2, (unsigned long long)frames, (unsigned long long)videos,
                    (unsigned long long)progress.images, progress.presents, metalStage]];
            } else {
                [host writeDiagnostic:[NSString stringWithFormat:
                    @"STALL27 no completed retro_run for ~%u s; phase=%u metalStage=%u sliceSamples=%llu frames=%llu video=%llu videoDelta=%llu paused=%d",
                    count*2, phase, metalStage, (unsigned long long)host->_completedSlices.load(),
                    (unsigned long long)frames, (unsigned long long)videos,
                    (unsigned long long)(videos-previousVideos), (int)paused]];
            }
            AZFlight::Put(host->_flight.record, AZFlight::WatchdogPhase, 4);
            [host recordShaderStatus];
            [host recordGPUStatus];
            [host recordJITStatus];
        } else if (display.misses >= 2 && !progress.misses) {
            [host writeDiagnostic:@"STALL27 display delivery resumed or observation interrupted"];
        } else if (!stuck && misses >= 2) {
            [host writeDiagnostic:@"STALL27 worker progress resumed or session paused"];
        }
        AZFlight::Put(host->_flight.record, AZFlight::WatchdogPhase, 0);
        if (!host->_gpuFailureReported.load())
            [host scheduleGameplayCheck:session frames:frames videos:videos misses:count display:progress];
    });
}

- (void)setGameplayPhase:(unsigned)phase {
    _gameplayPhase.store(phase, std::memory_order_relaxed);
    AZFlight::Put(_flight.record, AZFlight::FramePhase,
                  AZFlight::Frame(_returnedFrames.load(std::memory_order_relaxed), phase));
}

- (void)recordThermalState:(NSString *)reason {
    NSProcessInfoThermalState state = NSProcessInfo.processInfo.thermalState;
    NSString *name = @"unknown";
    switch (state) {
        case NSProcessInfoThermalStateNominal: name = @"nominal"; break;
        case NSProcessInfoThermalStateFair: name = @"fair"; break;
        case NSProcessInfoThermalStateSerious: name = @"serious"; break;
        case NSProcessInfoThermalStateCritical: name = @"critical"; break;
        default: break;
    }
    [self writeDiagnostic:[NSString stringWithFormat:
        @"THERMAL27 state=%@ raw=%ld reason=%@ policy=observe-only temperatureC=unavailable",
        name, (long)state, reason]];
}

- (void)runLoadedGame {
    struct retro_system_av_info av = {};
    _getAVInfo(&av);
    const double fpsTarget = std::isfinite(av.timing.fps) && av.timing.fps >= 1 && av.timing.fps <= 240 ? av.timing.fps : 60.0;
    const auto framePeriod = std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(1.0 / fpsTarget));
    uint64_t audioEpoch = UINT64_MAX;
    auto nextFrame = std::chrono::steady_clock::now();
    auto fpsWindow = nextFrame;
    auto lastThermalSample = nextFrame;
    auto lastThermalState = NSProcessInfo.processInfo.thermalState;
    [self recordThermalState:@"game-start"];
    unsigned frameCount = 0;
    unsigned startupFrames = 0;
    auto performanceWindow = nextFrame;
    unsigned emulatedFrames = 0;
    auto previousFrameEnd = nextFrame;
    std::vector<double> frameIntervals;
    frameIntervals.reserve(320);
    _readbackAttempts = 0;
    _readbackPending = 0;
    _readbackMilliseconds = 0;
    _metalAttempts = _metalSubmitted = 0;
    double coreRunMilliseconds = 0.0;
    uint64_t previousImages = 0;
    bool firstFrame = true;
    _nextBenchmarkScene = 0;
    uint64_t scene = 0;
    unsigned sampleWindow = 0;
    LibRetro::IOSBench::Counters baseline{};
    bool haveSample = false;
    auto sampleCPU = [self](LibRetro::IOSBench::Counters& out) {
        if (!self->_benchmark(&out)) return false;
        if (out.jit) {
            std::uint64_t counters[9]{};
            if (!self->_jitStatus || !self->_jitStatus(counters, 9)) return false;
            out.jit_returns = counters[2];
        }
        return true;
    };
    _returnedFrames.store(0);
    _videoCallbacks.store(0);
    _gameplayPhase.store(0);
    @synchronized (self) {
        _stateKey = {};
        _stateKey.build = [[NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleVersion"] longLongValue];
        _stateReady.store(_stateIdentity(&_stateKey.title, &_stateKey.code) && _stateKey.Valid(1));
    }
    _gameplayMonitoring.store(true);
    _audioEpoch.fetch_add(1);
    _audioSessionRunning.store(true);
    const LibRetro::DisplayProgress initialDisplay{};
    [self scheduleGameplayCheck:_playSession frames:0 videos:0 misses:0 display:initialDisplay];
    if (_jitEnabled) {
        _waitingForFirstFrame.store(true);
        [self scheduleFirstFrameCheckForSession:_playSession started:nextFrame previousSlices:0 initial:YES];
    }
    while (!_stopping.load()) {
        const auto thermalNow = std::chrono::steady_clock::now();
        if (thermalNow - lastThermalSample >= std::chrono::seconds(5)) {
            const auto state = NSProcessInfo.processInfo.thermalState;
            [self recordThermalState:state == lastThermalState ? @"periodic" : @"changed"];
            lastThermalState = state;
            lastThermalSample = thermalNow;
        }
        const auto epoch = _audioEpoch.load();
        if (audioEpoch != epoch) {
            audioEpoch = epoch;
            haveSample = false;
            scene = 0;
            sampleWindow = 0;
            _metalProgress.Reset();
            // Worker-side catch-up if the main-thread lifecycle call could not
            // acquire the dylib lifetime mutex. Only this worker unloads it.
            if (_vkSuspendPresentation) _vkSuspendPresentation(_paused.load());
            const double rate = av.timing.sample_rate;
            dispatch_async(_audioControlQueue, ^{
                [self updateAudioForSampleRate:rate epoch:epoch retries:3];
            });
            nextFrame = fpsWindow = performanceWindow = std::chrono::steady_clock::now();
            previousFrameEnd = performanceWindow;
            frameIntervals.clear();
            frameCount = emulatedFrames = 0;
            coreRunMilliseconds = 0;
            _readbackAttempts = 0;
            _readbackPending = 0;
            _readbackMilliseconds = 0;
            _metalAttempts = _metalSubmitted = 0;
            previousImages = _deliveredImages.load();
        }
        if (_stateRequest.load()) {
            @autoreleasepool { [self processStateRequest]; }
            continue;
        }
        if (_paused.load()) {
            _metalProgress.Reset();
            if (!_pauseAcknowledged.exchange(true))
                [self writeDiagnostic:@"LIFECYCLE pause acknowledged by emulation worker"];
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }
        const bool resumed = _pauseAcknowledged.exchange(false);
        if (resumed) [self writeDiagnostic:@"LIFECYCLE resumed emulation worker"];
        if (_latePermission.armed) {
            @autoreleasepool { [self checkLateJIT:resumed]; }
            if (_paused.load() || _stopping.load()) continue;
        }
        if (!firstFrame && !haveSample) {
            scene = _nextBenchmarkScene;
            haveSample = sampleCPU(baseline);
            if (haveSample) _nextBenchmarkScene = 0;
        }
        const auto runStarted = std::chrono::steady_clock::now();
        _runBeganNs.store(AZFlight::ClockNs(), std::memory_order_release);
        [self setGameplayPhase:1];
        @autoreleasepool {
            _runFrame();
            [self setGameplayPhase:5]; // Core returned; autorelease pool still draining.
        }
        _runBeganNs.store(0, std::memory_order_release);
        const auto runUs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - runStarted).count());
        if (runUs > AZFlight::Get(_flight.record, AZFlight::LongestRunUs))
            AZFlight::Put(_flight.record, AZFlight::LongestRunUs, runUs);
        if (runUs >= 1000000) [self writeDiagnostic:[NSString stringWithFormat:
            @"STALL27 returned frame=%llu elapsedUs=%llu availableMiB=%llu",
            (unsigned long long)_returnedFrames.load(), (unsigned long long)runUs,
            (unsigned long long)(os_proc_available_memory() >> 20)]];
        _returnedFrames.fetch_add(1, std::memory_order_relaxed);
        [self setGameplayPhase:0];
        if (_coreEnded) {
            NSString *error = _coreError;
            if (!_stopping.load()) {
                if (error) {
                    dispatch_async(dispatch_get_main_queue(), ^{
                        [self.delegate azaharEmulatorDidFail:error];
                    });
                } else {
                    [self reportJITStage:@"Game requested shutdown"];
                    dispatch_async(dispatch_get_main_queue(), ^{
                        id<AzaharEmulatorDelegate> delegate = self.delegate;
                        if ([delegate respondsToSelector:@selector(azaharEmulatorDidRequestShutdown:)])
                            [delegate azaharEmulatorDidRequestShutdown:self];
                    });
                }
                [self stop];
            }
            break;
        }
        // A worker can accept a drawable after the last video callback.
        if (_metalActive && _vkPresentedCount)
            [self acceptMetalPresentations:_vkPresentedCount()];
        const auto now = std::chrono::steady_clock::now();
        if (_stopping.load() || LibRetro::CheckReadback(_readbackFailures, _receivedFirstVideo) !=
                                LibRetro::ReadbackRecovery::Continue) break;
        if (_paused.load() || audioEpoch != _audioEpoch.load()) continue;
        ++frameCount;
        const double coreRunMs =
            std::chrono::duration<double, std::milli>(now - runStarted).count();
        if (firstFrame && _receivedFirstVideo) {
            firstFrame = false;
            haveSample = sampleCPU(baseline);
            [self markBoot:@"playing"];
            previousFrameEnd = performanceWindow = now;
            previousImages = _deliveredImages.load(std::memory_order_relaxed);
            [self reportJITStage:@"7/7 First video frame received or submitted; measuring emulation FPS"];
        } else if (!firstFrame) {
            if (_bootMarker && ++startupFrames >= 1200 &&
                (_metalObserved.load() || _deliveredImages.load())) {
                [self finishBoot];
                [self writeDiagnostic:@"BOOT27 startup complete"];
            }
            ++emulatedFrames;
            coreRunMilliseconds += coreRunMs;
            frameIntervals.push_back(std::chrono::duration<double, std::milli>(now - previousFrameEnd).count());
            previousFrameEnd = now;
            const double seconds = std::chrono::duration<double>(now - performanceWindow).count();
            if (seconds >= 5.0) {
                const auto images = _deliveredImages.load(std::memory_order_relaxed);
                // Nearest-rank p95 of emulated frame intervals, including frame pacing.
                auto p95 = frameIntervals.end() - 1 - frameIntervals.size() / 20;
                std::nth_element(frameIntervals.begin(), p95, frameIntervals.end());
                [self writeDiagnostic:[NSString stringWithFormat:
                    @"Performance: %.1f emulated FPS, %.1f CPU images/s delivered to view over %.1fs; mean retro_run %.1f ms; p95 emulated frame interval %.1f ms; backend=%@ requested=%@ presentation=%@ cpuJITReady=%d guestJITObserved=%d jitMode=%@ shaderJITRequested=%@ gpuShaderOptimize=%@ resolutionRequested=%@ deepProfile=%@",
                    emulatedFrames / seconds, (images - previousImages) / seconds, seconds,
                    coreRunMilliseconds / emulatedFrames, *p95,
                    _vkInterface ? @"Vulkan-interface" : @"no-Vulkan-interface",
                    self.launchOptions[@"citra_graphics_api"] ?: @"unknown",
                    _metalActive ? (self.launchOptions[@"AzaharPresentation"] ?: @"Metal") :
                        (_vkInterface ? @"CPU-readback" : @"software-video"),
                    (int)_jitEnabled.load(), (int)_guestRan.load(),
                    self.launchOptions[@"AzaharJITSpeed"] ?: @"unknown",
                    self.launchOptions[@"AzaharShaderJIT"] ?: @"off",
                    self.launchOptions[@"AzaharVulkanShaderOptimize"] ?: @"off",
                    self.launchOptions[@"citra_resolution_factor"] ?: @"unknown",
                    self.launchOptions[@"AzaharDeepProfile"] ?: @"off"]];
                LibRetro::IOSBench::Counters endSample{};
                const bool sampleOK = sampleCPU(endSample);
                if (haveSample && sampleOK) {
                    const auto w = LibRetro::IOSBench::Measure(baseline, endSample);
                    const auto peak = *std::max_element(frameIntervals.begin(), frameIntervals.end());
                    [self writeDiagnostic:[NSString stringWithFormat:
                        @"BENCH27 scene=%016llx window=%u valid=%d cpu=%s pack=%d stale=%d jit_returns=%llu native_ticks=%llu fallback_ticks=%llu game_frames=%llu guest_us=%llu wall_ms=%.3f game_fps=%.2f speed_pct=%.2f p95_ms=%.2f max_ms=%.2f thermal=%ld recovery=%d",
                        (unsigned long long)scene, ++sampleWindow, (int)w.valid, w.cpu,
                        (int)endSample.pack, (int)endSample.stale,
                        (unsigned long long)w.jit_returns, (unsigned long long)w.native,
                        (unsigned long long)w.fallback, (unsigned long long)w.frames,
                        (unsigned long long)w.guest_us, seconds * 1000.0,
                        (double)w.frames / seconds, (double)w.guest_us / (seconds * 1e4),
                        *p95, peak, (long)lastThermalState, (int)_recoveringBoot]];
                }
                baseline = endSample;
                haveSample = sampleOK;
                frameIntervals.clear();
                if (_readbackAttempts) {
                    [self writeDiagnostic:[NSString stringWithFormat:
                        @"MoltenVK readback: %u calls, %u pending, mean %.2f ms per call",
                        _readbackAttempts, _readbackPending, _readbackMilliseconds / _readbackAttempts]];
                }
                if (_metalAttempts) {
                    [self writeDiagnostic:[NSString stringWithFormat:
                        @"Metal surface: %u attempts, %u accepted queue presents (%.1f/s); not unique game frames or measured display scanout",
                        _metalAttempts, _metalSubmitted, _metalSubmitted / seconds]];
                    if (_vkTakePresentStats) {
                        AZPresentStats stats{};
                        _vkTakePresentStats(&stats);
                        [self writeDiagnostic:[NSString stringWithFormat:
                            @"METAL27 scheduled=%u busy=%u noSlot=%u acquireOnly=%u retries=%u exhausted=%u",
                            stats.scheduled, stats.busy, stats.no_slot, stats.requested,
                            stats.retries, stats.exhausted]];
                    }
                }
                if (_jitEnabled) [self recordJITStatus];
                if (_vkRequested) {
                    [self recordShaderStatus];
                    [self recordGPUStatus];
                }
                _metalAttempts = _metalSubmitted = 0;
                _readbackAttempts = 0;
                _readbackPending = 0;
                _readbackMilliseconds = 0;
                performanceWindow = now;
                emulatedFrames = 0;
                coreRunMilliseconds = 0.0;
                previousImages = images;
            }
        }
        double elapsed = std::chrono::duration<double>(now - fpsWindow).count();
        if (elapsed >= 1.0) {
            if (_receivedFirstVideo) {
                double fps = frameCount / elapsed;
                BOOL executedJIT = _guestRan.load();
                dispatch_async(dispatch_get_main_queue(), ^{
                    [self.delegate azaharEmulatorDidMeasureFPS:fps
                                                    jitActive:executedJIT];
                });
            }
            fpsWindow = now;
            frameCount = 0;
        }
        nextFrame += framePeriod;
        if (nextFrame < now) nextFrame = now;
        std::this_thread::sleep_until(nextFrame);
    }
    [self recordThermalState:@"game-end"];
    _audioSessionRunning.store(false);
    _audioEpoch.fetch_add(1);
    _gameplayMonitoring.store(false);
    _gameplayPhase.store(0);
    _waitingForFirstFrame.store(false);
}

- (BOOL)handleEnvironment:(unsigned)command data:(void *)data {
    switch (command) {
        case LibRetro::SetGameTitle: {
            if (!data) return NO;
            const auto programID = *static_cast<const uint64_t*>(data);
            NSMutableDictionary *options = [self.launchOptions mutableCopy];
            const unsigned requested = static_cast<unsigned>([options[@"citra_resolution_factor"] intValue]);
            const auto plan = LibRetro::IOSGame::Select(programID, requested,
                [options[@"AzaharGameTuning"] isEqual:@"on"],
                [options[@"AzaharCompactStartup"] isEqual:@"on"], _recoveringBoot);
            options[@"AzaharDrawPaths"] = @(plan.paths).stringValue;
            options[@"AzaharGpuDepth"] = @(plan.depth).stringValue;
            options[@"AzaharCompilerLimit"] = @(plan.compilers).stringValue;
            options[@"AzaharPipelineBias"] =
                (plan.paths & LibRetro::IOSGame::StreamFeedback) ? @"on" : @"off";
            @synchronized (self) { _gameOptions = [options copy]; }
            [self writeDiagnostic:[NSString stringWithFormat:
                @"PROFILE27 game=%s requested=%u scale=%u depth=%u compilerLimit=%u paths=%u recovery=%d",
                plan.title ?: "default", requested, plan.scale, plan.depth, plan.compilers,
                plan.paths, (int)_recoveringBoot]];
            return YES;
        }
        case LibRetro::EndGameSession: {
            if (!data) return NO;
            const char *error = static_cast<const LibRetro::SessionEnd *>(data)->error;
            _coreEnded = YES;
            if (error) _coreError = [NSString stringWithUTF8String:error] ?: @"Unknown core error";
            NSString *detail = _coreError ?: @"guest requested shutdown";
            [self writeDiagnostic:[@"CORE27 session ending: " stringByAppendingString:detail]];
            return YES;
        }
        case LibRetro::GetStopRequested:
            if (!data) return NO;
            *static_cast<bool *>(data) = _stopping.load();
            return YES;
        case LibRetro::GetAcceptedVideoFrame:
            if (!data) return NO;
            *static_cast<bool *>(data) = _receivedFirstVideo;
            return YES;
        case LibRetro::GetSliceControl:
            if (!data) return NO;
            *static_cast<LibRetro::SliceControl *>(data) =
                {&_stopping, &_paused, &_waitingForFirstFrame, &_completedSlices};
            return YES;
        case LibRetro::GetFrameStopCallback:
            if (!data) return NO;
            *static_cast<LibRetro::FrameStopCallback *>(data) = AzaharShouldStop;
            return YES;
        case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
            if (!data) return NO;
            *(const char **)data = _systemDirectory.UTF8String;
            return YES;
        case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
            if (!data) return NO;
            *(const char **)data = _saveDirectory.UTF8String;
            return YES;
        case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
            if (!data) return NO;
            ((retro_log_callback *)data)->log = AzaharLog;
            return YES;
        case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
            return data && *(const retro_pixel_format *)data == RETRO_PIXEL_FORMAT_XRGB8888;
        case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION:
            if (!data) return NO;
            *(unsigned *)data = 0; // Legacy options; use the core's defaults.
            return YES;
        case RETRO_ENVIRONMENT_GET_VARIABLE: {
            auto *variable = static_cast<retro_variable *>(data);
            if (!variable || !variable->key) return NO;
            NSString *key = [NSString stringWithUTF8String:variable->key];
            NSString *value = key ? self.launchOptions[key] : nil;
            // The touchscreen supplies the stylus independently of the C-Stick.
            if ([key isEqual:@"citra_analog_function"]) value = @"c_stick";
            variable->value = value.UTF8String;
            return value != nil;
        }
        case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
            if (!data) return NO;
            *(bool *)data = false;
            return YES;
        case RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER:
            if (!data) return NO;
            *(retro_hw_context_type *)data =
                [self.launchOptions[@"citra_graphics_api"] isEqualToString:@"Vulkan"]
                    ? RETRO_HW_CONTEXT_VULKAN : RETRO_HW_CONTEXT_NONE;
            return YES;
        case RETRO_ENVIRONMENT_SET_HW_RENDER:
            if (!data) return NO;
            if (static_cast<retro_hw_render_callback *>(data)->context_type !=
                RETRO_HW_CONTEXT_VULKAN) return NO;
            if (![self.launchOptions[@"citra_graphics_api"] isEqualToString:@"Vulkan"]) return NO;
            _vkRenderCallback = *static_cast<retro_hw_render_callback *>(data);
            _vkRequested = true;
            return _vkStart && _vkReadback;
        case RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE:
            if (!data || !_vkRequested) return NO;
            // LibRetro passes the static negotiation struct directly as data.
            _vkNegotiation = data;
            return YES;
        case RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE:
            if (!data || !_vkInterface) return NO;
            *static_cast<void **>(data) = _vkInterface;
            return YES;
        case RETRO_ENVIRONMENT_GET_JIT_CAPABLE:
            if (!data) return NO;
            // Only report JIT after external debugger + dual mapping preflight.
            *(bool *)data = _jitEnabled;
            return YES;
        case RETRO_ENVIRONMENT_SET_MESSAGE:
            if (data) {
                const retro_message *message = (const retro_message *)data;
                if (message->msg) {
                    NSString *text = [NSString stringWithUTF8String:message->msg];
                    if ([text hasPrefix:@"JIT27TRACE "]) {
                        [self reportJITStage:text];
                    } else if ([text hasPrefix:@"SHADER27_PROGRESS "]) {
                        [self writeDiagnostic:text];
                        NSArray<NSString *> *counts = [[text substringFromIndex:[@"SHADER27_PROGRESS " length]] componentsSeparatedByString:@" "];
                        if (counts.count == 2) {
                            NSUInteger completed = (NSUInteger)MAX(0, counts[0].longLongValue);
                            NSUInteger total = (NSUInteger)MAX(0, counts[1].longLongValue);
                            dispatch_async(dispatch_get_main_queue(), ^{
                                id<AzaharEmulatorDelegate> delegate = self.delegate;
                                if (!self->_stopping.load() && [delegate respondsToSelector:@selector(azaharEmulator:didPrecompilePipelines:total:)]) {
                                    [delegate azaharEmulator:self didPrecompilePipelines:MIN(completed,total) total:total];
                                }
                            });
                        }
                    } else if ([text hasPrefix:@"SHADER27 "]) {
                        [self reportJITStage:[text substringFromIndex:9]];
                    } else if ([text hasPrefix:@"AOT27 "]) {
                        [self writeDiagnostic:text];
                        unsigned status = _nativeStatus.load();
                        if ([text hasPrefix:@"AOT27 status="])
                            status = [text hasPrefix:@"AOT27 status=ready "] ? 1 : 3;
                        else if ([text containsString:@"stale=1"]) status = 3;
                        else if ([text containsString:@"native_ticks="] &&
                                 ![text containsString:@"native_ticks=0 "]) status = 2;
                        if (_nativeStatus.exchange(status) != status)
                            dispatch_async(dispatch_get_main_queue(), ^{
                                [NSNotificationCenter.defaultCenter postNotificationName:@"AzaharSessionStatusChanged" object:nil];
                            });
                    } else if ([text hasPrefix:@"CPU27 backend="] || [text hasPrefix:@"NATIVE27 "]) {
                        [self writeDiagnostic:text];
                    } else if ([text hasPrefix:@"PERF27 "] || [text hasPrefix:@"SUPER27 "] ||
                               [text hasPrefix:@"SW27 "]) {
                        // Persist profiler and experimental renderer diagnostics without
                        // changing the frontend JIT lifecycle state.
                        [self writeDiagnostic:text];
                    } else if (text) {
                        BOOL changed;
                        @synchronized (self) {
                            changed = ![_lastMessage isEqualToString:text];
                            _lastMessage = text;
                        }
                        if (changed) [self writeDiagnostic:[@"CORE27 " stringByAppendingString:text]];
                    }
                }
            }
            return YES;
        case RETRO_ENVIRONMENT_SET_VARIABLES:
        case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
        case RETRO_ENVIRONMENT_SET_CONTROLLER_INFO:
        case RETRO_ENVIRONMENT_SET_GEOMETRY:
            return YES;
        default:
            return NO;
    }
}

- (void)pollInput {
    AZInput::Pad pad;
    for (GCController *controller in GCController.controllers) {
        GCExtendedGamepad *gamepad = controller.extendedGamepad;
        if (!gamepad) continue;
        pad = AZInput::ReadGamepad(gamepad);
        break;
    }
    _input.Poll(pad);
}

- (int16_t)inputStateForDevice:(unsigned)device index:(unsigned)index identifier:(unsigned)identifier {
    return _input.Read(device, index, identifier);
}

- (void)setButton:(unsigned)identifier pressed:(BOOL)pressed {
    _input.Button(identifier, pressed);
}

- (void)setInputEnabled:(BOOL)enabled { _input.Enable(enabled); }
- (void)setPointerX:(int16_t)x y:(int16_t)y pressed:(BOOL)down { _input.Touch({x, y, down != NO}); }
- (void)setCircleX:(int16_t)x y:(int16_t)y pressed:(BOOL)held { _input.Circle(x, y, held != NO); }

- (void)acceptMetalPresentations:(unsigned)total {
    const unsigned accepted = total - _metalObserved.load(std::memory_order_relaxed);
    if (!accepted) return;
    _metalObserved.store(total, std::memory_order_relaxed);
    _metalSubmitted += accepted;
    _metalProgress.Reset();
    _readbackFailures = 0;
    const unsigned width = _metalQueuedWidth, height = _metalQueuedHeight;
    if (!_receivedFirstVideo) {
        _receivedFirstVideo = YES;
        _waitingForFirstFrame.store(false);
        [self reportJITStage:[NSString stringWithFormat:
            @"First GPU-only Metal queue present accepted: %u x %u", width, height]];
    }
    if (_metalWidth != width || _metalHeight != height) {
        _metalWidth = width;
        _metalHeight = height;
        dispatch_async(dispatch_get_main_queue(), ^{
            id<AzaharEmulatorDelegate> delegate = self.delegate;
            if (!_stopping.load() &&
                [delegate respondsToSelector:@selector(azaharEmulatorDidPresentMetalFrameWidth:height:)])
                [delegate azaharEmulatorDidPresentMetalFrameWidth:width height:height];
        });
    }
}

- (void)receiveVideo:(const void *)data width:(unsigned)width
               height:(unsigned)height pitch:(size_t)pitch {
    if (!data || width == 0 || height == 0 || width > 4096 || height > 4096 ||
        _stopping.load() || _paused.load()) return;
    const auto videoCount = _videoCallbacks.fetch_add(1, std::memory_order_relaxed) + 1;
    AZFlight::Put(_flight.record, AZFlight::VideoCount, videoCount);
    // Restore retro_run phase even on early returns from a video callback.
    struct VideoPhase {
        AzaharEmulator *host;
        const unsigned previous;
        AZFlight::Record *record;
        const uint64_t video;
        ~VideoPhase() {
            AZFlight::Put(record, AZFlight::VideoReturned, video);
            [host setGameplayPhase:previous];
        }
    } videoPhase{self, _gameplayPhase.load(std::memory_order_relaxed), _flight.record, videoCount};
    [self setGameplayPhase:4];
    const BOOL hardware = data == RETRO_HW_FRAME_BUFFER_VALID;
    if (hardware && _metalActive) {
        [self setGameplayPhase:2];
        if (_vkPresentedCount) [self acceptMetalPresentations:_vkPresentedCount()];
        CGSize size;
        BOOL landscape = NO;
        NSDictionary *options = nil;
        uint64_t revision;
        bool changed;
        @synchronized (self) {
            size = _metalDisplaySize;
            revision = _displayRevision;
            changed = revision != _cachedDisplayRevision ||
                      width != _cachedFrameWidth || height != _cachedFrameHeight;
            if (changed) {
                landscape = _displayLandscape;
                options = _displayOptions ?: _gameOptions;
            }
        }
        if (changed) {
            const auto geometry = AZMakeDisplayGeometry(CGSizeMake(width,height), size, landscape, options);
            _cachedRectCount = size.width >= 1 && size.height >= 1 ? geometry.count : 0;
            for (unsigned n=0; n<_cachedRectCount; ++n) {
                const CGRect src=geometry.source[n], dst=geometry.destination[n];
                float *r=_cachedPresentRects+n*8;
                r[0]=CGRectGetMinX(src); r[1]=CGRectGetMinY(src);
                r[2]=CGRectGetMaxX(src); r[3]=CGRectGetMaxY(src);
                r[4]=CGRectGetMinX(dst)/size.width; r[5]=CGRectGetMinY(dst)/size.height;
                r[6]=CGRectGetMaxX(dst)/size.width; r[7]=CGRectGetMaxY(dst)/size.height;
            }
            _cachedDisplayRevision = revision;
            _cachedFrameWidth = width;
            _cachedFrameHeight = height;
        }
        int result = 0;
        if (_cachedRectCount) {
            const auto observed = _metalObserved.load(std::memory_order_relaxed);
            ++_metalAttempts;
            result = _vkPresentFrame(width, height, (unsigned)std::lround(size.width),
                                     (unsigned)std::lround(size.height), _cachedPresentRects, _cachedRectCount);
            if (_vkPresentExtent) {
                unsigned surfaceWidth = 0, surfaceHeight = 0;
                _vkPresentExtent(&surfaceWidth, &surfaceHeight);
                if (surfaceWidth != _lastSurfaceWidth || surfaceHeight != _lastSurfaceHeight ||
                    !CGSizeEqualToSize(size, _lastRequestedSurface)) {
                    _lastSurfaceWidth = surfaceWidth;
                    _lastSurfaceHeight = surfaceHeight;
                    _lastRequestedSurface = size;
                    [self writeDiagnostic:[NSString stringWithFormat:
                        @"Metal resolution: core %ux%u; requested drawable %.0fx%.0f px; actual surface %ux%u px; status %d",
                        width, height, size.width, size.height, surfaceWidth, surfaceHeight, result]];
                }
            }
            if (result == 1) {
                _metalQueuedWidth = width;
                _metalQueuedHeight = height;
                if (!_vkPresentedCount)
                    [self acceptMetalPresentations:_metalObserved + 1];
            }
            if (_vkPresentedCount) [self acceptMetalPresentations:_vkPresentedCount()];
            if (result >= 0 && observed != _metalObserved.load(std::memory_order_relaxed)) return;
        } else if (_receivedFirstVideo && (size.width < 1 || size.height < 1)) {
            // Layout temporarily has no drawable. Resume Metal when a visible size is published.
            _metalProgress.Reset();
            return;
        }
        const auto action = _metalProgress.Poll(std::chrono::steady_clock::now(), result,
                                                _cachedRectCount != 0);
        if (action == AZMetalProgress::Action::Wait) return;
        if (action == AZMetalProgress::Action::ReportRetry) {
            [self writeDiagnostic:[NSString stringWithFormat:
                @"METAL27 retaining Metal after video gap result=%d attempts=%u",
                result, _metalProgress.Attempts()]];
            return;
        }
        unsigned stage = 0;
        {
            std::lock_guard<std::mutex> lock(_jitBridgeMutex);
            if (_vkPresentStage) stage = _vkPresentStage();
        }
        // A worker can finish between the callback and the timeout decision.
        if (result >= 0 && _vkPresentedCount) {
            [self acceptMetalPresentations:_vkPresentedCount()];
            if (!_metalProgress.Attempts()) return;
        }
        // The bridge performs the synchronized handoff. Its readback call
        // returns pending while shared-queue presentation is outstanding.
        _metalActive = false;
        [self reportJITStage:[NSString stringWithFormat:
            @"Metal surface unavailable or busy; requesting Vulkan CPU readback (stage=%u, attempts=%u, sharedQueue=%d, result=%d, geometry=%d)",
            stage, _metalProgress.Attempts(), (int)_sharedMetalQueue, result, (int)(_cachedRectCount != 0)]];
    }
    [self setGameplayPhase:4];
    if (_frameQueued.exchange(true)) return;
    bool rgba = false;
    if (hardware) {
        [self setGameplayPhase:3];
        const auto started = std::chrono::steady_clock::now();
        const void *gpuPixels = nullptr;
        int status = -1;
        if (_vkInterface && _vkReadbackFrame) {
            const bool async = ![self.launchOptions[@"AzaharVulkanReadback"] isEqual:@"sync"];
            status = _vkReadbackFrame(width, height, &gpuPixels, &pitch, &rgba, async);
        } else if (_vkReadback && _vkInterface) {
            status = _vkReadback(width, height, &gpuPixels, &pitch) ? 1 : -1;
        }
        ++_readbackAttempts;
        _readbackMilliseconds += std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - started).count();
        if (status == 0) {
            ++_readbackPending;
            _frameQueued.store(false);
            return;
        }
        data = status == 1 ? gpuPixels : nullptr;
        [self setGameplayPhase:4];
    }
    if (!data || pitch < width * 4 || pitch > 4096 * 4) {
        if (hardware) {
            if (_vkReadbackFailed && _vkReadbackFailed()) {
                _readbackFailures = 3;
                [self reportJITStage:@"MoltenVK GPU submission failed or fence timed out; leaving frame loop"];
            } else if (++_readbackFailures == 1) {
                [self reportJITStage:@"MoltenVK image readback failed"];
            }
        }
        _frameQueued.store(false);
        return;
    }
    _readbackFailures = 0;

    if (!_receivedFirstVideo) {
        _receivedFirstVideo = YES;
        // A returned retro_run() alone does not prove a video buffer arrived.
        _waitingForFirstFrame.store(false);
        [self reportJITStage:[NSString stringWithFormat:
            @"First %@ video buffer: %u x %u", hardware ? @"MoltenVK" : @"software", width, height]];
    }
    NSData *pixels = [NSData dataWithBytes:data length:pitch * height];
    dispatch_async(dispatch_get_main_queue(), ^{
        CGDataProviderRef provider = CGDataProviderCreateWithCFData((__bridge CFDataRef)pixels);
        CGColorSpaceRef colors = CGColorSpaceCreateDeviceRGB();
        CGImageRef frame = CGImageCreate(width, height, 8, 32, pitch,
            colors, rgba ? (kCGBitmapByteOrder32Big | kCGImageAlphaNoneSkipLast)
                         : (kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst),
            provider, NULL, false, kCGRenderingIntentDefault);
        if (frame) {
            UIImage *image = [UIImage imageWithCGImage:frame];
            id<AzaharEmulatorDelegate> delegate = self.delegate;
            if (delegate && !_stopping.load() && !_paused.load()) {
                [delegate azaharEmulatorDidRenderImage:image];
                if (_deliveredImages.fetch_add(1, std::memory_order_relaxed) == 0) {
                    [self reportJITStage:hardware ? @"First MoltenVK image delivered to the game view"
                                                  : @"First software image delivered to the game view"];
                }
            }
            CGImageRelease(frame);
        }
        CGColorSpaceRelease(colors);
        CGDataProviderRelease(provider);
        _frameQueued.store(false);
    });
}

- (BOOL)shouldStopAfterSlices:(uint64_t)slices {
    // Compatibility with cores that still query the callback.
    const LibRetro::SliceControl control{&_stopping, &_paused, &_waitingForFirstFrame,
                                        &_completedSlices};
    return control.Poll(slices);
}

- (void)requestJITHalt {
    if (_gpuFailureReported.load()) return;
    // Keep the dynamic library loaded throughout the optional C callback.
    BOOL sent = NO;
    {
        std::lock_guard<std::mutex> lock(_jitBridgeMutex);
        if (_requestJITHalt) {
            _requestJITHalt();
            sent = YES;
        }
    }
    [self reportJITStage:sent
        ? @"JIT27TRACE frontend halt bridge invoked"
        : @"JIT27TRACE halt skipped; core halt bridge is unavailable"];
}

- (void)stop {
    if (_stopping.exchange(true)) return;
    _stopStarted.store(AZFlight::ClockNs());
    _stateReady.store(false);
    _paused.store(false);
    _waitingForFirstFrame.store(false);
    _startupMonitoring.store(false);
    _input.Enable(false);
    _audioSessionRunning.store(false);
    _audioEpoch.fetch_add(1);
    {
        std::unique_lock<std::mutex> lock(_jitBridgeMutex, std::try_to_lock);
        if (lock.owns_lock() && _vkSuspendPresentation) _vkSuspendPresentation(true);
    }
    [self scheduleShutdownCheck:_playSession elapsed:5];
    // Prefer cooperative exit; only interrupt a genuinely delayed worker.
    // Keep the bridge/library lifetime protected and never block UIKit.
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        [self writeDiagnostic:@"LIFECYCLE stop requested; waiting for cooperative exit"];
    });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC),
                   dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        if (self->_stopping.load() && self->_shutdownPhase.load() == 0 &&
            self->_gameplayPhase.load() == 1 && !self->_pauseAcknowledged.load())
            [self requestJITHalt];
    });
}

@end
