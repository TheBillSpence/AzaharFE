// Process-lifetime JIT memory leases: host-only ownership regression.
#include <cassert>
#include <map>
#include "core/arm/dynarmic/ios_jit_spaces.h"
#include <cstdint>
#include "AZJITMemoryPool.h"
#include "citra_libretro/ios_game_profile.h"
#include "video_core/renderer_vulkan/ios_blend_key.h"
#include "core/arm/dynarmic/ios_jit_cache_sizes.h"

static unsigned resolutions = 0;
static void Resolved() { ++resolutions; }

static void Profiles() {
    using namespace LibRetro::IOSGame;
    constexpr std::uint64_t base = 0x0004000000000000ULL;
    constexpr auto snake = base | 0x081E00;
    constexpr auto revelations = base | 0x060200;
    assert(Select(snake, 4, true, true, false).paths == (PruneStages | FoldAlpha | FixedReuse | StreamFeedback));
    assert(Select(revelations, 4, true, true, false).paths == (PruneStages | FoldAlpha | IndexReuse));
    assert(!Select(snake, 4, false, false, false).paths);
    assert(!Select(0, 4, true, true, false).paths);
    assert(Select(0, 4, true, true, false).compilers == 2);
    static_assert(!Find(0) && !Find(base) && !Find(base | 0xFFFF00));
    static_assert(std::size(profiles) == 10);
    static_assert(PresentationDepth(8, true, true, true) == 2);
    static_assert(PresentationDepth(8, false, true, true) == 8);
    static_assert(PresentationDepth(8, true, false, true) == 8);
    static_assert(PresentationDepth(8, true, true, false) == 8);
    static_assert(PresentationDepth(3, false, true, true) == 3);
    static_assert(BlitSlots == SplitDepth + 2);
    unsigned sleep_ms = 0;
    for (unsigned i = 0; i < 100; ++i)
        sleep_ms += AcquireRetryMs(i);
    assert(sleep_ms == 23 && AcquireRetryMs(5) == 0);
    static_assert(Budget(3, 2, true).pipelines == 3 && Budget(3, 2, true).shaders == 1);
    static_assert(Budget(3, 1, true).pipelines == 1 && Budget(3, 1, true).shaders == 1);
    static_assert(Budget(3, 2, false).pipelines == 2 && Budget(3, 2, false).shaders == 2);
    static_assert(Budget(3, 0, true).pipelines == 3 && Budget(3, 0, true).shaders == 3);
    static_assert(Budget(2, 2, true).pipelines == 2 && Budget(2, 2, true).shaders == 2);
    using Vulkan::IOSPipeline::EquationKey;
    for (unsigned mask = 0; mask < 16; ++mask) {
        for (unsigned bit = 0; bit < 24; ++bit) {
            const auto value = 1u << bit;
            const bool color = bit < 11 || bit == 22;
            const bool active = (mask & (color ? 7 : 8)) != 0;
            assert(EquationKey(value, true, mask, false) == (active ? value : 0));
            assert(EquationKey(value, true, mask, true) == value);
            assert(!EquationKey(value, false, mask, false));
        }
    }
    unsigned matches = 0;
    for (const auto& p : profiles) {
        for (auto code : p.titles) {
            if (!code) continue;
            auto title = base | code;
            assert(Find(title) == &p);
            assert(!Find(title | 0x0000000E00000000ULL));
            assert(!Find(title | 0x0000008C00000000ULL));
            for (unsigned scale = 1; scale <= 4; ++scale) {
                auto plan = Select(title, scale, true, true, false);
                assert(plan.scale == scale);
                assert(plan.paths == p.paths && plan.paths && plan.depth == 8);
                auto retry = Select(title, scale, true, true, true);
                assert(!retry.paths && retry.scale == 1 && retry.depth == 3 && retry.compilers == 1);
            }
            ++matches;
        }
    }
    assert(matches == 35);
}

