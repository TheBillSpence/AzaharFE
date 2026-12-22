// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <dlfcn.h>
#ifdef __APPLE__
#include <pthread.h>
#endif
#include <vector>
#include "abi.h"
#include "profile.h"

namespace Core::AOT {

// Published and queried only on the emulation thread, independently of diagnostics.
inline uint64_t state_title{}, state_code{};

// The emulation thread owns dispatch, load and unload. Other threads may only
// request a check of the guest code at the next instruction-cache boundary.
inline uint64_t Fingerprint(const uint8_t* bytes, size_t len, uint64_t h = 0xcbf29ce484222325ULL) {
    for (size_t i = 0; i < len; ++i)
        h = (h ^ bytes[i]) * 0x100000001b3ULL;
    return h;
}

struct Result {
    uint32_t cycles{};
    uint32_t svc{};
    bool call{};
    bool interpret{};
};

class Session {
    struct Slot {
        uint32_t key{};
        Code fn{};
    };
    std::array<Slot, 4096> cache{}, second{};
    const Entry* entries{};
    void* library{};
    uint32_t base{}, size{}, count{};
    uint64_t fingerprint{}, title_id{};
    // Bound the binary search to the current 4 KiB region on a cache miss.
    std::vector<uint32_t> buckets;
    MissProfile profile;
    std::atomic<bool> dirty{false};
    bool rejected{};

    template <typename T>
    const T* Symbol(const char* name) const {
        return static_cast<const T*>(dlsym(library, name));
    }

public:
    const void* table{};
    bool accelerated{};
    uint64_t clock_calls{}, direct_reads{}, direct_writes{}, cache_rescues{};
    // Matches SVC 0x28, including its service charge. The CPU has already
    // retired the native block. This call cannot change threads or handles.
    template <typename Timer>
    bool ReadClock(uint32_t number, Timer& timer, uint32_t* regs) {
        if (number != 0x28 || !accelerated || rejected || !table)
            return false;
        timer.AddTicks(340);
        const uint64_t t = timer.GetTicks();
        regs[0] = uint32_t(t);
        regs[1] = uint32_t(t >> 32);
        ++clock_calls;
        return true;
    }
    uint64_t calls{}, ticks{}, fallback{}, misses{}, services{}, unsupported{}, frames{};

    void Reset() {
        table = nullptr;
        dirty.store(false);
        if (library)
            dlclose(library);
        library = nullptr;
        entries = nullptr;
        base = size = count = 0;
        rejected = false;
        calls = ticks = fallback = misses = services = unsupported = frames = 0;
        accelerated = false;
        clock_calls = direct_reads = direct_writes = cache_rescues = 0;
        cache.fill({});
        second.fill({});
        buckets.clear();
        profile.Reset();
        title_id = fingerprint = 0;
    }

    // Path comes only from the installed app's Frameworks directory. Identity
    // and layout checks guard against mismatched builds, not untrusted plugins.
    const char* Open(const std::string& path, uint64_t id, uint32_t address, const uint8_t* text,
                     size_t length) {
        Reset();
        int flags = RTLD_NOW | RTLD_LOCAL;
#ifdef __APPLE__
        flags |= RTLD_FIRST;
#endif
        library = dlopen(path.c_str(), flags);
        if (!library)
            return "unavailable";
        const auto* abi = Symbol<uint32_t>("recomp_abi");
        const auto* layout = Symbol<uint32_t>("az_layout");
        const auto* title = Symbol<uint64_t>("az_title");
        const auto* hash = Symbol<uint64_t>("az_text_hash");
        const auto* n = Symbol<uint32_t>("recomp_entry_count");
        const auto* list = Symbol<Entry>("recomp_entries");
        if (!abi || *abi != Version || !layout || layout[0] != 1 || layout[1] != sizeof(Context) ||
            layout[2] != sizeof(Host) || !title || !hash || !n || !list)
            return "incompatible";
        if (*title != id || !id)
            return "wrong-title";
        if (!text || !address || (address & 3) || address != layout[3] || !layout[4] ||
            layout[4] > length || uint64_t(address) + layout[4] > 0x100000000ULL ||
            Fingerprint(text, layout[4]) != *hash)
            return "changed-executable";
        if (!*n || *n > layout[4])
            return "invalid-count";
        for (uint32_t i = 0; i < *n; ++i) {
            if (!list[i].code || (i && list[i - 1].address >= list[i].address))
                return "invalid-entries";
        }
        entries = list;
        count = *n;
        base = address;
        size = layout[4];
        fingerprint = *hash;
        title_id = *title;
        // Fall back to the full sorted table for unusually large layouts.
        if (size <= 128u * 1024 * 1024) {
            const uint32_t pages = (size + 4095u) >> 12;
            buckets.resize(pages + 1);
            uint32_t index = 0;
            for (uint32_t p = 0; p <= pages; ++p) {
                const uint64_t edge = uint64_t(base) + uint64_t(p) * 4096;
                while (index < count && entries[index].address < edge)
                    ++index;
                buckets[p] = index;
            }
        }
        dirty.store(true);
        return "ready";
    }

