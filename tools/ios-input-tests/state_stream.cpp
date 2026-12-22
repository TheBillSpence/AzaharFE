// SPDX-License-Identifier: GPL-3.0-or-later
// Build with C++20, -Isrc -lzstd -lboost_serialization.
#include <cassert>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <boost/serialization/binary_object.hpp>
#include "common/archives.h"
#include "core/ios_state_stream.h"

using namespace Core::IOSState;
static constexpr std::size_t MiB = 1u << 20;
static std::size_t available = 1024 * MiB;
static std::size_t FreeBytes() { return available; }

int main() {
    assert(!Fits(0, 1024 * MiB) && !Fits(MaxRaw + 1, 1024 * MiB));
    assert(!Fits(512 * MiB, 512 * MiB) && Fits(267 * MiB, 512 * MiB));
    assert(!Fits(SIZE_MAX, SIZE_MAX));
    std::mt19937 rng(197);
    for (auto n : {std::size_t{1}, MiB - 1, MiB, MiB + 1, 7 * MiB + 137}) {
        std::vector<uint8_t> source(n);
        for (auto& b : source)
            b = static_cast<uint8_t>(rng());
        for (int pass = 0; pass < 2; ++pass) {
            if (pass) std::fill(source.begin(), source.end(), 23);
            for (bool archive : {false, true}) {
                Output pieces(FreeBytes);
                std::ostream output(&pieces);
                std::ostringstream expected(std::ios::binary);
                for (std::ostream* stream : {&output, static_cast<std::ostream*>(&expected)}) {
                    if (archive) {
                        oarchive oa(*stream);
                        oa << boost::serialization::make_binary_object(source.data(), n);
                    } else {
                        stream->write(reinterpret_cast<char*>(source.data()), n);
                    }
                    assert(*stream);
                }
                auto data = pieces.Finish(256);
                auto compressed = std::span{data}.subspan(256);
                auto raw = expected.str();
                assert(ZSTD_getFrameContentSize(compressed.data(), compressed.size()) == raw.size());
                std::vector<uint8_t> plain(raw.size());
                assert(ZSTD_decompress(plain.data(), plain.size(), compressed.data(), compressed.size()) == raw.size());
                assert(!std::memcmp(plain.data(), raw.data(), raw.size()));
                Input view(plain);
                std::istream input(&view);
                std::vector<uint8_t> restored(n);
                if (archive) {
                    iarchive ia(input);
                    ia >> boost::serialization::make_binary_object(restored.data(), n);
                } else {
                    input.read(reinterpret_cast<char*>(restored.data()), n);
                }
                assert(restored == source);
                assert(input.peek() == EOF);
            }
        }
    }
    for (bool fail_at_finish : {false,true}) {
        available = fail_at_finish ? MaxRaw : Headroom;
        Output pieces(FreeBytes);
        std::ostream out(&pieces);
        out.exceptions(std::ios::badbit | std::ios::failbit);
        bool stopped{};
        try {
            out.put('x');
            available = Headroom;
            (void)pieces.Finish(256);
        } catch (const std::exception&) { stopped = true; }
        assert(stopped);
    }
    std::cout << "20 state round trips, block boundaries and low-memory cancellation passed\n";
}
