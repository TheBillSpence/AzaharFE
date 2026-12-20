// Process-lifetime JIT mapping leases. This class owns no platform-specific APIs.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>

namespace AZJIT {

// CS_DEBUGGED may outlive the debugger. Only make fresh script requests
// after observing a live attachment on the active session for several samples.
struct Attachment {
    enum Flag : unsigned { Permission = 1, QueryOK = 2, Traced = 4, Active = 8, Warm = 16 };
    static constexpr unsigned Connected = Permission | QueryOK | Traced | Active;
    static constexpr std::uint64_t SettleMs = 600;
    std::uint64_t first{}, last{};
    unsigned samples{};

    static bool CanRequest(unsigned flags) { return (flags & Connected) == Connected; }

    bool Observe(unsigned flags, std::uint64_t nowMs) {
        if (!CanRequest(flags) || nowMs < last || nowMs - last > 1100) samples = 0;
        if ((flags & (Permission | Active | Warm)) == (Permission | Active | Warm)) return true;
        if (!CanRequest(flags)) return false;
        if (!samples) first = nowMs;
        last = nowMs;
        return ++samples >= 2 && nowMs - first >= SettleMs;
    }
};

struct Mapping {
    void* rx = nullptr;
    void* rw = nullptr;
    std::size_t capacity = 0;
};

class MemoryPool {
public:
    static constexpr std::size_t MaxSlots = 64;
    static constexpr std::size_t MaxIdleBytes = 512ULL * 1024 * 1024;

    static constexpr std::size_t PageSize = 16384;
    static constexpr std::size_t MaxBatchBytes = 128ULL * 1024 * 1024;
    enum class ReserveResult { Ready, Capacity, AllocationFailed };
    // Tagged acquire request across the existing size_t C ABI; releases use real size.
    static constexpr std::size_t ShaderRequest = std::size_t{1} << (sizeof(std::size_t) * 8 - 1);
    static constexpr std::size_t ShaderSlab = 2 * 1024 * 1024;
    static constexpr std::size_t ShaderSlabs = 16;

    // Reserve exact-sized, independently owned page-aligned subranges.
    // Mach VM permits deallocation of individual page ranges; never destroy
    // the parent range once it has been partitioned. No live leases are moved.
    template <typename Create, typename Destroy>
    ReserveResult Reserve(std::size_t size, std::size_t count, Create&& create, Destroy&& destroy,
                          void (*resolved)() = nullptr, bool shader = false) {
        if (!size || size % PageSize || size > MaxBatchBytes || count > MaxSlots)
            return ReserveResult::Capacity;
        std::lock_guard<std::mutex> lock(mutex);
        std::size_t available = 0, empty = 0;
        for (const auto& slot : slots) {
            if (!slot.mapping.rx)
                ++empty;
            else if (!slot.leased && slot.shader == shader && slot.mapping.capacity == size)
                ++available;
        }
        if (available >= count) return ReserveResult::Ready;
        auto missing = count - available;
        if (missing > empty || missing > (MaxIdleBytes - idle_bytes) / size)
            return ReserveResult::Capacity;
        while (missing) {
            const auto batch = std::min(missing, MaxBatchBytes / size);
            const auto bytes = batch * size;
            Mapping arena = create(bytes);
            const auto rx = reinterpret_cast<std::uintptr_t>(arena.rx);
            const auto rw = reinterpret_cast<std::uintptr_t>(arena.rw);
            if (!rx || !rw || rx == rw || arena.capacity != bytes) {
                if (resolved) resolved();
                return ReserveResult::AllocationFailed;
            }
            const auto limit = std::numeric_limits<std::uintptr_t>::max();
            if (rx % PageSize || rw % PageSize || rx > limit - bytes || rw > limit - bytes ||
                (rx < rw + bytes && rw < rx + bytes)) {
                destroy(arena);
                if (resolved) resolved();
                return ReserveResult::AllocationFailed;
            }
            std::size_t offset = 0;
            for (auto& slot : slots) {
                if (slot.mapping.rx) continue;
                slot.mapping = {reinterpret_cast<void*>(rx + offset),
                                reinterpret_cast<void*>(rw + offset), size};
                slot.leased = 0;
                slot.shader = shader;
                offset += size;
                idle_bytes += size;
                if (offset == bytes) break;
            }
            if (resolved) resolved();
            missing -= batch;
        }
        return ReserveResult::Ready;
    }