// Exercise the production two-slot selection against the real reserve-only
// pool. Fake addresses are identifiers only, never executable mappings.
struct TestJit {
    AZJIT::MemoryPool& pool;
    AZJIT::Mapping lease;
    std::size_t bytes;
    bool running{};
    unsigned clears{};
    TestJit(AZJIT::MemoryPool& pool_, std::size_t bytes_) : pool(pool_), bytes(bytes_) {
        bool reused{};
        if (!pool.Acquire(bytes, [](size_t) { return AZJIT::Mapping{}; }, lease,
                          reused, nullptr, false, true)) throw std::bad_alloc{};
        assert(reused && lease.capacity == bytes);
    }
    ~TestJit() {
        assert(!running);
        const auto released = pool.Release(lease.rx, lease.rw, bytes, true, [](auto) { assert(false); });
        assert(released);
    }
    bool IsExecuting() const { return running; }
    void ClearCache() { ++clears; }
};

static void SwitchSpaces(bool compact, bool promoted, std::string_view mode) {
    using Pool = AZJIT::MemoryPool;
    Pool pool;
    unsigned batches{};
    auto reserve = [&](size_t size, unsigned count) {
        auto result = pool.Reserve(size, count, [&](size_t n) {
            const auto base = std::uintptr_t(++batches) * 0x20000000ULL;
            return AZJIT::Mapping{reinterpret_cast<void*>(base),
                                  reinterpret_cast<void*>(base + 0x10000000ULL), n};
        }, [](auto) { assert(false); });
        assert(result == Pool::ReserveResult::Ready);
    };
    std::map<size_t,unsigned> plan;
    for (unsigned i = 0; i < 4; ++i)
        for (bool game : {false,true})
            ++plan[Core::IOSJitCoreCacheSize(mode, game, i, compact)];
    for (auto [size,count] : plan) reserve(size,count);
    const auto capacity = pool.IdleBytes();
    {
        Core::IOSJitSpaces<int, TestJit> spaces[4];
        TestJit* current[4]{};
        unsigned created{};
        auto select = [&](unsigned core, const std::shared_ptr<int>& table) {
            current[core] = spaces[core].Select(table, current[core], [&](bool game) {
                ++created;
                return std::make_unique<TestJit>(pool, Core::IOSJitCoreCacheSize(mode, game, core, compact));
            });
        };
        const auto a = std::make_shared<int>(1), b = std::make_shared<int>(2);
        for (unsigned i = 0; i < 4; ++i) {
            if (!promoted) select(i, nullptr);
            select(i, a);
            auto* first = current[i];
            select(i, b);
            auto* second = current[i];
            assert(first != second);
            const auto count = created;
            for (int n=0;n<500;++n) {
                select(i, a);
                assert(current[i] == first);
                select(i, b);
                assert(current[i] == second);
            }
            assert(count == created);
            spaces[i].Clear();
            assert(first->clears == 1 && second->clears == 1);
            first->running = true;
            bool refused = false;
            try { select(i, nullptr); } catch (const std::bad_alloc&) { refused = true; }
            assert(refused && current[i] == second);
            first->running = false;
        }
        assert(pool.IdleBytes() == 0);
        for (int n=0;n<250;++n)
            for (unsigned i=0;i<4;++i)
                select(i, std::make_shared<int>(n + 3));
        assert(pool.IdleBytes() == 0);
    }
    assert(pool.IdleBytes() == capacity);
}

