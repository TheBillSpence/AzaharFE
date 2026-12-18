// SPDX-License-Identifier: GPL-3.0-or-later
#include <cassert>
#include <cstring>
#include "core/arm/aot/session.h"

struct Memory {
    uint32_t value{};
    uint8_t Read8(uint32_t) { return value; }
    uint16_t Read16(uint32_t) { return value; }
    uint32_t Read32(uint32_t) { return value; }
    void Write8(uint32_t, uint8_t v) { value = v; }
    void Write16(uint32_t, uint16_t v) { value = v; }
    void Write32(uint32_t, uint32_t v) { value = v; }
};

int main(int argc, char** argv) {
    using namespace Core::AOT;
    assert(argc == 2);
    Memory memory;
    uint8_t text[4096]{};
    uint8_t* pages[] = {nullptr, text};
    constexpr uint64_t title = 0x00040000abcdef00ULL;
    assert(!strcmp(session.Open(argv[1], title + 1, 4096, text, 8), "wrong-title"));
    assert(!session.HasPack());
    text[0] = 1;
    assert(!strcmp(session.Open(argv[1], title, 4096, text, 8), "changed-executable"));
    text[0] = 0;
    assert(!strcmp(session.Open(argv[1], title, 4096, text, 8), "ready"));
    session.table = pages;
    assert(session.Active(pages) && !session.Active(text));
    uint32_t regs[16]{}, vfp[64]{}, fpscr = 0xf00, flags = 0xb80a0010;
    regs[15] = 4096;
    auto run = [&](int b) {
        return Execute(memory, pages, regs, flags, vfp, fpscr, 41, b);
    };
    assert(!run(2).cycles && regs[15] == 4096);
    auto r = run(20);
    assert(r.cycles == 4 && r.call && r.svc == 0x28 && regs[15] == 0x1006);
    assert(regs[0] == 42 && vfp[3] == fpscr && flags == 0xf80a0030);
    assert(run(2).interpret && regs[15] == 0x1006);
    regs[15] = 0x1008;
    assert(!run(20).cycles && session.misses == 1);
    regs[15] = 4096;
    flags = 0x10;
    text[2] = 42;
    session.Invalidate(0x1002, 1);
    assert(!run(20).cycles && !session.Active(pages));
    session.Reset();
    assert(!session.HasPack() && !session.Active(pages));
}
