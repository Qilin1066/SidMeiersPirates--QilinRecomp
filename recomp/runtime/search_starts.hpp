// Where a walk along a sorted list of the game's may begin, other than at its
// first place (rt::skip_cheaper, guest.hpp).
#pragma once

#include <bit>
#include <cstdint>
#include <vector>

#include "guest.hpp"

namespace qilin::rt {

// The list of a search for the cheapest way (a ship's over the map), kept in the
// order of the places' costs: each new place was looked for from the list's
// start, past thousands of others. It goes before the first that costs as much
// or more, and in the list a cost only ever falls. So whatever lies before a
// place costs no more than that place did as it was put in: one that was put in
// for less than the new one costs is a start as good as the first. The places
// are forgotten when the list is one long, as every list is once, after its
// first; those taken from it since are marked so by the game.
class SearchStarts {
public:
    static constexpr uint32_t kTaken = 0x1C, kNext = 0x24;  // in a place
    // Where to begin in `list`, whose first place is `first`, for the new `place`, which is noted.
    uint32_t start(const Mem& m, uint32_t list, uint32_t first, uint32_t place, uint32_t cost) {
        if (!ld32(m, first, kNext, 0)) forget(list);
        if (list != list_) return first;
        const uint32_t found = cheaper(m, cost);
        if (cost < kCosts) {
            at_[cost] = place;
            some_[cost / 64] |= uint64_t(1) << (cost % 64);
            words_[cost / 4096] |= uint64_t(1) << (cost / 64 % 64);
        }
        return found ? found : first;
    }

private:
    static constexpr uint32_t kCosts = 1u << 20;
    void forget(uint32_t list) {
        list_ = list;
        if (at_.empty()) at_.resize(kCosts), some_.resize(kCosts / 64), words_.resize(kCosts / 4096);
        for (size_t w = 0; w < words_.size(); ++w)
            for (; words_[w]; words_[w] &= words_[w] - 1) some_[w * 64 + size_t(std::countr_zero(words_[w]))] = 0;
    }
    // The dearest place put in for less than `cost` that is still in the list, or 0.
    uint32_t cheaper(const Mem& m, uint32_t cost) {
        if (int32_t(cost) <= 0) return 0;
        for (uint32_t below = cost < kCosts ? cost : kCosts; below;) {
            const uint32_t k = below - 1, w = k / 64;
            if (const uint64_t here = some_[w] & (~uint64_t(0) >> (63 - k % 64))) {
                const uint32_t c = w * 64 + 63 - uint32_t(std::countl_zero(here));
                if (!ld32(m, at_[c], kTaken, 0)) return at_[c];
                if (!(some_[w] &= ~(uint64_t(1) << (c % 64)))) words_[w / 64] &= ~(uint64_t(1) << (w % 64));
                below = c;
                continue;
            }
            const uint64_t lower = words_[w / 64] & ((uint64_t(1) << (w % 64)) - 1);
            below = lower ? (w / 64 * 64 + 64 - uint32_t(std::countl_zero(lower))) * 64 : w / 64 * 4096;
        }
        return 0;
    }
    uint32_t list_ = 0;
    std::vector<uint32_t> at_;             // by cost: the last place put in for it
    std::vector<uint64_t> some_, words_;  // which costs have one; which words of some_ have any
};

}  // namespace qilin::rt
