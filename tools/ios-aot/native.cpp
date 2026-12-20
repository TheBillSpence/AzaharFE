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
    assert(argc == 2 || argc == 3);
    const bool mixed = argc == 3 && std::string(argv[2]) == "mixed";
    const bool indirect = argc == 3 && !mixed;
    std::vector<uint8_t*> pages(1u << 20);
    uint8_t text[4096]{};
    std::ifstream input(indirect ? "indirect.abi" : mixed ? "mixed.abi" : "test.abi", std::ios::binary);
    input.read(reinterpret_cast<char*>(text), sizeof(text));
    assert(input.gcount() == (indirect ? 36 : mixed ? 32 : 44));
    pages[256] = text;
    auto status = session.Open(argv[1], 0x00040000abcdef00ULL, 0x100000, text, input.gcount());
    std::cout << "loader " << status << std::endl;
    assert(session.HasPack());
    session.table = pages.data();
    Memory memory;
    uint32_t regs[16]{}, vfp[64]{}, fpscr = 0, flags = 0x10;
    uint32_t buffer[1024]{0x3fc00000}; // 1.5f
    pages[512] = reinterpret_cast<uint8_t*>(buffer);
    regs[2] = 0x200000;
    regs[15] = 0x100000;
    if (indirect) {
        const bool rebuilt = std::string(argv[2]) == "after";
        regs[2] = 0x100021;
        regs[14] = 0x200000;
        auto run = [&] { return Execute(memory, pages.data(), regs, flags, vfp, fpscr, 0, 100); };
        for (int start = 0; start < 2; ++start) {
            regs[15] = start ? 0x100004 : 0x100000;
            regs[0] = start ? 3 : 0;
            flags = 0x10;
            for (int n = 0; n < 4 && regs[15] != 0x200000; ++n) {
                if (!run().cycles) break;
            }
            std::cout << "start " << start << " end " << std::hex << regs[15] << std::dec
                      << " R0 " << regs[0] << " misses " << session.misses << std::endl;
            if (rebuilt) {
                assert(regs[15] == 0x200000 && regs[0] == 42 && !session.misses && !session.unsupported);
            } else {
                assert(regs[15] == (start ? 0x100004u : 0x100020u));
                assert(session.misses == static_cast<unsigned>(start + 1));
            }
        }
        if (!rebuilt) {
            std::ofstream report("observed.txt");
            session.ReportHints(true, [&](const char* row) {
                std::cout << row << std::endl;
                report << "0.000 " << row << '\n';
            });
        }
        session.Reset();
        return 0;
    }
    for (unsigned i = 0; i < 32; ++i) {
        auto r = Execute(memory, pages.data(), regs, flags, vfp, fpscr, 0, 12);
        std::cout << "pc " << std::hex << regs[15] << std::dec << " r0 " << regs[0]
                  << " ticks " << r.cycles << std::endl;
        assert(!r.interpret && r.cycles && r.cycles <= 12);
        if (r.call) {
            assert(r.svc == 0x28 && !session.misses && !session.unsupported);
            if (mixed) {
                assert(regs[15] == 0x100018 && (flags & 32) == 0);
                assert(buffer[1] == 0x40400000 && vfp[0] == buffer[1] && regs[3] == buffer[1] + 1);
                std::cout << "VFP and Thumb passed. Doubled 1.5f and returned to ARM." << std::endl;
            } else {
                assert(i > 0 && regs[15] == 0x100010 && regs[0] == 15 && !regs[1]);
                assert((flags & (1u << 30)) != 0);
            }
            char line[256];
            session.Report(line, sizeof(line));
            std::cout << line << std::endl;
            session.Reset();
            return 0;
        }
    }
    return 1;
}
