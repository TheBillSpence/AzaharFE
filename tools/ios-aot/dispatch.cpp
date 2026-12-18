// SPDX-License-Identifier: GPL-3.0-or-later
// Synthetic entry lookup test. These timings are independent of game FPS.
#include "core/arm/aot/session.h"
#include <cassert>
#include <chrono>
#include <cstdio>
#include <random>
#include <vector>

using namespace Core::AOT;
constexpr uint32_t start = 0x100000u;
constexpr uint32_t total = 131072;
constexpr uint32_t stride = 64;
constexpr uint32_t bytes = total * stride;

#ifdef MAKE_TEST_LIBRARY
static uint32_t Stub(Context*) { return Stopped; }
extern "C" {
extern const uint32_t recomp_abi = Version;
extern const uint64_t az_title = 0x00040000abcdef00ULL;
extern const uint32_t az_layout[] = {1, sizeof(Context), sizeof(Host), start, bytes};
uint64_t az_text_hash;
extern const uint32_t recomp_entry_count = total;
Entry recomp_entries[total];
}
__attribute__((constructor)) static void Configure() {
    std::vector<uint8_t> text(bytes);
    az_text_hash = Fingerprint(text.data(), bytes);
    for (unsigned i = 0; i < total; ++i)
        recomp_entries[i] = {start + stride * i + (i & 1), Stub};
}
#else
// Same sorted lookup and cache used in build 89.
struct Prior {
    std::array<Entry, 4096> cache{};
    const Entry* entries;
    uint32_t base, length, count;
    Code Find(uint32_t addr) {
        if ((addr & ~1u) - base >= length) return nullptr;
        auto& slot = cache[(addr * 0x9e3779b1u) >> 20];
        if (slot.address == addr) return slot.code;
        const auto* it = std::lower_bound(entries, entries + count, addr,
            [](const Entry& e, uint32_t key) { return e.address < key; });
        slot = {addr, it != entries + count && it->address == addr ? it->code : nullptr};
        return slot.code;
    }
};

template<class Index>
[[gnu::noinline]] static double Measure(Index& index, const std::vector<uint32_t>& trace, unsigned expected) {
    auto then = std::chrono::steady_clock::now();
    unsigned count = 0;
    for (auto addr : trace) count += index.Find(addr) != nullptr;
    auto elapsed = std::chrono::steady_clock::now() - then;
    assert(count == expected);
    return std::chrono::duration<double,std::nano>(elapsed).count() / trace.size();
}

int main() {
    constexpr const char* path = "./dispatch.so";
    std::vector<uint8_t> text(bytes);
    session.Open(path, 0x00040000abcdef00ULL, start, text.data(), bytes);
    assert(session.Count() == total);
    void* lib = dlopen(path, RTLD_LOCAL | RTLD_NOW);
    assert(lib);
    const auto layout = static_cast<const uint32_t*>(dlsym(lib, "az_layout"));
    const auto count = static_cast<const uint32_t*>(dlsym(lib, "recomp_entry_count"));
    assert(layout && count);
    Prior prior{{}, static_cast<const Entry*>(dlsym(lib, "recomp_entries")), layout[3], layout[4], *count};
    assert(prior.entries);
    for (uint32_t i = 0; i < total; ++i) {
        const auto key = start + stride * i + (i & 1);
        assert(session.Find(key) == prior.entries[i].code);
        assert(!session.Find(key ^ 1u));
        assert(!session.Find(key + 4));
    }
    std::mt19937 rng(90);
    for (const unsigned active : {128u, total}) {
        std::vector<uint32_t> trace(250000);
        unsigned expected = 0;
        for (auto& pc : trace) {
            const uint32_t i = rng() % active;
            const bool hit = rng() % 4 != 0;
            expected += hit;
            pc = start + i * stride + (i & 1u) + (hit ? 0u : 4u);
        }
        std::array<double,7> a{}, b{};
        for (unsigned k = 0; k < a.size(); ++k) {
            if (k % 2) {
                b[k] = Measure(session, trace, expected);
                a[k] = Measure(prior, trace, expected);
            } else {
                a[k] = Measure(prior, trace, expected);
                b[k] = Measure(session, trace, expected);
            }
        }
        std::sort(a.begin(), a.end());
        std::sort(b.begin(), b.end());
        std::printf("Lookup only. Active=%u hits=%u/250000 median of 7, prior %.2f ns, indexed %.2f ns\n",
                    active, expected, a[3], b[3]);
    }
    dlclose(lib);
    session.Reset();
}
#endif
