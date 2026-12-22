// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <memory>
#include <new>
#include <utility>

namespace Core {

// Each iOS core owns one bootstrap-sized cache and one game-sized cache.
// A late promotion can start directly in a game. Prefer the large slot for
// its first mapping, then reuse only the inactive slot on a table miss.
template <class Table, class Jit>
class IOSJitSpaces {
    struct Slot {
        std::shared_ptr<Table> table;
        std::unique_ptr<Jit> cpu;
    };
    std::array<Slot, 2> slots{};

public:
    template <class Create>
    Jit* Select(const std::shared_ptr<Table>& table, Jit* current, Create create) {
        for (auto& slot : slots) {
            if (slot.cpu && slot.table == table)
                return slot.cpu.get();
        }
        unsigned index = table ? 1 : 0;
        if (current && slots[index].cpu.get() == current)
            index ^= 1;
        auto& slot = slots[index];
        if (slot.cpu) {
            // A nested guest callback must never destroy a live code cache.
            if (slot.cpu->IsExecuting())
                throw std::bad_alloc{};
            // Release the lease before creating the replacement. Keep its
            // page table alive through destruction of fastmem registrations.
            slot.cpu.reset();
            slot.table.reset();
        }
        auto replacement = create(index == 1);
        if (!replacement)
            throw std::bad_alloc{};
        slot.table = table;
        slot.cpu = std::move(replacement);
        return slot.cpu.get();
    }

    void Clear() {
        for (auto& slot : slots)
            if (slot.cpu)
                slot.cpu->ClearCache();
    }
};

} // namespace Core