    // Permission can persist after the script has completed a previous launch.
    // Count individual *idle* leases. Totals alone do not guarantee a usable layout.
    template <std::size_t N>
    bool Covers(const std::array<std::size_t, N>& sizes) {
        std::lock_guard<std::mutex> lock(mutex);
        std::array<bool, MaxSlots> used{};
        for (auto bytes : sizes) {
            std::size_t i = 0;
            for (; i < slots.size(); ++i) {
                const auto& slot = slots[i];
                if (!used[i] && !slot.shader && !slot.leased && slot.mapping.rx &&
                    slot.mapping.capacity == bytes) {
                    used[i] = true;
                    break;
                }
            }
            if (i == slots.size()) return false;
        }
        return true;
    }

    // Best fit avoids consuming a large code cache for a small request.
    // Creation is serialized so simultaneous leases never alias one mapping.
    template <typename Create>
    bool Acquire(std::size_t size, Create&& create, Mapping& out, bool& reused,
                 void (*resolved)() = nullptr, bool shader = false, bool reserve_only = false) {
        out = {};
        reused = false;
        if (!size) return false;
        std::lock_guard<std::mutex> lock(mutex);
        Slot* best = nullptr;
        Slot* empty = nullptr;
        for (auto& slot : slots) {
            if (!slot.mapping.rx) {
                if (!empty) empty = &slot;
            } else if (!slot.leased && slot.shader == shader &&
                       (shader ? slot.mapping.capacity == size : slot.mapping.capacity >= size) &&
                       (!best || slot.mapping.capacity < best->mapping.capacity)) {
                best = &slot;
            }
        }
        if (best) {
            idle_bytes -= best->mapping.capacity;
            best->leased = size;
            out = best->mapping;
            reused = true;
            return true;
        }
        // Shader requests are strictly reserve-only, including exhaustion or
        // unusual slab sizes. Never invoke the debugger during shader compilation.
        if (shader || reserve_only || !empty) return false;
        Mapping fresh = create(size);
        if (!fresh.rx || !fresh.rw || fresh.rx == fresh.rw || fresh.capacity != size) {
            if (resolved) resolved();
            return false;
        }
        empty->mapping = fresh;
        empty->leased = size;
        out = fresh;
        if (resolved) resolved();
        return true;
    }

    // Caller must have stopped execution and scrubbed the used code before
    // returning the lease. Unknown or duplicate releases never free memory.
    template <typename Destroy>
    bool Release(void* rx, void* rw, std::size_t size, bool retain, Destroy&& destroy) {
        if (!rx || !rw || !size) return false;
        std::lock_guard<std::mutex> lock(mutex);
        for (auto& slot : slots) {
            if (slot.mapping.rx != rx || slot.mapping.rw != rw || slot.leased != size)
                continue;
            if (retain && slot.mapping.capacity <= MaxIdleBytes - idle_bytes) {
                idle_bytes += slot.mapping.capacity;
                slot.leased = 0;
            } else {
                destroy(slot.mapping);
                slot = {};
            }
            return true;
        }
        return false;
    }

    std::size_t IdleBytes() {
        std::lock_guard<std::mutex> lock(mutex);
        return idle_bytes;
    }

private:
    struct Slot {
        Mapping mapping{};
        std::size_t leased = 0;
        bool shader = false;
    };
    std::array<Slot, MaxSlots> slots{};
    std::mutex mutex;
    std::size_t idle_bytes = 0;
};

} // namespace AZJIT
