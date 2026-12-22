// Copyright 2016-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <csignal>
#include <cstring>
#ifdef IOS
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <string_view>
#include "citra_libretro/environment.h"
#include "citra_libretro/ios_flight_recorder.h"
#include "citra_libretro/ios_perf_profile.h"
#include "core/arm/dynarmic/ios_jit_budget.h"
#include "core/arm/dynarmic/ios_jit_microbench.h"
#include "core/arm/dynarmic/ios_jit_optimizations.h"
#include "core/arm/dynarmic/ios_jit_run_registry.h"
#include "core/arm/dynarmic/ios_leaf_ir.h"
#endif
#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/optimization_flags.h>
#include "common/assert.h"
#include "common/microprofile.h"
#include "core/arm/dynarmic/arm_dynarmic.h"
#include "core/arm/dynarmic/arm_dynarmic_cp15.h"
#include "core/arm/dynarmic/arm_exclusive_monitor.h"
#include "core/arm/dynarmic/arm_tick_counts.h"
#include "core/arm/exception_handler.h"
#include "core/core.h"
#include "core/core_timing.h"
#ifdef ENABLE_GDBSTUB
#include "core/gdbstub/gdbstub.h"
#endif
#include "core/hle/kernel/svc.h"
#include "core/memory.h"

#ifndef SIGILL
constexpr u32 SIGILL = 4;
#endif

#ifndef SIGTRAP
constexpr u32 SIGTRAP = 5;
#endif

#if defined(IOS) && defined(__APPLE__) && defined(__aarch64__)
// Registered once per frontend session, before any Dynarmic objects exist.
// The executable mappings belong to the app and may outlive this core's CPU objects.
using AzaharPoolAcquire = bool (*)(std::size_t, void**, void**);
using AzaharPoolRelease = void (*)(void*, void*, std::size_t);
static AzaharPoolAcquire gPoolAcquire = nullptr;
static AzaharPoolRelease gPoolRelease = nullptr;

extern "C" __attribute__((visibility("default"))) bool azahar_ios_jit_set_pool(
    AzaharPoolAcquire acquire, AzaharPoolRelease release) {
    if (!acquire || !release) {
        return false;
    }
    gPoolAcquire = acquire;
    gPoolRelease = release;
    return true;
}

extern "C" int azahar_ios_jit_pool_acquire(std::size_t size, void** rx, void** rw) {
    if (!gPoolAcquire || !gPoolRelease) {
        return 0;
    }
    return gPoolAcquire(size, rx, rw) ? 1 : -1;
}

extern "C" void azahar_ios_jit_pool_release(void* rx, void* rw, std::size_t size) {
    if (gPoolRelease) {
        gPoolRelease(rx, rw, size);
    }
}
#endif

namespace Core {

#ifdef IOS
// Start tracing timer callbacks only when the first full guest JIT run begins.
// Single-step uses a separate code path and isn't representative here.
static std::atomic<bool> gAzaharJITFullRunStarted{false};
static std::atomic<unsigned> gAzaharJITRunCount{0};
static std::atomic<bool> gAzaharJITStartupProbesComplete{false};
// Set once when creating the core's JITs; read without allocating on hot runs.
static std::atomic<bool> gAzaharJITFastDispatch{false};
// Opt-in experiment: skip the obsolete startup probes after the host spinlock fix.
static std::atomic<bool> gAzaharJITTurboStartup{false};
static std::atomic<bool> gAzaharJITHyper{false};
// Set immediately before a JIT Run on the same emulation thread. Dynarmic's
// GetTicksRemaining callback reads this limit inside the generated prelude.
static thread_local std::uint64_t gAzaharJITBudgetCap = 64;
// Sample once per guest execution slice rather than on every timer query.
static thread_local bool gAzaharJITBudgetActive = false;
static thread_local bool gAzaharJITProfileRun = false;
static std::atomic<bool> gAzaharVideoStarted{false};

// Lock-free watchdog observation: no inspection of mutable JIT state from
// the frontend. Cache counters are updated only when emitting/clearing code.
static std::atomic<AZFlight::Record*> gFlightRecord{nullptr};
extern "C" __attribute__((visibility("default"))) void azahar_ios_jit_set_flight(
    AZFlight::Record* record) {
    gFlightRecord.store(record, std::memory_order_relaxed);
}
static void FlightJit(unsigned core, u32 pc, bool active) {
    if (core < 4)
        AZFlight::Put(gFlightRecord.load(std::memory_order_relaxed),
                      static_cast<AZFlight::Slot>(AZFlight::JitCore0 + core),
                      AZFlight::Jit(pc, active));
}
static void FlightBudget() {
    AZFlight::Put(gFlightRecord.load(std::memory_order_relaxed), AZFlight::JitBudget,
                  gAzaharJITBudgetCap);
}

static IOSJitRunRegistry<Dynarmic::A32::Jit> gJITRuns;
static std::atomic<std::uint64_t> gJITLastCore{0}, gJITLastPC{0};
static std::atomic<std::uint64_t> gJITCompiled{0}, gJITCleared{0};
static std::atomic<std::uint64_t> gJITCacheUsed{0}, gJITCacheCapacity{0};

static void AzaharCacheEvent(std::size_t used, std::size_t capacity, bool cleared) {
    (cleared ? gJITCleared : gJITCompiled).fetch_add(1, std::memory_order_relaxed);
    gJITCacheUsed.store(used, std::memory_order_relaxed);
    gJITCacheCapacity.store(capacity, std::memory_order_relaxed);
}

template <typename Config>
static void ConfigureAzaharCacheEvent(Config& config) {
    if constexpr (requires(Config c) { c.azahar_cache_event; }) {
        config.azahar_cache_event = AzaharCacheEvent;
    }
}

extern "C" __attribute__((visibility("default"))) bool azahar_ios_jit_status(std::uint64_t* values,
                                                                             std::size_t count) {
    if (!values || count < 9)
        return false;
    gJITRuns.ReadCounters(values);
    values[3] = gJITLastCore.load(std::memory_order_relaxed);
    values[4] = gJITLastPC.load(std::memory_order_relaxed);
    values[5] = gJITCompiled.load(std::memory_order_relaxed);
    values[6] = gJITCleared.load(std::memory_order_relaxed);
    values[7] = gJITCacheUsed.load(std::memory_order_relaxed);
    values[8] = gJITCacheCapacity.load(std::memory_order_relaxed);
    return true;
}

static bool AzaharVideoStarted() {
    if (gAzaharVideoStarted.load(std::memory_order_relaxed))
        return true;
    if (!LibRetro::HasSubmittedSoftwareFrame())
        return false;
    gAzaharVideoStarted.store(true, std::memory_order_relaxed);
    return true;
}

class AzaharScopedJITRun final {
public:
    explicit AzaharScopedJITRun(Dynarmic::A32::Jit* current, unsigned core = 0, u32 pc = 0)
        : current(current), previous_profile(gAzaharJITProfileRun), core(core), pc(pc) {
        FlightJit(core, pc, true);
        gAzaharJITProfileRun = AzaharProfile::Enabled();
        gJITLastCore.store(core, std::memory_order_relaxed);
        gJITLastPC.store(pc, std::memory_order_relaxed);
        gJITRuns.Enter(current);
    }
    ~AzaharScopedJITRun() {
        gJITRuns.Leave(current);
        gAzaharJITProfileRun = previous_profile;
        FlightJit(core, pc, false);
    }
    AzaharScopedJITRun(const AzaharScopedJITRun&) = delete;
    AzaharScopedJITRun& operator=(const AzaharScopedJITRun&) = delete;

private:
    Dynarmic::A32::Jit* current;
    bool previous_profile;
    unsigned core;
    u32 pc;
};
void AzaharRequestRunningJITToHalt() {
    const auto active = static_cast<unsigned>(gJITRuns.HaltAll());
    // Report after releasing the lock (frontend callback acquires ObjC locks).
    char message[128];
    std::snprintf(message, sizeof(message), "JIT27TRACE host halt request delivered active_jits=%u",
                  active);
    LibRetro::DisplayMessage(message);
}
#endif

class DynarmicUserCallbacks final : public Dynarmic::A32::UserCallbacks {
public:
    explicit DynarmicUserCallbacks(ARM_Dynarmic& parent)
        : parent(parent), svc_context(parent.system), memory(parent.memory) {}
    ~DynarmicUserCallbacks() = default;

#ifdef IOS
    const bool native_leaves = LibRetro::FetchVariable("AzaharNativeLeaves", "off") == "on";
    unsigned translated_leaves{};

