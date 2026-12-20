// SPDX-License-Identifier: GPL-3.0-or-later
#include <cassert>
#include "citra_libretro/ios_native_metal.h"

int main() {
    using namespace NativeMetal;
    for (unsigned count : {3u, 4u}) {
        for (unsigned held = 0; held < (1u << count); ++held) {
            for (unsigned start = 0; start < count; ++start) {
                const auto i = Next(start, held, count);
                if (held == (1u << count) - 1) {
                    assert(i == None && !CanPin(i, held, count));
                    continue;
                }
                assert(i < count && !(held & (1u << i)));
                if (held & (1u << start)) assert(!CanPin(start, held, count));
                if (CanPin(i, held, count)) {
                    const auto pinned = held | (1u << i);
                    const auto j = Next(i, pinned, count);
                    assert(j != i && j < count && !(pinned & (1u << j)));
                } else {
                    assert((held | (1u << i)) == (1u << count) - 1);
                }
            }
        }
    }
    Pacer p;
    Frame a{}, b{};
    b.time_ns = 33'333'333;
    assert(!p.Midpoint(b, nullptr, false));
    assert(p.Midpoint(b, &a, false));
    assert(!p.Midpoint(b, &a, true));
    b.epoch++;
    assert(!p.Midpoint(b, &a, false));
    a.epoch++;
    b.rect[2] = 0.75f;
    assert(!p.Midpoint(b, &a, false));
    a.rect = b.rect;
    b.time_ns = 100'000'000;
    assert(!p.Midpoint(b, &a, false));
    b.time_ns = 16'666'667;
    assert(!p.Midpoint(b, &a, false));
    b.time_ns = 25'000'000;
    unsigned extra = 0;
    for (unsigned i = 0; i < 400; ++i) extra += p.Midpoint(b, &a, false);
    assert(extra == 199 || extra == 200);
}
