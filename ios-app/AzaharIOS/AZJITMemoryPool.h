// Process-lifetime JIT mapping leases. This class owns no platform-specific APIs.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>

namespace AZJIT {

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

    // Best fit avoids consuming a large code cache for a small request.
    // Creation is serialized so simultaneous leases never alias one mapping.
    template <typename Create>
    bool Acquire(std::size_t size, Create&& create, Mapping& out, bool& reused,
                 void (*resolved)() = nullptr, bool shader = false) {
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
        if (shader || !empty) return false;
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