    bool PreCodeReadHook(bool thumb, VAddr pc, Dynarmic::A32::IREmitter& ir) override {
        if (thumb || !native_leaves)
            return true;
        const auto table = memory.GetCurrentPageTable();
        if (!table)
            return true;
        const auto words =
            Core::NativeLeaf::Emit(ir, *this, pc, table->GetPointerArray()[pc >> 12]);
        if (!words)
            return true;
        ++translated_leaves;
        if ((translated_leaves & (translated_leaves - 1)) == 0) {
            char message[128];
            std::snprintf(message, sizeof(message),
                          "[rb-perf] native leaves core=%u translated=%u last_words=%u",
                          parent.GetID(), translated_leaves, words);
            LibRetro::DisplayMessage(message);
        }
        return false;
    }
#endif

    std::optional<std::uint32_t> MemoryReadCode(VAddr vaddr) override {
#ifdef IOS
        if (gAzaharJITProfileRun)
            ++AzaharProfile::guest_code_fetches;
        // A code fetch identifies where translation has reached, even when Run()
        // has yet to return. Limit output to the first 12 page changes per core.
        const u32 page = vaddr >> 12;
        if (code_page_reports < 12 && page != last_code_page) {
            last_code_page = page;
            ++code_page_reports;
            char message[128];
            std::snprintf(message, sizeof(message), "JIT27TRACE code fetch core=%u addr=0x%08x",
                          parent.GetID(), vaddr);
            LibRetro::DisplayMessage(message);
        }
#endif
        const auto instruction = memory.Read32OrNullopt(vaddr);
#ifdef IOS
        if (instruction_reports < 16) {
            ++instruction_reports;
            char message[144];
            std::snprintf(message, sizeof(message),
                          "JIT27TRACE translate core=%u pc=0x%08x opcode=0x%08x valid=%u",
                          parent.GetID(), vaddr, instruction.value_or(0),
                          static_cast<unsigned>(instruction.has_value()));
            LibRetro::DisplayMessage(message);
        }
#endif
        return instruction;
    }

    std::uint8_t MemoryRead8(VAddr vaddr) override {
#ifdef IOS
        if (gAzaharJITProfileRun)
            ++AzaharProfile::guest_reads;
#endif
        return memory.Read8(vaddr);
    }
    std::uint16_t MemoryRead16(VAddr vaddr) override {
#ifdef IOS
        if (gAzaharJITProfileRun)
            ++AzaharProfile::guest_reads;
#endif
        return memory.Read16(vaddr);
    }
    std::uint32_t MemoryRead32(VAddr vaddr) override {
#ifdef IOS
        if (gAzaharJITProfileRun)
            ++AzaharProfile::guest_reads;
#endif
        return memory.Read32(vaddr);
    }
    std::uint64_t MemoryRead64(VAddr vaddr) override {
#ifdef IOS
        if (gAzaharJITProfileRun)
            ++AzaharProfile::guest_reads;
#endif
        return memory.Read64(vaddr);
    }

