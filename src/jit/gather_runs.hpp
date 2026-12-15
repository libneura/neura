#pragma once

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace neura::jit {

// A gather as runs: each is `length` consecutive bits of one source, from
// bit `first`, followed by `repeat` more copies of the last of them. A
// sign extension is one run (the low bits, then the sign repeated), a shift
// by a constant or a bit test one run without a repeat. The lanes of the
// runs follow each other from lane 0.
struct GatherRun {
    std::uint32_t source = 0;
    std::uint8_t first = 0;
    std::uint8_t length = 0;
    std::uint8_t repeat = 0;
    unsigned lanes() const { return unsigned{length} + repeat; }
};

// The runs of `count` lanes, at most 64; `at(i)` is lane i's (source, bit)
// with a bit below 64.
template <typename At>
std::vector<GatherRun> gather_runs(std::size_t count, At&& at) {
    std::vector<GatherRun> runs;
    for (std::size_t i = 0; i < count;) {
        const std::pair<std::uint32_t, std::uint32_t> lane = at(i);
        GatherRun run{lane.first, static_cast<std::uint8_t>(lane.second), 1, 0};
        ++i;
        const auto same = [&](std::uint32_t bit) {
            if (i >= count) return false;
            const std::pair<std::uint32_t, std::uint32_t> next = at(i);
            return next.first == run.source && next.second == bit;
        };
        while (same(std::uint32_t{run.first} + run.length)) {
            ++run.length;
            ++i;
        }
        while (same(std::uint32_t{run.first} + run.length - 1)) {
            ++run.repeat;
            ++i;
        }
        runs.push_back(run);
    }
    return runs;
}

} // namespace neura::jit