    uint32_t Count() const {
        return count;
    }
    bool Active(const void* space) const {
        return table && space == table && !rejected;
    }
    bool Stale() const {
        return rejected;
    }
    bool HasPack() const {
        return count != 0;
    }
    void Invalidate() {
        dirty.store(true, std::memory_order_relaxed);
    }
    void Invalidate(uint32_t address, size_t length) {
        if (address < uint64_t(base) + size && (address >= base || length > base - address))
            Invalidate();
    }

    bool Current(uint8_t* const* pages) {
        if (rejected)
            return false;
        if (!dirty.load(std::memory_order_relaxed) ||
            !dirty.exchange(false, std::memory_order_relaxed))
            return true;
        uint64_t h = 0xcbf29ce484222325ULL;
        for (uint32_t off = 0; off < size;) {
            const uint32_t at = base + off;
            const auto* page = pages[at >> 12];
            if (!page) {
                Invalidate();
                return false;
            }
            const uint32_t len = std::min(size - off, 4096 - (at & 4095u));
            h = Fingerprint(page + (at & 4095), len, h);
            off += len;
        }
        rejected = h != fingerprint;
        return !rejected;
    }

    bool InText(uint32_t address) const {
        return (address & ~1u) - base < size;
    }

    Code Find(uint32_t address) {
        if (!InText(address))
            return nullptr;
        const auto bin = (address * 0x9e3779b1u) >> 20;
        auto& slot = cache[bin];
        if (slot.key == address)
            return slot.fn;
        // Cache negative lookups too. Alternating branches that hash to
        // the same slot should not both pay for a table search each time.
        if (accelerated) {
            if (second[bin].key == address) {
                std::swap(second[bin], slot);
                ++cache_rescues;
                return slot.fn;
            }
            second[bin] = slot;
        }
        const auto page = (address - base) >> 12;
        const auto* first = entries + (buckets.empty() ? 0 : buckets[page]);
        const auto* end = entries + (buckets.empty() ? count : buckets[page + 1]);
        const auto* it = std::lower_bound(
            first, end, address, [](const Entry& e, uint32_t key) { return e.address < key; });
        slot = {address, it != end && it->address == address ? it->code : nullptr};
        return slot.fn;
    }

    Code Probe(uint8_t* const* pages, uint32_t address) {
        if (!InText(address)) {
            ++misses;
            return nullptr;
        }
        if (!Current(pages))
            return nullptr;
        if (auto fn = Find(address))
            return fn;
        ++misses;
        // Only instruction boundaries actually reached by a core qualify.
        // A timeout, unsupported opcode or CRO miss must never become a seed.
        const uint32_t remaining = size - ((address & ~1u) - base);
        if ((address & 1u) ? remaining >= 2 : (!(address & 3u) && remaining >= 4))
            profile.Record(address);
        return nullptr;
    }

    template <typename Sink>
    void ReportHints(bool final, Sink emit) {
        if (HasPack() && !Stale())
            profile.Report(title_id, fingerprint, final, emit);
    }

