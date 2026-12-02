// Process-lifetime JIT mapping leases. This class owns no platform-specific APIs.
#pragma once

#include <array>
#include <cstddef>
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

    // Best fit avoids consuming a large code cache for a small request.
    // Creation is serialized so simultaneous leases never alias one mapping.
    template <typename Create>
    bool Acquire(std::size_t size, Create&& create, Mapping& out, bool& reused) {
        out = {};
        reused = false;
        if (!size) return false;
        std::lock_guard<std::mutex> lock(mutex);
        Slot* best = nullptr;
        Slot* empty = nullptr;
        for (auto& slot : slots) {
            if (!slot.mapping.rx) {
                if (!empty) empty = &slot;
            } else if (!slot.leased && slot.mapping.capacity >= size &&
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
        if (!empty) return false;
        Mapping fresh = create(size);
        if (!fresh.rx || !fresh.rw || fresh.rx == fresh.rw || fresh.capacity != size)
            return false;
        empty->mapping = fresh;
        empty->leased = size;
        out = fresh;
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
    };
    std::array<Slot, MaxSlots> slots{};
    std::mutex mutex;
    std::size_t idle_bytes = 0;
};

} // namespace AZJIT