int main() {
    for (bool compact : {false, true})
        for (bool promoted : {false, true})
            for (auto mode : {"fastmem", "fastmemfp", "fast", "direct", "turbo"})
                SwitchSpaces(compact, promoted, mode);

    using Gate = AZJIT::Attachment;
    Gate gate{};
    constexpr unsigned live = Gate::Connected;
    constexpr unsigned stale = Gate::Permission | Gate::Active | Gate::QueryOK;
    for (unsigned f = 0; f < 16; ++f) assert(Gate::CanRequest(f) == (f == live));
    assert(!gate.Observe(stale, 10));
    assert(!gate.Observe(live, 100));
    assert(!gate.Observe(live, 699));
    assert(gate.Observe(live, 700));
    assert(!gate.Observe(stale, 750));
    assert(!gate.Observe(live, 900));
    assert(!gate.Observe(live, 2500)); // a long suspension restarts the check
    assert(!gate.Observe(live & ~Gate::Active, 2600));
    assert(!gate.Observe(live, 2800));
    assert(gate.Observe(live, 3400));
    assert(!gate.Observe(Gate::Warm | Gate::Active, 3500));
    assert(gate.Observe(Gate::Warm | stale, 3501));
    assert(!Gate::CanRequest(Gate::Warm | stale));

    Profiles();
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

    // Fresh SUPER JIT: four initial 16 MiB, three mapped 32 MiB and
    // one mapped 128 MiB. Three bulk requests, no per-core RPC.
    AZJIT::MemoryPool bulk;
    constexpr size_t MiB = 1024 * 1024;
    unsigned bulkCalls = 0;
    std::size_t total = 0;
    auto arena = [&](size_t bytes) {
        ++bulkCalls;
        total += bytes;
        assert(bytes <= AZJIT::MemoryPool::MaxBatchBytes);
        auto base = std::uintptr_t(bulkCalls) * 0x20000000ULL;
        return AZJIT::Mapping{reinterpret_cast<void*>(base),
            reinterpret_cast<void*>(base + 0x10000000ULL), bytes};
    };
    using Result = AZJIT::MemoryPool::ReserveResult;
    AZJIT::MemoryPool compact;
    assert(compact.Reserve(16 * MiB, 7, arena, destroy) == Result::Ready);
    assert(compact.Reserve(64 * MiB, 1, arena, destroy) == Result::Ready);
    assert(bulkCalls == 2 && total == 176 * MiB);
    std::array<std::size_t, 8> plan{};
    for (unsigned i = 0; i < 8; ++i)
        plan[i] = Core::IOSJitCoreCacheSize("fastmem", i >= 4, i % 4, true);
    assert(compact.Covers(plan));
    // The execution probe borrows an existing lease. It never asks the debugger.
    assert(compact.Acquire(small, arena, a, reused, nullptr, false, true) && reused);
    assert(!compact.Covers(plan));
    assert(compact.Release(a.rx, a.rw, small, true, destroy));
    assert(compact.Covers(plan));
    assert(!compact.Acquire(large, arena, b, reused, nullptr, false, true));
    assert(bulkCalls == 2);
    for (unsigned i = 0; i < 8; ++i) {
        auto bytes = Core::IOSJitCoreCacheSize("fastmem", i >= 4, i % 4, true);
        assert(bytes == (i == 4 ? 64 : 16) * MiB);
        AZJIT::Mapping lease;
        assert(compact.Acquire(bytes, arena, lease, reused) && reused);
        assert(lease.capacity == bytes);
    }
    assert(bulkCalls == 2 && compact.IdleBytes() == 0);
    bulkCalls = 0;
    total = 0;
    assert(bulk.Reserve(16 * MiB, 4, arena, destroy) == Result::Ready);
    assert(bulk.Reserve(32 * MiB, 3, arena, destroy) == Result::Ready);
    assert(bulk.Reserve(128 * MiB, 1, arena, destroy) == Result::Ready);
    assert(bulkCalls == 3 && total == 288 * MiB);
    std::array<AZJIT::Mapping, 8> leases{};
    std::array<size_t, 8> sizes{};
    for (unsigned core = 0; core < 4; ++core) {
        sizes[core] = Core::IOSJitCoreCacheSize("fastmem", false, core);
        sizes[core + 4] = Core::IOSJitCoreCacheSize("fastmem", true, core);
    }
    for (size_t i = 0; i < sizes.size(); ++i) {
        assert(bulk.Acquire(sizes[i], arena, leases[i], reused) && reused);
        assert(leases[i].capacity == sizes[i]);
        for (size_t k = 0; k < i; ++k) {
            const auto x = reinterpret_cast<std::uintptr_t>(leases[i].rx);
            const auto y = reinterpret_cast<std::uintptr_t>(leases[k].rx);
            assert(x + sizes[i] <= y || y + sizes[k] <= x);
            const auto a = reinterpret_cast<std::uintptr_t>(leases[i].rw);
            const auto b = reinterpret_cast<std::uintptr_t>(leases[k].rw);
            assert(a + sizes[i] <= b || b + sizes[k] <= a);
        }
    }
    assert(bulkCalls == 3 && bulk.IdleBytes() == 0);
    for (size_t i = 0; i < sizes.size(); ++i)
        assert(bulk.Release(leases[i].rx, leases[i].rw, sizes[i], true, destroy));
    assert(bulk.IdleBytes() == total);
    assert(bulk.Reserve(32 * MiB, 3, arena, destroy) == Result::Ready && bulkCalls == 3);
    assert(bulk.Reserve(16 * MiB, 64, arena, destroy) == Result::Capacity);
    AZJIT::MemoryPool failure;
    assert(failure.Reserve(16 * MiB, 4, [](size_t) { return AZJIT::Mapping{}; }, destroy)
        == Result::AllocationFailed);
    assert(failure.IdleBytes() == 0);
    // A failed later batch retains previously validated capacity; every
    // create attempt resolves exactly once under the pool mutex.
    AZJIT::MemoryPool partial;
    unsigned attempts = 0;
    auto partial_create = [&](size_t bytes) {
        if (++attempts == 2) return AZJIT::Mapping{};
        return arena(bytes);
    };
    assert(partial.Reserve(128 * MiB, 2, partial_create, destroy, Resolved) == Result::AllocationFailed);
    assert(resolutions == 2 && partial.IdleBytes() == 128 * MiB);
    assert(partial.Reserve(128 * MiB, 1, partial_create, destroy, Resolved) == Result::Ready);
    assert(resolutions == 2 && attempts == 2);
    assert(partial.Acquire(128 * MiB, partial_create, a, reused, Resolved) && reused);
    assert(resolutions == 2);
    assert(partial.Release(a.rx, a.rw, 128 * MiB, true, destroy));
    // Dedicated shader slabs never steal CPU cache leases or create mappings
    // at gameplay time, even when the reserve is exhausted.
    AZJIT::MemoryPool dedicated;
    constexpr auto slab = AZJIT::MemoryPool::ShaderSlab;
    assert(dedicated.Reserve(large, 1, arena, destroy) == Result::Ready);
    assert(dedicated.Reserve(slab, 2, arena, destroy, nullptr, true) == Result::Ready);
    unsigned forbidden = 0;
    auto no_create = [&](size_t) { ++forbidden; return AZJIT::Mapping{}; };
    assert(dedicated.Acquire(slab, no_create, a, reused, nullptr, true) && reused);
    assert(dedicated.Acquire(slab, no_create, b, reused, nullptr, true) && reused);
    assert(!dedicated.Acquire(slab, no_create, c, reused, nullptr, true));
    assert(!dedicated.Acquire(slab * 2, no_create, c, reused, nullptr, true));
    assert(forbidden == 0);
    assert(dedicated.Acquire(large, no_create, c, reused) && reused);
    assert(dedicated.Release(a.rx, a.rw, slab, true, destroy));
    assert(dedicated.Acquire(slab, no_create, d, reused, nullptr, true) && d.rx == a.rx);
    assert(forbidden == 0);
    // Evicting a split range releases only that range, not its siblings.
    assert(bulk.Acquire(16 * MiB, arena, a, reused) && reused);
    assert(bulk.Acquire(16 * MiB, arena, b, reused) && reused);
    unsigned evictions = 0;
    assert(bulk.Release(a.rx, a.rw, 16 * MiB, false, [&](AZJIT::Mapping evicted) {
        assert(evicted.rx == a.rx && evicted.rw == a.rw && evicted.capacity == 16 * MiB);
        ++evictions;
    }));
    assert(evictions == 1);
    assert(bulk.Release(b.rx, b.rw, 16 * MiB, true, destroy));
}
