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
    struct Plan {
        std::array<Word, Capacity> headers;
        std::array<Word, Capacity> expanded;
        std::array<unsigned short, Capacity> offsets;
        unsigned count{};
        unsigned words{};
        unsigned writes{};

        bool Matches(const Word* list, unsigned available) const {
            if (!count || words > available || headers[0] != list[1])
                return false;
            Word diff = 0;
            if (writes == count) {
                for (unsigned i = 0; i < count; ++i)
                    diff |= list[2 * i + 1] ^ headers[i];
            } else {
                for (unsigned i = 0; i < count; ++i)
                    diff |= list[offsets[i] + 1] ^ headers[i];
            }
            return diff == 0;
        }
    };
    std::array<Plan, 128> cache{};
    std::array<std::uint64_t, 128> candidates{};

public:
    struct Result {
        unsigned words{};
        unsigned writes{};
        bool reused{};
    };

    template <class Ordinary, class Write>
    Result Run(const Word* list, unsigned available, const std::array<Word, 16>& masks,
               Ordinary ordinary, Write write) {
        if (available < 4)
            return {};
        // Admit on the second occurrence. A changing command stream should
        // neither displace useful plans nor pay for repeated compilation.
        if (!ordinary(list[1] & 65535))
            return {};
        const Word second = (list[1] & 0x0ff00000) ? 0 : list[3];
        const auto tag = (std::uint64_t{list[1]} << 32) | second;
        const auto slot = ((list[1] * 0x9e3779b9u) ^ (second * 0x85ebca6bu)) >> 25;
        auto& plan = cache[slot];
        const bool reused = plan.Matches(list, available);
        if (!reused) {
            if (candidates[slot] != tag) {
                candidates[slot] = tag;
                return {};
            }
            plan.count = plan.words = plan.writes = 0;
            while (plan.count < Capacity && available - plan.words >= 2) {
                const Word header = list[plan.words + 1];
                const unsigned id = header & 65535;
                const unsigned extra = (header >> 20) & 255;
                const unsigned size = 2 + extra + (extra & 1);
                if (size > available - plan.words || (extra && !(header >> 31)))
                    break;
                unsigned j = 0;
                while (j <= extra && ordinary(id + j))
                    ++j;
                if (j <= extra)
                    break;
                plan.headers[plan.count] = header;
                plan.expanded[plan.count] = masks[(header >> 16) & 15];
                plan.offsets[plan.count++] = static_cast<unsigned short>(plan.words);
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
        if (plan.writes == plan.count) {
            for (unsigned i = 0; i < plan.count; ++i) {
                write(plan.headers[i] & 65535, list[2 * i], plan.expanded[i]);
            }
        } else {
            for (unsigned i = 0; i < plan.count; ++i) {
                const unsigned id = plan.headers[i] & 65535;
                const unsigned offset = plan.offsets[i];
                write(id, list[offset], plan.expanded[i]);
                const unsigned extra = (plan.headers[i] >> 20) & 255;
                for (unsigned j = 1; j <= extra; ++j) {
                    write(id + j, list[offset + 1 + j], plan.expanded[i]);
                }
            }
        }
        return {plan.words, plan.writes, reused};
    }
};
} // namespace Pica
