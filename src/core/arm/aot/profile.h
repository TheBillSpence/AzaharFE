// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>

namespace Core::AOT {

// Bounded, per-executable heavy hitters. Never store game instructions or data.
// Two choices per bucket keep a common target through occasional collisions.
// On pressure, age the rarer slot rather than attributing its count to a new PC.
class MissProfile {
    struct Item {
        uint32_t pc{}, hits{};
    };
    std::array<std::array<Item, 2>, 2048> buckets{};
    uint64_t visits{};
    uint64_t last_report{};

public:
    void Reset() {
        buckets.fill({});
        visits = last_report = 0;
    }

    void Record(uint32_t pc) {
        ++visits;
        auto& pair = buckets[(pc * 0x9e3779b1u) >> 21];
        for (auto& item : pair) {
            if (item.pc == pc) {
                if (item.hits < UINT32_MAX)
                    ++item.hits;
                return;
            }
        }
        auto& item = pair[pair[0].hits > pair[1].hits ? 1 : 0];
        if (item.hits > 1)
            --item.hits;
        else
            item = {pc, 1};
    }

    template <typename Sink>
    void Report(uint64_t title, uint64_t hash, bool final, Sink emit) {
        if (!visits || (!final && last_report == visits))
            return;
        last_report = visits;
        // Fixed-size heap of the hottest entries. At most one diagnostic line
        // per periodic sample, up to sixteen when the game has stopped.
        std::array<Item, 128> best;
        const size_t limit = final ? best.size() : 8;
        size_t count = 0;
        auto hotter = [](const Item& a, const Item& b) {
            return a.hits > b.hits || (a.hits == b.hits && a.pc < b.pc);
        };
        for (const auto& pair : buckets) {
            for (const auto& item : pair) {
                if (!item.hits || (!final && item.hits < 2))
                    continue;
                if (count == limit) {
                    if (!hotter(item, best.front()))
                        continue;
                    std::pop_heap(best.begin(), best.begin() + count, hotter);
                    --count;
                }
                best[count++] = item;
                std::push_heap(best.begin(), best.begin() + count, hotter);
            }
        }
        std::sort_heap(best.begin(), best.begin() + count, hotter);
        for (size_t start = 0; start < count; start += 8) {
            char line[240];
            int n = std::snprintf(line, sizeof(line), "AOT27 hints1=%016llX.%016llX",
                                  (unsigned long long)title, (unsigned long long)hash);
            for (size_t i = start; i < std::min(count, start + 8); ++i)
                n +=
                    std::snprintf(line + n, sizeof(line) - n, " %08X/%u", best[i].pc, best[i].hits);
            emit(line);
        }
    }
};

} // namespace Core::AOT