    void MemoryWrite8(VAddr vaddr, std::uint8_t value) override {
#ifdef IOS
        if (gAzaharJITProfileRun)
            ++AzaharProfile::guest_writes;
#endif
        memory.Write8(vaddr, value);
    }
    void MemoryWrite16(VAddr vaddr, std::uint16_t value) override {
#ifdef IOS
        if (gAzaharJITProfileRun)
            ++AzaharProfile::guest_writes;
#endif
        memory.Write16(vaddr, value);
    }
    void MemoryWrite32(VAddr vaddr, std::uint32_t value) override {
#ifdef IOS
        if (gAzaharJITProfileRun)
            ++AzaharProfile::guest_writes;
#endif
        memory.Write32(vaddr, value);
    }
    void MemoryWrite64(VAddr vaddr, std::uint64_t value) override {
#ifdef IOS
        if (gAzaharJITProfileRun)
            ++AzaharProfile::guest_writes;
#endif
        memory.Write64(vaddr, value);
    }

    bool MemoryWriteExclusive8(u32 vaddr, u8 value, u8 expected) override {
        return memory.WriteExclusive8(vaddr, value, expected);
    }
    bool MemoryWriteExclusive16(u32 vaddr, u16 value, u16 expected) override {
        return memory.WriteExclusive16(vaddr, value, expected);
    }
    bool MemoryWriteExclusive32(u32 vaddr, u32 value, u32 expected) override {
#ifdef IOS
        const bool trace = exclusive_reports < 8;
        if (trace) {
            ++exclusive_reports;
            char message[128];
            std::snprintf(message, sizeof(message),
                          "JIT27TRACE STREX callback core=%u addr=0x%08x entered", parent.GetID(),
                          vaddr);
            LibRetro::DisplayMessage(message);
        }
#endif
        const bool result = memory.WriteExclusive32(vaddr, value, expected);
#ifdef IOS
        if (trace) {
            LibRetro::DisplayMessage(result ? "JIT27TRACE STREX callback success"
                                            : "JIT27TRACE STREX callback compare failed");
        }
#endif
        return result;
    }
    bool MemoryWriteExclusive64(u32 vaddr, u64 value, u64 expected) override {
        return memory.WriteExclusive64(vaddr, value, expected);
    }

    void InterpreterFallback(VAddr pc, std::size_t num_instructions) override {
        // Should never happen.
        UNREACHABLE_MSG("InterpreterFallback reached with pc = 0x{:08x}, code = 0x{:08x}, num = {}",
                        pc, MemoryReadCode(pc).value(), num_instructions);
    }

    void CallSVC(std::uint32_t swi) override {
#ifdef IOS
        const bool trace = svc_reports < 32;
        char message[128];
        if (trace) {
            ++svc_reports;
            std::snprintf(message, sizeof(message), "JIT27TRACE SVC 0x%02x core=%u entered", swi,
                          parent.GetID());
            LibRetro::DisplayMessage(message);
        }
#endif
#ifdef IOS
        {
            AzaharProfile::Scope svc_profile{AzaharProfile::Section::KernelSVC};
            svc_context.CallSVC(swi);
        }
#else
        svc_context.CallSVC(swi);
#endif
#ifdef IOS
        // A32's SVC terminal saves the next PC before invoking the callback
        // and checks for a halt afterwards. Yield to CoreTiming at this kernel
        // boundary rather than starting another guest block in the same Run.
        parent.PrepareReschedule();
        if (trace) {
            std::snprintf(message, sizeof(message), "JIT27TRACE SVC 0x%02x core=%u returned", swi,
                          parent.GetID());
            LibRetro::DisplayMessage(message);
        }
#endif
    }

    void ExceptionRaised(VAddr pc, Dynarmic::A32::Exception exception) override {
        switch (exception) {
        case Dynarmic::A32::Exception::UndefinedInstruction:
        case Dynarmic::A32::Exception::UnpredictableInstruction:
        case Dynarmic::A32::Exception::DecodeError:
        case Dynarmic::A32::Exception::NoExecuteFault:
            break;
        case Dynarmic::A32::Exception::Breakpoint:
#ifdef ENABLE_GDBSTUB
            if (GDBStub::IsConnected()) {
                parent.SetPC(pc);
                parent.ServeBreak(SIGTRAP);
                return;
            }
#endif
            break;
        case Dynarmic::A32::Exception::SendEvent:
        case Dynarmic::A32::Exception::SendEventLocal:
        case Dynarmic::A32::Exception::WaitForInterrupt:
        case Dynarmic::A32::Exception::WaitForEvent:
        case Dynarmic::A32::Exception::Yield:
        case Dynarmic::A32::Exception::PreloadData:
        case Dynarmic::A32::Exception::PreloadDataWithIntentToWrite:
        case Dynarmic::A32::Exception::PreloadInstruction:
            return;
        }

        static constexpr auto ExceptionToString = [](Dynarmic::A32::Exception e) -> std::string {
            switch (e) {
            case Dynarmic::A32::Exception::UndefinedInstruction:
                return "UndefinedInstruction";
            case Dynarmic::A32::Exception::UnpredictableInstruction:
                return "UnpredictableInstruction";
            case Dynarmic::A32::Exception::DecodeError:
                return "DecodeError";
            case Dynarmic::A32::Exception::NoExecuteFault:
                return "NoExecuteFault";
            case Dynarmic::A32::Exception::Breakpoint:
                return "Breakpoint";
            default:
                return fmt::format("Unknown({})", e);
            }
        };

        parent.SetPC(pc);
#ifdef ENABLE_GDBSTUB
        if (GDBStub::IsConnected()) {
            parent.ServeBreak(SIGILL);
        } else
#endif
        {
            Core::ExceptionType exc_type;
            switch (exception) {
            case Dynarmic::A32::Exception::UndefinedInstruction:
            case Dynarmic::A32::Exception::UnpredictableInstruction:
            case Dynarmic::A32::Exception::DecodeError:
            case Dynarmic::A32::Exception::NoExecuteFault:
                exc_type = Core::ExceptionType::UndefinedInstruction;
                break;
            case Dynarmic::A32::Exception::Breakpoint:
                exc_type = Core::ExceptionType::Break;
                break;
            default:
                exc_type = Core::ExceptionType::UndefinedInstruction;
                break;
            }
            Core::LogException(parent.system, exc_type);
        }
    }

