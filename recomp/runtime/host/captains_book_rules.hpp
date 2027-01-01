// What the game works out of its world's numbers, for the captain's book (captains_book.cpp), as its own code does.
#pragma once

#include <algorithm>
#include <cstdint>

#include "../ui/captains_book.hpp"

namespace qilin::host::book {

using ui::leagues;
// The way there by the compass's eighths, clockwise from the north; the map's y grows to the north (Havana has 184, Cartagena 38).
constexpr uint32_t way(int32_t x, int32_t y) {
    const int32_t across = x < 0 ? -x : x, upward = y < 0 ? -y : y;
    // (tan 22.5 degrees is 0.414)
    const bool sideways = across * 1000 > upward * 414, upright = upward * 1000 > across * 414;
    if (sideways && upright) return x > 0 ? (y > 0 ? 1 : 3) : (y < 0 ? 5 : 7);
    return sideways ? (x > 0 ? 2 : 6) : (y < 0 ? 4 : 0);
}

// The least crew a ship sails well with (0x45BA40): `need` is its kind's, a larger number in a class a quarter more.
constexpr int32_t crew_needed(int32_t kind, int32_t need, int32_t damage, int32_t difficulty) {
    const int32_t n = need + kind / 9 * need / 4;
    return 2 * n + damage * (difficulty + 2) * n * 2 / 300;
}

// What a shipwright can fit, which the game makes of a number of the town's and the town's place in its list.
constexpr int32_t shipwright(uint32_t number, uint32_t town) { return int32_t((number + town) & 7); }

// The wealth that brings the next point of fame: 1,000, 3,000, 6,000 ... to the 24th; 0 past it (0x43FDC6).
constexpr int32_t next_wealth(int32_t wealth) {
    int32_t all = 0;
    for (int32_t k = 1; k <= 24; ++k)
        if (all += 1000 * k; wealth < all) return all;
    return 0;
}

// The service to a crown that its next rank takes (0x40CE7A), less what a governor's own favour adds.
constexpr int32_t service_for(int32_t rank) { return (rank + 1) * (rank + 1) / 2 + (rank == 9 ? 0 : rank); }

static_assert(leagues(3, -4) == 25 && way(0, 5) == 0 && way(4, 4) == 1 && way(9, 1) == 2 && way(-3, -3) == 5);
static_assert(next_wealth(0) == 1000 && next_wealth(1000) == 3000 && next_wealth(300000) == 0);

}  // namespace qilin::host::book
