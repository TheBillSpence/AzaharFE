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
    assert(LibraryName(0x0004000000081e00ULL, false) == "AZNative.dylib");
    assert(LibraryName(0x0004000000060200ULL, true) == "AZNative-0004000000060200.dylib");
    assert(LibraryName(0x000400000f700100ULL, true) == "AZNative-000400000F700100.dylib");
    Memory memory;
    uint8_t text[8196]{};
    uint8_t ram[4096]{};
    uint8_t* pages[] = {nullptr, text, text + 4096, text + 8192, nullptr, ram};
    constexpr uint64_t title = 0x00040000abcdef00ULL;
    assert(!strcmp(session.Open(argv[1], title + 1, 4096, text, sizeof(text)), "wrong-title"));
    assert(!session.HasPack());
    text[0] = 1;
    assert(!strcmp(session.Open(argv[1], title, 4096, text, sizeof(text)), "changed-executable"));
    text[0] = 0;
    assert(!strcmp(session.Open(argv[1], title, 4096, text, sizeof(text)), "ready"));
    session.table = pages;
    assert(session.Find(0x1fff) == session.Find(0x1005));
    assert(!session.Find(0x2000) && !session.Find(0x2fff));
    assert(session.Find(0x3000) == session.Find(0x1000) && !session.Find(0x3004));
    assert(session.Active(pages) && !session.Active(text));
    uint32_t regs[16]{}, vfp[64]{}, fpscr = 0xf00, flags = 0xb80a0010;
    struct Timer {
        uint64_t now = 0xfffffffe;
        void AddTicks(uint32_t delta) { now += delta; }
        uint64_t GetTicks() { return now; }
    } timer;
    assert(!session.ReadClock(0x28, timer, regs));
    session.accelerated = true;
    assert(!session.ReadClock(0x128, timer, regs));
    assert(session.ReadClock(0x28, timer, regs));
    assert(regs[0] == 338 && regs[1] == 1 && session.clock_calls == 1);
    Context c{};
    c.user = &memory;
    c.read_pages = c.write_pages = pages;
    auto& host = Bridge<Memory>::host;
    host.write32(&c, 0x5ffc, 0x44332211);
    assert(host.read32(&c, 0x5ffc) == 0x44332211);
    assert(host.read16(&c, 0x5ffe) == 0x4433 && host.read8(&c, 0x5fff) == 0x44);
    host.write32(&c, 0x5fff, 42);
    assert(host.read32(&c, 0x5fff) == 42 && host.read8(&c, 0x4000) == 42);
    host.write16(&c, 0x1000, 15);
    assert(text[0] == 0 && memory.value == 15);
    pages[5] = nullptr;
    assert(host.read32(&c, 0x5ffc) == 15);
    assert(session.direct_reads == 3 && session.direct_writes == 1);
    memory.value = regs[0] = regs[1] = 0;
    regs[15] = 4096;
    auto run = [&](int b) {
        return Execute(memory, pages, regs, flags, vfp, fpscr, 41, b);
    };
    assert(!run(2).cycles && regs[15] == 4096);
    auto r = run(20);
    assert(r.cycles == 4 && r.call && r.svc == 0x28 && regs[15] == 0x1006);
    assert(regs[0] == 42 && vfp[3] == fpscr && flags == 0xf80a0030);
    assert(run(2).interpret && regs[15] == 0x1006);
    std::string hints;
    auto collect = [&](const char* text) { hints += text; };
    session.ReportHints(true, collect);
    assert(hints.empty()); // budget, explicit interpret and SVC do not generate hints
    flags = 0x10;
    regs[15] = 0x1008;
    assert(!run(20).cycles && session.misses == 1);
    session.ReportHints(false, collect);
    assert(hints.empty()); // one-off misses are reported on stop only
    assert(!run(20).cycles);
    assert(!session.Probe(pages, 0x1002)); // misaligned ARM
    assert(!session.Probe(pages, 0x4000)); // module
    assert(!session.Probe(pages, 0x2003)); // Thumb
    for (int i = 0; i < 4; ++i)
        assert(!session.Probe(pages, 0x2004));
    session.ReportHints(true, collect);
    assert(hints == "AOT27 hints1=00040000ABCDEF00.203858A2746893F5 00002004/4 00001008/2 00002003/1");
    hints.clear();
    session.ReportHints(false, collect);
    assert(hints.empty());
    pages[2] = nullptr;
    session.Invalidate(0x2000, 4);
    assert(!session.Probe(pages, 0x1000));
    pages[2] = text + 4096;
    assert(session.Probe(pages, 0x1000));
    regs[15] = 4096;
    flags = 0x10;
    text[2] = 42;
    session.Invalidate(0x1002, 1);
    assert(!run(20).cycles && !session.Active(pages));
    session.ReportHints(true, collect);
    assert(hints.empty());
    assert(!session.ReadClock(0x28, timer, regs));
    session.Reset();
    assert(!session.accelerated && !session.clock_calls && !session.direct_reads);
    session.ReportHints(true, collect);
    assert(hints.empty());

    MissProfile many;
    for (unsigned i = 1; i <= 400; ++i) {
        many.Record(i * 4);
        if (i > 380) many.Record(i * 4);
    }
    int lines = 0;
    many.Report(2, 3, true, [&](const char* line) {
        ++lines;
        assert(std::strlen(line) < 240);
        if (lines == 1)
            assert(std::strstr(line, "000005F4/2"));
    });
    assert(lines == 16);
    many.Reset();
    many.Report(2, 3, true, [&](const char*) { assert(false); });
    assert(!session.HasPack() && !session.Active(pages));
}
