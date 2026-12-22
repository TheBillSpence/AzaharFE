// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <span>
#include <stdexcept>
#include <streambuf>
#include <vector>
#include <zstd.h>

namespace Core::IOSState {

constexpr std::size_t MaxRaw = 640ull << 20;
constexpr std::size_t MaxFile = 384ull << 20;
constexpr std::size_t Headroom = 128ull << 20;

inline bool Fits(std::size_t bytes, std::size_t available) {
    return bytes && bytes <= MaxRaw && available >= bytes + Headroom;
}

// Boost reads directly from the decompressed vector, which outlives this view.
class Input final : public std::streambuf {
public:
    explicit Input(std::span<std::uint8_t> bytes) {
        auto* first = reinterpret_cast<char*>(bytes.data());
        if (!bytes.empty())
            setg(first, first, first + bytes.size());
    }
};

// A single contiguous stream can double in size just past 256 MiB. Instead,
// serialize into fixed pieces. Feed Zstd the known total so readers can still
// validate the frame size before allocating. Discard input pieces as we go.
class Output final : public std::streambuf {
    static constexpr std::size_t Block = 1u << 20;
    using Pieces = std::deque<std::unique_ptr<char[]>>;
    Pieces raw;
    std::size_t (*available)();

    void CheckMemory(std::size_t bytes) const {
        if (!Fits(bytes, available()))
            throw std::bad_alloc{};
    }

    int_type overflow(int_type c) override {
        if (traits_type::eq_int_type(c, traits_type::eof()))
            return traits_type::not_eof(c);
        if (raw.size() == MaxRaw / Block)
            throw std::length_error("State exceeds uncompressed limit");
        CheckMemory(Block);
        auto* start = raw.emplace_back(std::unique_ptr<char[]>(new char[Block])).get();
        setp(start, start + Block);
        *pptr() = traits_type::to_char_type(c);
        pbump(1);
        return c;
    }

public:
    explicit Output(std::size_t (*available_)()) : available{available_} {}

    std::vector<std::uint8_t> Finish(std::size_t prefix) {
        if (raw.empty() || prefix >= MaxFile)
            throw std::length_error("Invalid state size");
        const auto last = static_cast<std::size_t>(pptr() - pbase());
        const auto length = (raw.size() - 1) * Block + last;
        setp(nullptr, nullptr);
        std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> ctx{ZSTD_createCCtx(), ZSTD_freeCCtx};
        if (!ctx || ZSTD_isError(ZSTD_CCtx_setPledgedSrcSize(ctx.get(), length)))
            throw std::runtime_error("Cannot initialize state compression");
        Pieces encoded;
        ZSTD_outBuffer out{};
        std::size_t total = prefix;
        while (!raw.empty()) {
            const bool final = raw.size() == 1;
            ZSTD_inBuffer in{raw.front().get(), final ? last : Block, 0};
            std::size_t pending;
            do {
                if (out.pos == out.size) {
                    CheckMemory(Block);
                    out = {encoded.emplace_back(std::unique_ptr<char[]>(new char[Block])).get(),
                           Block, 0};
                }
                const auto before = out.pos;
                pending = ZSTD_compressStream2(ctx.get(), &out, &in,
                                               final ? ZSTD_e_end : ZSTD_e_continue);
                if (ZSTD_isError(pending))
                    throw std::runtime_error("State compression failed");
                total += out.pos - before;
                if (total > MaxFile)
                    throw std::length_error("Compressed state too large");
            } while (in.pos < in.size || (final && pending));
            raw.pop_front();
        }
        ctx.reset();
        CheckMemory(total);
        std::vector<std::uint8_t> result(total);
        for (std::size_t at = prefix; at < total; at += Block) {
            std::memcpy(result.data() + at, encoded.front().get(), std::min(Block, total - at));
            encoded.pop_front();
        }
        return result;
    }
};

} // namespace Core::IOSState
