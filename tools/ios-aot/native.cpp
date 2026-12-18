// SPDX-License-Identifier: GPL-3.0-or-later
#include <cassert>
#include <fstream>
#include <iostream>
#include <vector>
#include "core/arm/aot/session.h"

struct Memory {
    uint8_t Read8(uint32_t) { std::abort(); }
    uint16_t Read16(uint32_t) { std::abort(); }
    uint32_t Read32(uint32_t) { std::abort(); }
    void Write8(uint32_t, uint8_t) { std::abort(); }
    void Write16(uint32_t, uint16_t) { std::abort(); }
    void Write32(uint32_t, uint32_t) { std::abort(); }
};

int main(int argc, char** argv) {
    using namespace Core::AOT;
    assert(argc == 2);
    std::vector<uint8_t*> pages(1u << 20);
    uint8_t text[4096]{};
    std::ifstream input("test.abi", std::ios::binary);
    input.read(reinterpret_cast<char*>(text), sizeof(text));
    assert(input.gcount() == 44);
    pages[256] = text;
    auto status = session.Open(argv[1], 0x00040000abcdef00ULL, 0x100000, text, input.gcount());
    std::cout << "loader " << status << std::endl;
    assert(session.HasPack());
    session.table = pages.data();
    Memory memory;
    uint32_t regs[16]{}, vfp[64]{}, fpscr = 0, flags = 0x10;
    regs[15] = 0x100000;
    for (unsigned i = 0; i < 32; ++i) {
        auto r = Execute(memory, pages.data(), regs, flags, vfp, fpscr, 0, 12);
        std::cout << "pc " << std::hex << regs[15] << std::dec << " r0 " << regs[0]
                  << " ticks " << r.cycles << std::endl;
        assert(!r.interpret && r.cycles && r.cycles <= 12);
        if (r.call) {
            assert(i > 0 && r.svc == 0x28 && regs[15] == 0x100010 && regs[0] == 15 && !regs[1]);
            assert((flags & (1u << 30)) != 0 && !session.misses && !session.unsupported);
            char line[256];
            session.Report(line, sizeof(line));
            std::cout << line << std::endl;
            session.Reset();
            return 0;
        }
    }
    return 1;
}