    void Report(char* buf, size_t capacity) const {
        std::snprintf(buf, capacity,
                      "AOT27 entries=%u calls=%llu native_ticks=%llu fallback_ticks=%llu "
                      "misses=%llu svc=%llu unsupported=%llu stale=%u",
                      count, (unsigned long long)calls, (unsigned long long)ticks,
                      (unsigned long long)fallback, (unsigned long long)misses,
                      (unsigned long long)services, (unsigned long long)unsupported,
                      unsigned(rejected));
    }
};

inline Session session;

inline std::string LibraryName(uint64_t title, bool indexed) {
    if (!indexed)
        return "AZNative.dylib";
    char name[40];
    std::snprintf(name, sizeof(name), "AZNative-%016llX.dylib",
                  static_cast<unsigned long long>(title));
    return name;
}

inline std::string BundledLibrary(uint64_t title, bool indexed) {
    Dl_info info{};
    if (!dladdr(&session, &info) || !info.dli_fname)
        return {};
    std::string location{info.dli_fname};
    const auto slash = location.rfind('/');
    if (slash == std::string::npos || location.substr(slash + 1) != "azahar_libretro.dylib")
        return {};
    return location.substr(0, slash + 1) + LibraryName(title, indexed);
}

inline uintptr_t StackLimit() {
#ifdef __APPLE__
    static thread_local const uintptr_t floor = [] {
        const auto t = pthread_self();
        return reinterpret_cast<uintptr_t>(pthread_get_stackaddr_np(t)) -
               pthread_get_stacksize_np(t) + 128 * 1024;
    }();
    return floor;
#else
    return reinterpret_cast<uintptr_t>(__builtin_frame_address(0)) - 256 * 1024;
#endif
}

template <typename Memory>
struct Bridge {
    static Memory& Mem(Context* ctx) {
        return *static_cast<Memory*>(ctx->user);
    }
    // Mirror the generated ABI's ordinary page fast path for accesses
    // routed through the host. Device, tracked and split accesses must
    // still reach the memory subsystem. Never cache a page across calls.
    template <typename T>
    static uint8_t* Direct(uint8_t* const* pages, uint32_t addr) {
        if (!session.accelerated || !pages || (addr & (sizeof(T) - 1)) ||
            (addr & 4095) > 4096 - sizeof(T))
            return nullptr;
        auto* page = pages[addr >> 12];
        return page ? page + (addr & 4095) : nullptr;
    }
    template <typename T>
    static T Read(Context* c, uint32_t a) {
        if (const auto* ptr = Direct<T>(c->read_pages, a)) {
            T v;
            std::memcpy(&v, ptr, sizeof(v));
            ++session.direct_reads;
            return v;
        }
        if constexpr (sizeof(T) == 1)
            return Mem(c).Read8(a);
        if constexpr (sizeof(T) == 2)
            return Mem(c).Read16(a);
        return Mem(c).Read32(a);
    }
    template <typename T>
    static void Write(Context* c, uint32_t a, T v) {
        if (auto* ptr = Direct<T>(c->write_pages, a); ptr && !session.InText(a)) {
            std::memcpy(ptr, &v, sizeof(v));
            ++session.direct_writes;
            return;
        }
        if constexpr (sizeof(T) == 1)
            Mem(c).Write8(a, v);
        else if constexpr (sizeof(T) == 2)
            Mem(c).Write16(a, v);
        else
            Mem(c).Write32(a, v);
    }
    static inline const Host host{
        Read<uint8_t>,
        Read<uint16_t>,
        Read<uint32_t>,
        Write<uint8_t>,
        Write<uint16_t>,
        Write<uint32_t>,
        [](Context* c, uint32_t address, uint32_t) {
            // Unwind before executing the unsupported instruction. The caller
            // must run a fallback block here, even when this PC has an entry.
            c->r[15] = address & ~1u;
            c->exit = EXIT_UNWIND;
            ++session.unsupported;
        },
        [](Context*, uint32_t address) -> Code { return session.Find(address); },
        [](Context* c, uint32_t number) {
            c->svc = number;
            c->exit = EXIT_SVC;
        },
    };
};

// Use the same physical register file as FastInterp for floats. Copy the 16
// integer registers once per slice, including across ordinary function returns.
template <typename Memory>
Result ExecuteEntry(Code fn, Memory& memory, uint8_t* const* pages, uint32_t* regs, uint32_t& cpsr,
                    uint32_t* vfp, uint32_t& fpscr, uint32_t tls, int32_t budget) {
    if (!fn || budget <= 0)
        return {};
    Context c{};
    std::memcpy(c.r, regs, sizeof(c.r));
    c.n = cpsr >> 31;
    c.z = (cpsr >> 30) & 1;
    c.c = (cpsr >> 29) & 1;
    c.v = (cpsr >> 28) & 1;
    c.q = (cpsr >> 27) & 1;
    c.ge = (cpsr >> 16) & 15;
    c.thumb = (cpsr >> 5) & 1;
    c.budget = budget;
    c.tls = tls;
    c.vfp = vfp;
    c.fpscr = &fpscr;
    c.read_pages = c.write_pages = pages;
    c.host = &Bridge<Memory>::host;
    c.user = &memory;
    c.stack_limit = StackLimit();
    c.held_floor = c.tick_floor = std::numeric_limits<int32_t>::max();
    const auto before = session.unsupported;
    do {
        const auto left = c.budget;
        ++session.calls;
        fn(&c);
        if (c.exit || c.budget <= 0 || c.budget >= left)
            break;
        fn = session.Find(c.r[15] | c.thumb);
    } while (fn);
    std::memcpy(regs, c.r, sizeof(c.r));
    cpsr = (cpsr & ~0xf80f0020u) | (uint32_t(c.n) << 31) | (uint32_t(c.z) << 30) |
           (uint32_t(c.c) << 29) | (uint32_t(c.v) << 28) | (uint32_t(c.q) << 27) |
           (uint32_t(c.ge) << 16) | (uint32_t(c.thumb) << 5);
    const auto used = static_cast<uint32_t>(budget - c.budget);
    session.ticks += used;
    session.services += c.exit == EXIT_SVC;
    return {used, c.svc, c.exit == EXIT_SVC, before != session.unsupported};
}

template <typename Memory>
Result Execute(Memory& memory, uint8_t* const* pages, uint32_t* regs, uint32_t& cpsr, uint32_t* vfp,
               uint32_t& fpscr, uint32_t tls, int32_t budget) {
    auto fn = budget > 0 ? session.Probe(pages, regs[15] | ((cpsr >> 5) & 1)) : nullptr;
    return ExecuteEntry(fn, memory, pages, regs, cpsr, vfp, fpscr, tls, budget);
}

} // namespace Core::AOT
