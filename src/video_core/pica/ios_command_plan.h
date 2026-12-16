// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once

#include <array>
#include <cstdint>

namespace Pica {
// Compile only runs of ordinary state packets. A draw, jump, upload, or other
// side effect always ends the run. No guest addresses or values are cached.
class CommandPlans {
    using Word = std::uint32_t;
    static constexpr unsigned Capacity = 32;
    struct Packet {
        Word header;
        Word mask;
        unsigned offset;
    };
    struct Plan {
        std::array<Packet, Capacity> packets;
        unsigned count{};
        unsigned words{};
        unsigned writes{};

        bool Matches(const Word* list, unsigned available) const {
            if (!count || words > available) return false;
            Word diff = 0;
            for (unsigned i = 0; i < count; ++i) {
                const auto& p = packets[i];
                diff |= list[p.offset + 1] ^ p.header;
            }
            return diff == 0;
        }
    };
    std::array<Plan, 64> cache{};

public:
    struct Result {
        unsigned words{};
        unsigned writes{};
        bool reused{};
    };

    template <class Ordinary, class Write>
    Result Run(const Word* list, unsigned available, const std::array<Word, 16>& masks,
               Ordinary ordinary, Write write) {
        if (available < 4) return {};
        auto& plan = cache[(list[1] * 0x9e3779b9u) >> 26];
        const bool reused = plan.Matches(list, available);
        if (!reused) {
            plan.count = plan.words = plan.writes = 0;
            while (plan.count < Capacity && available - plan.words >= 2) {
                const Word header = list[plan.words + 1];
                const unsigned id = header & 65535;
                const unsigned extra = (header >> 20) & 255;
                const unsigned size = 2 + extra + (extra & 1);
                if (size > available - plan.words || (extra && !(header >> 31))) break;
                unsigned j = 0;
                while (j <= extra && ordinary(id + j)) ++j;
                if (j <= extra) break;
                plan.packets[plan.count++] = {header, masks[(header >> 16) & 15], plan.words};
                plan.words += size;
                plan.writes += 1 + extra;
            }
            if (plan.writes < 4) {
                plan.count = 0;
                return {};
            }
        }

        // Every header has passed validation before any register changes.
        // Constants, camera matrices and other payloads come from this submission.
        for (unsigned i = 0; i < plan.count; ++i) {
            const auto& p = plan.packets[i];
            const unsigned id = p.header & 65535;
            write(id, list[p.offset], p.mask);
            const unsigned extra = (p.header >> 20) & 255;
            for (unsigned j = 1; j <= extra; ++j) {
                write(id + j, list[p.offset + 1 + j], p.mask);
            }
        }
        return {plan.words, plan.writes, reused};
    }
};
} // namespace Pica
