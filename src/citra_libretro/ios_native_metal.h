// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>

namespace NativeMetal {
constexpr unsigned Slots = 4;
constexpr unsigned None = Slots;
enum Failure : unsigned {
    Ok,
    NoExport,
    NoPipeline,
    InvalidPack,
    NoTexture,
    BadDevice,
    Drawable,
    Command,
    NoQueue,
};

// The emulation thread is the sole producer. Leave at least one slot free
// even with a queued frame and a previous frame held for interpolation.
constexpr unsigned Next(unsigned start, unsigned mask, unsigned count) {
    for (unsigned i = 0; i < count; ++i) {
        const unsigned slot = (start + i) % count;
        if (!(mask & (1u << slot)))
            return slot;
    }
    return None;
}
constexpr bool CanPin(unsigned slot, unsigned mask, unsigned count) {
    return slot < count && !(mask & (1u << slot)) && Next(0, mask | (1u << slot), count) != None;
}
struct Frame {
    void* texture{};
    uint64_t time_ns{};
    unsigned epoch{}, width{}, height{}, count{};
    std::array<float, 16> rect{};
};
// At most one midpoint per real frame. Accumulate fractional screen
// intervals so a 40 Hz stream does not request 80 presentations per second.
struct Pacer {
    uint64_t credit{};
    bool Midpoint(const Frame& now, const Frame* last, bool queued) {
        constexpr uint64_t step = 16'666'667;
        const uint64_t delta = last ? now.time_ns - last->time_ns : 0;
        if (!last || queued || now.epoch != last->epoch || now.width != last->width ||
            now.height != last->height || now.count != last->count || now.rect != last->rect ||
            delta < 22'000'000 || delta > 52'000'000) {
            credit = 0;
            return false;
        }
        credit += delta >= step * 2 - 500'000 ? step : delta - step;
        if (credit < step)
            return false;
        credit -= step;
        return true;
    }
};
unsigned Open(void* layer);
void Close();
Failure Render(const Frame& frame, const Frame* previous, bool& extra, unsigned& width,
               unsigned& height);
} // namespace NativeMetal