    void AddTicks(std::uint64_t ticks) override {
#ifdef IOS
        if (gAzaharJITProfileRun)
            ++AzaharProfile::tick_commits;
#endif
        parent.GetTimer().AddTicks(ticks);
#ifdef IOS
        if (add_tick_reports < 3 && gAzaharJITFullRunStarted.load(std::memory_order_relaxed)) {
            ++add_tick_reports;
            char info[160];
            std::snprintf(info, sizeof(info), "JIT27TRACE AddTicks(%llu) core=%u remaining=%lld",
                          static_cast<unsigned long long>(ticks), parent.GetID(),
                          static_cast<long long>(parent.GetTimer().GetDowncount()));
            LibRetro::DisplayMessage(info);
        }
#endif
    }
    std::uint64_t GetTicksRemaining() override {
#ifdef IOS
        if (gAzaharJITProfileRun)
            ++AzaharProfile::tick_queries;
#endif
        const s64 ticks = parent.GetTimer().GetDowncount();
#ifdef IOS
        if (gAzaharJITBudgetActive) {
            // Adaptive diagnostic: the Run caller ramps the cap only after
            // previous short runs returned successfully. Keep this per-thread
            // so other emulator threads cannot overwrite the active budget.
            const auto limited = LimitJitBudget(ticks, gAzaharJITBudgetCap);
            if (remaining_tick_reports < 3) {
                ++remaining_tick_reports;
                char info[170];
                std::snprintf(info, sizeof(info),
                              "JIT27TRACE GetTicksRemaining core=%u original=%lld capped=%llu",
                              parent.GetID(), static_cast<long long>(ticks),
                              static_cast<unsigned long long>(limited));
                LibRetro::DisplayMessage(info);
            }
            return limited;
        }
#endif
        return static_cast<std::uint64_t>(ticks <= 0 ? 0 : ticks);
    }
    std::uint64_t GetTicksForCode(bool is_thumb, VAddr, std::uint32_t instruction) override {
        return Core::TicksForInstruction(is_thumb, instruction);
    }

#ifdef IOS
    u32 last_code_page = ~u32{0};
    unsigned code_page_reports = 0;
    unsigned instruction_reports = 0;
    unsigned exclusive_reports = 0;
    unsigned svc_reports = 0;
    unsigned add_tick_reports = 0;
    unsigned remaining_tick_reports = 0;
#endif
    ARM_Dynarmic& parent;
    Kernel::SVCContext svc_context;
    Memory::MemorySystem& memory;
};

ARM_Dynarmic::ARM_Dynarmic(Core::System& system_, Memory::MemorySystem& memory_, u32 core_id_,
                           std::shared_ptr<Core::Timing::Timer> timer_,
                           Core::ExclusiveMonitor& exclusive_monitor_,
                           const std::shared_ptr<Memory::PageTable>* initial_table)
    : ARM_Interface(core_id_, timer_), system(system_), memory(memory_),
      cb(std::make_unique<DynarmicUserCallbacks>(*this)),
      exclusive_monitor{dynamic_cast<Core::DynarmicExclusiveMonitor&>(exclusive_monitor_)} {
#ifdef IOS
    if (core_id_ == 0) {
        gAzaharJITRunCount.store(0, std::memory_order_relaxed);
        gAzaharJITStartupProbesComplete.store(false, std::memory_order_relaxed);
        gAzaharJITFastDispatch.store(false, std::memory_order_relaxed);
        gAzaharJITTurboStartup.store(false, std::memory_order_relaxed);
        gAzaharJITHyper.store(false, std::memory_order_relaxed);
        gAzaharJITFullRunStarted.store(false, std::memory_order_relaxed);
        gAzaharVideoStarted.store(false, std::memory_order_relaxed);
        gJITRuns.ResetCounters();
        for (auto* value : {&gJITLastCore, &gJITLastPC, &gJITCompiled, &gJITCleared, &gJITCacheUsed,
                            &gJITCacheCapacity}) {
            value->store(0, std::memory_order_relaxed);
        }
    }
#endif
    // A late JIT starts directly in this core's address space. Inactive
    // cores can still have a null table while another core is mapped.
    SetPageTable(initial_table ? *initial_table : memory.GetCurrentPageTable());
}

ARM_Dynarmic::~ARM_Dynarmic() = default;

MICROPROFILE_DEFINE(ARM_Jit, "ARM JIT", "ARM JIT", MP_RGB(255, 64, 64));

void ARM_Dynarmic::Run() {
    ASSERT(memory.GetCurrentPageTable() == current_page_table);
    MICROPROFILE_SCOPE(ARM_Jit);
#ifdef IOS
    AzaharProfile::Scope jit_profile{AzaharProfile::Section::DynarmicJIT};
#endif
    if (break_flag) [[unlikely]] {
        return;
    }

#ifdef IOS
#if defined(__APPLE__) && defined(__aarch64__)
    // Keep the selected page table alive and exclude cross-thread remaps until
    // native execution returns. Same-thread SVC/memory callbacks are recursive.
    auto fastmem_page_table = current_page_table;
    std::size_t groups = 0;
    auto fastmem_lock = fastmem_page_table ? fastmem_page_table->LockAndSyncIOSFastmem(groups)
                                           : std::unique_lock<std::recursive_mutex>{};
    if (groups) {
        char message[120];
        std::snprintf(message, sizeof(message),
                      "JIT27TRACE fastmem alias coverage: %zu host groups (%zu KiB)", groups,
                      groups * 16);
        LibRetro::DisplayMessage(message);
    }
#endif
    AzaharScopedJITRun active_jit{jit, GetID(), GetPC()};
    gAzaharJITBudgetActive = gAzaharJITFullRunStarted.load(std::memory_order_relaxed);
    if (gAzaharJITTurboStartup.load(std::memory_order_relaxed)) {
        // Experimental direct startup: maintain timer limits and the JIT halt
        // bridge. Only the obsolete instruction-by-instruction probes are skipped.
        const bool first_run = !gAzaharJITBudgetActive &&
                               !gAzaharJITFullRunStarted.exchange(true, std::memory_order_relaxed);
        gAzaharJITBudgetActive = true;
        const bool video_started = AzaharVideoStarted();
        gAzaharJITBudgetCap = gAzaharJITHyper.load(std::memory_order_relaxed)
                                  ? HyperJitCap(video_started)
                                  : PostStartupJitCap(video_started, true);
        FlightBudget();
        if (first_run)
            LibRetro::DisplayMessage("JIT27TRACE turbo first full Run entered");
        jit->Run();
        if (first_run)
            LibRetro::DisplayMessage("JIT27TRACE turbo first full Run returned");
        return;
    }
    if (gAzaharJITStartupProbesComplete.load(std::memory_order_relaxed)) {
        // After the proven startup workaround, use longer native JIT runs in
        // Fast Dispatch mode. Keep cycle counting and safe-exit requests active.
        // GetTicksRemaining still respects the scheduler's next event.
        const bool video_started = AzaharVideoStarted();
        gAzaharJITBudgetCap =
            gAzaharJITHyper.load(std::memory_order_relaxed)
                ? HyperJitCap(video_started)
                : PostStartupJitCap(video_started,
                                    gAzaharJITFastDispatch.load(std::memory_order_relaxed));
        FlightBudget();
        jit->Run();
        return;
    }
    // Build #16: one generated guest instruction returned, while the
    // first full Dynarmic::Run never returned. Step through several
    // hundred guest instructions first to determine whether this is
    // an individual instruction, core, or full-dispatch-loop failure.
    // Limit logs so the iPhone's Documents file stays manageable.
    constexpr unsigned kStepProbeCount = 512;
    const unsigned probe = gAzaharJITRunCount.fetch_add(1, std::memory_order_relaxed);
    const bool trace_probe =
        probe < 4 || probe == 15 || probe == 63 || probe == 255 || probe == kStepProbeCount - 1;
    if (probe < kStepProbeCount) {
        if (trace_probe) {
            char status[192];
            std::snprintf(status, sizeof(status),
                          "JIT27TRACE step %u/%u core=%u pc=0x%08x ticks=%lld entered", probe + 1,
                          kStepProbeCount, GetID(), jit->Regs()[15],
                          static_cast<long long>(GetTimer().GetDowncount()));
            LibRetro::DisplayMessage(status);
        }
        jit->Step();
        if (trace_probe) {
            char status[192];
            std::snprintf(status, sizeof(status),
                          "JIT27TRACE step %u/%u core=%u pc=0x%08x ticks=%lld returned", probe + 1,
                          kStepProbeCount, GetID(), jit->Regs()[15],
                          static_cast<long long>(GetTimer().GetDowncount()));
            LibRetro::DisplayMessage(status);
        }
        return;
    }
    // Build #26: full JIT run 80 consistently stalls; cross its boundary
    // using Dynarmic's separate ARM64 single-step recompiler path.
    constexpr unsigned kTargetRun = kStepProbeCount + 79;
    constexpr unsigned kTargetStepCount = 1024;
    if (probe >= kTargetRun && probe < kTargetRun + kTargetStepCount) {
        const unsigned n = probe - kTargetRun;
        // Step 32 returned, but step 64 was not reached on the iPhone.
        // Emit entry/exit around every instruction in that narrowed range.
        const bool trace =
            n < 64 || n == 127 || n == 255 || n == 511 || n == 767 || n == kTargetStepCount - 1;
        if (n == 0) {
            LibRetro::DisplayMessage(
                "JIT27TRACE run80 targeted single-step probe started; 1024 instructions");
        }
        if (trace) {
            char message[256];
            std::snprintf(message, sizeof(message),
                          "JIT27TRACE run80 step=%u/%u core=%u pc=0x%08x cpsr=0x%08x r0=0x%08x "
                          "r1=0x%08x lr=0x%08x ticks=%lld entered",
                          n + 1, kTargetStepCount, GetID(), GetPC(), GetCPSR(), GetReg(0),
                          GetReg(1), GetReg(14), static_cast<long long>(GetTimer().GetDowncount()));
            LibRetro::DisplayMessage(message);
        }
        const auto reason = jit->Step();
        if (trace) {
            char message[256];
            std::snprintf(message, sizeof(message),
                          "JIT27TRACE run80 step=%u/%u core=%u pc=0x%08x cpsr=0x%08x r0=0x%08x "
                          "r1=0x%08x lr=0x%08x ticks=%lld returned reason=0x%x",
                          n + 1, kTargetStepCount, GetID(), GetPC(), GetCPSR(), GetReg(0),
                          GetReg(1), GetReg(14), static_cast<long long>(GetTimer().GetDowncount()),
                          static_cast<unsigned>(reason));
            LibRetro::DisplayMessage(message);
        }
        if (n + 1 == kTargetStepCount) {
            gAzaharJITStartupProbesComplete.store(true, std::memory_order_relaxed);
            LibRetro::DisplayMessage(
                "JIT27TRACE run80 probe completed; gameplay budget after first software frame");
        }
        return;
    }
    bool trace_budget_stage = false;
    if (probe >= kStepProbeCount) {
        // Run 16 full JIT slices at each tested budget. If a later budget
        // freezes, the last "entered" trace identifies the failing stage.
        constexpr std::uint64_t kBudgets[] = {64, 256, 1024, 4096, 16384, 65536, 262144};
        constexpr unsigned kRunsPerStage = 16;
        const unsigned run_index = probe - kStepProbeCount;
        const unsigned stage_number = run_index / kRunsPerStage;
        constexpr unsigned kLastStage = sizeof(kBudgets) / sizeof(kBudgets[0]) - 1;
        const unsigned stage = stage_number > kLastStage ? kLastStage : stage_number;
        gAzaharJITBudgetCap = probe >= kTargetRun + kTargetStepCount ? 256 : kBudgets[stage];
        if (probe == kStepProbeCount) {
            gAzaharJITFullRunStarted.store(true, std::memory_order_release);
            gAzaharJITBudgetActive = true;
        }
        // Sample every run in the 16K stage: the previous black screen was
        // observed between its first return and the next stage marker.
        trace_budget_stage = stage_number <= kLastStage &&
                             (run_index % kRunsPerStage == 0 || gAzaharJITBudgetCap == 16384);
        if (trace_budget_stage) {
            char status[200];
            std::snprintf(status, sizeof(status),
                          "JIT27TRACE stage=%u run=%u core=%u pc=0x%08x r0=0x%08x r1=0x%08x "
                          "budget=%llu entered",
                          stage + 1, run_index + 1, GetID(), GetPC(), GetReg(0), GetReg(1),
                          static_cast<unsigned long long>(gAzaharJITBudgetCap));
            LibRetro::DisplayMessage(status);
        }
    }
#endif
#ifdef IOS
    const auto jit_halt_reason = jit->Run();
#else
    jit->Run();
#endif
#ifdef IOS
    if (probe == kStepProbeCount) {
        LibRetro::DisplayMessage("JIT27TRACE first full Dynarmic::Run returned");
    }
    if (trace_budget_stage) {
        char status[200];
        std::snprintf(
            status, sizeof(status),
            "JIT27TRACE run=%u core=%u pc=0x%08x r0=0x%08x r1=0x%08x returned reason=0x%x",
            probe - kStepProbeCount + 1, GetID(), GetPC(), GetReg(0), GetReg(1),
            static_cast<unsigned>(jit_halt_reason));
        LibRetro::DisplayMessage(status);
    }
#endif
}

void ARM_Dynarmic::Step() {
#ifdef IOS
    AzaharProfile::Scope jit_profile{AzaharProfile::Section::DynarmicJIT};
#endif
    if (break_flag) [[unlikely]] {
        return;
    }

#ifdef IOS
    static std::atomic<bool> log_first_step{true};
    const bool trace_first_step = log_first_step.exchange(false);
    if (trace_first_step) {
        LibRetro::DisplayMessage("JIT27TRACE Dynarmic::Step entered");
    }
#if defined(__APPLE__) && defined(__aarch64__)
    // Keep the selected page table alive and exclude cross-thread remaps until
    // native execution returns. Same-thread SVC/memory callbacks are recursive.
    auto fastmem_page_table = current_page_table;
    std::size_t groups = 0;
    auto fastmem_lock = fastmem_page_table ? fastmem_page_table->LockAndSyncIOSFastmem(groups)
                                           : std::unique_lock<std::recursive_mutex>{};
    if (groups) {
        char message[120];
        std::snprintf(message, sizeof(message),
                      "JIT27TRACE fastmem alias coverage: %zu host groups (%zu KiB)", groups,
                      groups * 16);
        LibRetro::DisplayMessage(message);
    }
#endif
    AzaharScopedJITRun active_step{jit, GetID(), GetPC()};
    gAzaharJITBudgetActive = gAzaharJITFullRunStarted.load(std::memory_order_relaxed);
#endif
    jit->Step();
#ifdef IOS
    if (trace_first_step) {
        LibRetro::DisplayMessage("JIT27TRACE Dynarmic::Step returned");
    }
#endif
}

void ARM_Dynarmic::SetPC(u32 pc) {
    jit->Regs()[15] = pc;
}

u32 ARM_Dynarmic::GetPC() const {
    return jit->Regs()[15];
}

u32 ARM_Dynarmic::GetReg(int index) const {
    return jit->Regs()[index];
}

void ARM_Dynarmic::SetReg(int index, u32 value) {
    jit->Regs()[index] = value;
}

u32 ARM_Dynarmic::GetVFPReg(int index) const {
    return jit->ExtRegs()[index];
}

void ARM_Dynarmic::SetVFPReg(int index, u32 value) {
    jit->ExtRegs()[index] = value;
}

u32 ARM_Dynarmic::GetVFPSystemReg(VFPSystemRegister reg) const {
    switch (reg) {
    case VFP_FPSCR:
        return jit->Fpscr();
    case VFP_FPEXC:
        return fpexc;
    default:
        UNREACHABLE_MSG("Unknown VFP system register: {}", reg);
    }

    return UINT_MAX;
}

void ARM_Dynarmic::SetVFPSystemReg(VFPSystemRegister reg, u32 value) {
    switch (reg) {
    case VFP_FPSCR:
        jit->SetFpscr(value);
        return;
    case VFP_FPEXC:
        fpexc = value;
        return;
    default:
        UNREACHABLE_MSG("Unknown VFP system register: {}", reg);
    }
}

u32 ARM_Dynarmic::GetCPSR() const {
    return jit->Cpsr();
}

void ARM_Dynarmic::SetCPSR(u32 cpsr) {
    jit->SetCpsr(cpsr);
}

u32 ARM_Dynarmic::GetCP15Register(CP15Register reg) const {
    switch (reg) {
    case CP15_THREAD_UPRW:
        return cp15_state.cp15_thread_uprw;
    case CP15_THREAD_URO:
        return cp15_state.cp15_thread_uro;
    default:
        UNREACHABLE_MSG("Unknown CP15 register: {}", reg);
    }

    return 0;
}

void ARM_Dynarmic::SetCP15Register(CP15Register reg, u32 value) {
    switch (reg) {
    case CP15_THREAD_UPRW:
        cp15_state.cp15_thread_uprw = value;
        return;
    case CP15_THREAD_URO:
        cp15_state.cp15_thread_uro = value;
        return;
    default:
        UNREACHABLE_MSG("Unknown CP15 register: {}", reg);
    }
}

void ARM_Dynarmic::SaveContext(ThreadContext& ctx) {
    ctx.cpu_registers = jit->Regs();
    ctx.cpsr = jit->Cpsr();
    ctx.fpu_registers = jit->ExtRegs();
    ctx.fpscr = jit->Fpscr();
    ctx.fpexc = fpexc;
}

void ARM_Dynarmic::LoadContext(const ThreadContext& ctx) {
    jit->Regs() = ctx.cpu_registers;
    jit->SetCpsr(ctx.cpsr);
    jit->ExtRegs() = ctx.fpu_registers;
    jit->SetFpscr(ctx.fpscr);
    fpexc = ctx.fpexc;
}

void ARM_Dynarmic::PrepareReschedule() {
    if (jit->IsExecuting()) {
        jit->HaltExecution();
    }
}

void ARM_Dynarmic::ClearInstructionCache() {
#ifdef IOS
    spaces.Clear();
#else
    for (const auto& j : jits) {
        j.second->ClearCache();
    }
#endif
}

void ARM_Dynarmic::InvalidateCacheRange(u32 start_address, std::size_t length) {
    jit->InvalidateCacheRange(start_address, length);
}

void ARM_Dynarmic::ClearExclusiveState() {
    jit->ClearExclusiveState();
}

std::shared_ptr<Memory::PageTable> ARM_Dynarmic::GetPageTable() const {
    return current_page_table;
}

void ARM_Dynarmic::SetPageTable(const std::shared_ptr<Memory::PageTable>& page_table) {
#ifdef IOS
    // SetRunningCPU commonly re-selects the same table every scheduler slice.
    // No register or FP state needs to move in this case.
    if (jit && current_page_table == page_table)
        return;
#endif
    ThreadContext ctx{};
    if (jit)
        SaveContext(ctx);
#ifdef IOS
    auto* next = spaces.Select(page_table, jit,
                               [&](bool game_cache) { return MakeJit(page_table, game_cache); });
#else
    auto iter = jits.find(page_table);
    if (iter == jits.end()) {
        auto new_jit = MakeJit(page_table, true);
        iter = jits.emplace(page_table, std::move(new_jit)).first;
    }
    auto* next = iter->second.get();
#endif
    current_page_table = page_table;
    jit = next;
    LoadContext(ctx);
}

void ARM_Dynarmic::ServeBreak([[maybe_unused]] int signal) {
#ifdef ENABLE_GDBSTUB
    GDBStub::Break(signal);
#endif
}

std::unique_ptr<Dynarmic::A32::Jit> ARM_Dynarmic::MakeJit(
    const std::shared_ptr<Memory::PageTable>& table, [[maybe_unused]] bool game_cache) {
    Dynarmic::A32::UserConfig config;
#ifdef IOS
    // Larger code cache is opt-in because iOS TXM allocation may fail.
    const std::string jit_mode = LibRetro::FetchVariable("AzaharJITSpeed", "fast");
    const bool turbo_mode = IOSJitSkipProbes(jit_mode);
    const bool hyper_mode = IOSJitHyper(jit_mode);
    // The lease size belongs to the slot, independent of the new mapping.
    const bool compact = LibRetro::FetchVariable("AzaharCompactStartup", "off") == "on";
    config.code_cache_size = IOSJitCoreCacheSize(jit_mode, game_cache, GetID(), compact);
    config.unsafe_optimizations = IOSJitRelaxedFP(jit_mode);
    // Build #18 confirmed 512 generated guest instructions execute correctly,
    // but full jit->Run() never returns from a tight PC 0x00100034..0x3c loop.
    // Disable direct block linking, return-stack prediction and fast dispatch
    // temporarily to force execution through the dispatcher, which checks the
    // cycle budget. Keep other safe IR optimizations and cycle counting on.
    // Fast Dispatch remains the default; Turbo and Direct RAM are opt-in.
    gAzaharJITFastDispatch.store(jit_mode == "fast" || turbo_mode, std::memory_order_relaxed);
    gAzaharJITTurboStartup.store(!IOSJitUseStartupProbes(jit_mode), std::memory_order_relaxed);
    gAzaharJITHyper.store(hyper_mode, std::memory_order_relaxed);
    config.optimizations = SelectIOSJitOptimizations(config.optimizations, jit_mode);
    ConfigureAzaharCacheEvent(config);
    if (IOSJitDirectMemory(jit_mode) && table) {
        // Experimental mapped-RAM fast path. Unmapped regions and exclusive
        // accesses continue to use the existing memory system callbacks.
        config.page_table = &table->GetPointerArray();
        // Direct accesses spanning discontiguous guest pages must use callbacks.
        config.detect_misaligned_access_via_page_table = 16 | 32 | 64;
        config.only_detect_misalignment_via_page_table_on_page_boundary = true;
    }
    bool fastmem_mapped = false;
#if defined(__APPLE__) && defined(__aarch64__)
    if (IOSJitTrueFastmem(jit_mode) && table) {
        fastmem_mapped = table->ConfigureIOSFastmem(config);
    }
#endif
    config.enable_cycle_counting = true;
    // Startup probes isolate first-instruction and full-dispatch failures.
    // Fastmem and the compiled exclusive monitor are retained.
    char optimization_status[200];
    std::snprintf(
        optimization_status, sizeof(optimization_status),
        "JIT27TRACE mode=%s memory=%s cache=%zu MiB scheduler=%s relaxed_fp=%s startup=%s",
        jit_mode.c_str(),
        fastmem_mapped      ? "guarded 4GiB fastmem"
        : config.page_table ? "page table"
                            : "callbacks",
        config.code_cache_size / (1024 * 1024), hyper_mode ? "full deadline" : "capped",
        config.unsafe_optimizations ? "on" : "off",
        IOSJitUseStartupProbes(jit_mode) ? "probes" : "direct");
    LibRetro::DisplayMessage(optimization_status);
#else
    if (table) {
        config.page_table = &table->GetPointerArray();
    }
#endif
    config.callbacks = cb.get();
    config.coprocessors[15] = std::make_shared<DynarmicCP15>(cp15_state);
    config.define_unpredictable_behaviour = true;

    // Multi-process state
    config.processor_id = GetID();
    config.global_monitor = &exclusive_monitor.monitor;

#ifdef IOS
    char allocation[160];
    std::snprintf(allocation, sizeof(allocation),
                  "JIT27TRACE allocating JIT core=%u mapped=%u cache=%zu MiB", GetID(),
                  static_cast<unsigned>(table != nullptr), config.code_cache_size / (1024 * 1024));
    LibRetro::DisplayMessage(allocation);
    const auto allocation_started = std::chrono::steady_clock::now();
    AzaharProfile::Scope jit_init_profile{AzaharProfile::Section::JITInitialization};
#endif
    auto created_jit = std::make_unique<Dynarmic::A32::Jit>(config);
#ifdef IOS
    std::snprintf(allocation, sizeof(allocation),
                  "JIT27TRACE JIT allocation returned core=%u cache=%zu MiB elapsed=%.1f ms",
                  GetID(), config.code_cache_size / (1024 * 1024),
                  std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                            allocation_started)
                      .count());
    LibRetro::DisplayMessage(allocation);
#endif
    return created_jit;
}

