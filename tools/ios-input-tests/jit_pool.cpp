// Process-lifetime JIT memory leases: host-only ownership regression.
#include <cassert>
#include <cstdint>
#include "AZJITMemoryPool.h"

int main() {
    AZJIT::MemoryPool pool;
    unsigned creates = 0, destroys = 0;
    auto create = [&](std::size_t size) {
        ++creates;
        // Distinct fake aliases. Never dereference in this ownership test.
        return AZJIT::Mapping{reinterpret_cast<void*>(std::uintptr_t(creates) * 0x10000),
                              reinterpret_cast<void*>(std::uintptr_t(creates) * 0x10000 + 0x4000),
                              size};
    };
    auto destroy = [&](AZJIT::Mapping) { ++destroys; };
    constexpr std::size_t small = 16384, large = 128ULL * 1024 * 1024;
    AZJIT::Mapping a, b, c, d;
    bool reused = false;
    assert(pool.Acquire(small, create, a, reused) && !reused);
    assert(pool.Acquire(large, create, b, reused) && !reused);
    assert(pool.Release(a.rx, a.rw, small, true, destroy));
    assert(pool.Release(b.rx, b.rw, large, true, destroy));
    assert(!pool.Release(b.rx, b.rw, large, true, destroy));
    assert(pool.IdleBytes() == small + large);
    assert(pool.Acquire(small, create, c, reused) && reused && c.rx == a.rx);
    assert(pool.Acquire(small, create, d, reused) && reused && d.rx == b.rx);
    assert(c.rx != d.rx && creates == 2);
    assert(!pool.Release(d.rx, d.rw, large, true, destroy));
    assert(pool.Release(d.rx, d.rw, small, true, destroy));
    assert(pool.Release(c.rx, c.rw, small, false, destroy));
    assert(destroys == 1 && pool.IdleBytes() == large);
    assert(pool.Acquire(large, create, b, reused) && reused && creates == 2);
    assert(pool.Release(b.rx, b.rw, large, true, destroy));
    assert(pool.IdleBytes() == large);
    // Over-budget idle mappings are released, never evict a live lease.
    assert(pool.Acquire(AZJIT::MemoryPool::MaxIdleBytes, create, a, reused) && !reused);
    assert(pool.Release(a.rx, a.rw, AZJIT::MemoryPool::MaxIdleBytes, true, destroy));
    assert(destroys == 2 && pool.IdleBytes() == large);
    assert(!pool.Acquire(0, create, a, reused));
}
