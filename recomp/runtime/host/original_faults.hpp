// Faults of the original game's own rules, found in its code and put right in its memory as its functions begin and
// return (run.cpp). What changes how the game plays is the player's choice ([play] in pirates.ini); the others only act
// where the game's numbers would overflow or its words go astray.
#pragma once

#include <algorithm>
#include <array>
#include <bit>

#include "../platform/settings.hpp"
#include "game_addresses.hpp"
#include "host.hpp"

namespace qilin::host::faults {

struct Choices {
    bool glad_crew = false;    // a crew is at its happiest right after a division
    bool escort_gold = false;  // an escort carries half the gold of the ship it guards
};
inline Choices g_choices;
inline void choose(const platform::Settings::Play& play) { g_choices = {play.glad_crew, play.escort_gold}; }

// What a town's people and soldiers, a byte each, were before a function that may add to them.
struct Towns {
    std::array<uint8_t, game::at::kTownCount> people{}, soldiers{};
};
inline void keep(rt::Context& c, Towns& was) {
    namespace at = game::at;
    for (uint32_t k = 0; k < at::kTownCount; ++k) {
        was.people[k] = ld8(c, at::kTowns + k * at::kTownSize + at::kTownPeople);
        was.soldiers[k] = ld8(c, at::kTowns + k * at::kTownSize + at::kTownSoldiers);
    }
}
// Immigrants add 10 to a town's people without a look at the 255 a byte holds, and the next ones left a large town almost
// empty; troops add 10 to the soldiers, and past 127 the game has fewer than none. Each stays at the most there can be.
inline void settle_towns(rt::Context& c, const Towns& was) {
    namespace at = game::at;
    constexpr uint8_t kMostAdded = 10;
    for (uint32_t k = 0; k < at::kTownCount; ++k) {
        const uint32_t town = at::kTowns + k * at::kTownSize;
        if (was.people[k] > 255 - kMostAdded && ld8(c, town + at::kTownPeople) < kMostAdded) st8(c, town + at::kTownPeople, 255);
        const uint8_t soldiers = ld8(c, town + at::kTownSoldiers);
        if (was.soldiers[k] > 127 - kMostAdded && was.soldiers[k] < 128 && soldiers >= 128 && soldiers < 128 + kMostAdded)
            st8(c, town + at::kTownSoldiers, 127);
    }
}

// A ship just made (its number, or -1). Its gold is a word with a sign: a payroll for many soldiers in a rich town,
// doubled as the ship gets an escort, came out below nothing.
inline void settle_gold(rt::Context& c, int32_t ship) {
    namespace at = game::at;
    if (ship < 0 || ship >= int32_t(at::kShipCount)) return;
    const uint32_t guarded = at::kFleet + uint32_t(ship) * at::kFleetSize;
    const uint32_t gold = ld16(c, guarded + at::kFleetGold);
    // The escort is made right after it, and is to have half of what the other had before its own was doubled; the game
    // takes half of whatever ship lies before the escort's place in the list.
    if (const uint32_t k = ld16(c, guarded + at::kFleetGuards); g_choices.escort_gold && k >= at::kFleetCount && k < at::kShipCount) {
        const uint32_t escort = at::kFleet + k * at::kFleetSize;
        if (ld16(c, escort) != 0xFFFF && ld16(c, escort + at::kFleetRole) == at::kEscort && int16_t(ld16(c, escort + at::kFleetGuards)) == -ship)
            st16(c, escort + at::kFleetGold, uint16_t(gold / 4));
    }
    if (gold > 32767) st16(c, guarded + at::kFleetGold, 32767);
}

// Of a ship with several improvements the town's talk always named the same one, the first in the list. While a rumour is
// put together the ship has only one of them, another each day.
struct Rumour {
    uint32_t place = 0;
    uint16_t was = 0;
};
constexpr uint16_t one_of(uint16_t upgrades, uint32_t turn) {
    const uint16_t known = upgrades & 0xFF;
    if (std::popcount(known) < 2) return upgrades;
    uint32_t left = turn % uint32_t(std::popcount(known));
    for (uint32_t k = 0; k < 8; ++k)
        if ((known >> k & 1) && left-- == 0) return uint16_t(1u << k);
    return upgrades;
}
inline Rumour begin_rumour(rt::Context& c, uint32_t sought) {
    namespace at = game::at;
    if (sought >= at::kSoughtCount) return {};
    const int32_t ship = int16_t(ld16(c, at::kSought + sought * at::kSoughtSize + at::kSoughtShip));
    if (ship <= 0 || ship >= int32_t(at::kShipCount)) return {};
    const uint32_t place = at::kFleet + uint32_t(ship) * at::kFleetSize + at::kFleetUpgrades;
    const uint16_t was = ld16(c, place), now = one_of(was, ld32(c, at::kCareerTime) / 200 + sought);
    if (now == was) return {};
    st16(c, place, now);
    return {place, was};
}

// The crew's mood (0x404810) goes by the square of the months since a division, counted from a number below 0 on all
// difficulties but the hardest: so in the first months the crew was the less happy the newer the division was. Not
// counted below 0, and the square grows from the start.
constexpr int32_t glad_discontent(int32_t discontent, int32_t difficulty) { return std::max(discontent, 4 - difficulty); }

inline Towns g_delivery, g_month;
inline Rumour g_rumour;
inline uint32_t g_discontent = 0x10000;  // none kept

inline void before(rt::Context& c, uint32_t function) {
    namespace at = game::at;
    if (function == at::kDelivery) keep(c, g_delivery);
    if (function == at::kMonthEnd) keep(c, g_month);
    if (function == at::kRumour) g_rumour = begin_rumour(c, ld32(c, c.esp + 4));
    if (function == at::kMood && g_choices.glad_crew) {
        g_discontent = ld16(c, at::kDiscontent);
        st16(c, at::kDiscontent, uint16_t(glad_discontent(int16_t(g_discontent), int32_t(ld32(c, at::kDifficulty)))));
    }
}
inline void after(rt::Context& c, uint32_t function) {
    namespace at = game::at;
    if (function == at::kDelivery) settle_towns(c, g_delivery);
    if (function == at::kMonthEnd) settle_towns(c, g_month);
    if (function == at::kNewShip) settle_gold(c, int32_t(c.eax));
    if (function == at::kRumour && g_rumour.place) st16(c, g_rumour.place, g_rumour.was), g_rumour = {};
    if (function == at::kMood && g_discontent < 0x10000) st16(c, at::kDiscontent, uint16_t(g_discontent)), g_discontent = 0x10000;
    // The log of deeds holds 999: the oldest goes for each new one, and all move down by one, but the game was told the
    // place the new one had before. What it then marks there (the nations whose governors will speak of a treaty or an
    // ultimatum the captain brought) went to an entry nobody reads.
    if (function == at::kDeedKept && c.eax == at::kDeedsMost) c.eax = at::kDeedsMost - 1;
}

}  // namespace qilin::host::faults