#ifdef IOS
namespace {

// Two real ARM32 instructions: ADD r0,r0,#1; B 0x1000.
// No graphics, HLE, RAM or guest operating-system activity is involved.
class MicrobenchmarkCallbacks final : public Dynarmic::A32::UserCallbacks {
public:
    std::uint64_t ticks_left = 0;
    std::uint64_t charged = 0;
    bool unexpected_fault = false;

    std::optional<std::uint32_t> MemoryReadCode(std::uint32_t address) override {
        if (address == 0x1000)
            return 0xE2800001; // ADD r0, r0, #1
        if (address == 0x1004)
            return 0xEAFFFFFD; // B 0x1000
        return std::nullopt;
    }
    std::uint8_t MemoryRead8(std::uint32_t) override {
        return 0;
    }
    std::uint16_t MemoryRead16(std::uint32_t) override {
        return 0;
    }
    std::uint32_t MemoryRead32(std::uint32_t) override {
        return 0;
    }
    std::uint64_t MemoryRead64(std::uint32_t) override {
        return 0;
    }
    void MemoryWrite8(std::uint32_t, std::uint8_t) override {
        unexpected_fault = true;
    }
    void MemoryWrite16(std::uint32_t, std::uint16_t) override {
        unexpected_fault = true;
    }
    void MemoryWrite32(std::uint32_t, std::uint32_t) override {
        unexpected_fault = true;
    }
    void MemoryWrite64(std::uint32_t, std::uint64_t) override {
        unexpected_fault = true;
    }
    void InterpreterFallback(std::uint32_t, std::size_t) override {
        unexpected_fault = true;
    }
    void CallSVC(std::uint32_t) override {
        unexpected_fault = true;
    }
    void ExceptionRaised(std::uint32_t, Dynarmic::A32::Exception) override {
        unexpected_fault = true;
    }
    void AddTicks(std::uint64_t ticks) override {
        charged += ticks;
        ticks_left = ticks >= ticks_left ? 0 : ticks_left - ticks;
    }
    std::uint64_t GetTicksRemaining() override {
        return ticks_left;
    }
};

} // namespace

