// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once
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
    Count
};
constexpr std::uint64_t LegacyVersion = 0x415a464c00000001ULL;
constexpr std::uint64_t Version = 0x415a464c00000002ULL;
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
inline std::uint64_t Frame(std::uint64_t completed, unsigned phase) {
    return (completed << 8) | (phase & 255);
}
inline std::uint64_t Jit(std::uint32_t pc, bool active) {
    return (std::uint64_t{pc} << 1) | unsigned(active);
}
} // namespace AZFlight