std::string RunIOSJitMicrobenchmark(std::string_view mode) {
    try {
        MicrobenchmarkCallbacks callbacks;
        Dynarmic::A32::UserConfig config;
        config.callbacks = &callbacks;
        config.code_cache_size = IOSJitCacheSize(mode);
        config.unsafe_optimizations = IOSJitRelaxedFP(mode);
        config.enable_cycle_counting = true;
        config.always_little_endian = true;
        config.optimizations = SelectIOSJitOptimizations(config.optimizations, mode);
        Dynarmic::A32::Jit cpu(config);
        cpu.Regs().fill(0);
        cpu.Regs()[15] = 0x1000;
        cpu.SetCpsr(0x10);

        // Compile the loop before timing. Run through the same safe-exit
        // registry as gameplay, in case the user stops during the benchmark.
        const auto run_pass = [&](std::uint64_t budget) {
            const auto before = callbacks.charged;
            const auto r0 = cpu.Regs()[0];
            callbacks.ticks_left = budget;
            AzaharScopedJITRun active_jit{&cpu};
            cpu.Run();
            return !callbacks.unexpected_fault && callbacks.charged - before == budget &&
                   cpu.Regs()[0] - r0 == budget / 2 && cpu.Regs()[15] == 0x1000;
        };
        if (!run_pass(4096))
            return "PERF27 JIT benchmark failed warmup correctness test";

        constexpr unsigned kPasses = 8;
        constexpr std::uint64_t kBudget = 262144;
        const auto before_ticks = callbacks.charged;
        const auto started = std::chrono::steady_clock::now();
        for (unsigned pass = 0; pass < kPasses; ++pass) {
            if (!run_pass(kBudget))
                return "PERF27 JIT benchmark failed guest state or cycle check";
        }
        const auto finished = std::chrono::steady_clock::now();
        const auto elapsed = std::chrono::duration<double>(finished - started).count();
        const auto ticks = callbacks.charged - before_ticks;
        if (ticks < kPasses * kBudget || elapsed <= 0.0)
            return "PERF27 JIT benchmark did not complete its guest cycle budgets";

        char status[240];
        std::snprintf(status, sizeof(status),
                      "PERF27 CPU-only JIT mode=%.*s %.2f M guest ticks/s "
                      "(%.3f ms, %llu ticks; synthetic ARM ALU/branch, no GPU)",
                      static_cast<int>(mode.size()), mode.data(),
                      static_cast<double>(ticks) / elapsed / 1'000'000.0, elapsed * 1000.0,
                      static_cast<unsigned long long>(ticks));
        return status;
    } catch (const std::exception& ex) {
        return std::string("PERF27 JIT benchmark could not run: ") + ex.what();
    }
}
#endif

} // namespace Core
