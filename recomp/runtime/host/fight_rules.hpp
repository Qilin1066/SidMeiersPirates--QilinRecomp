// What the help in battles, on land and in a town one sneaks through reckons out of the game's own numbers (fight_help.cpp).
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <string>

namespace qilin::host::fight {

// The game's angles: a whole turn in 32 bits, clockwise.
inline constexpr int32_t kQuarter = 0x40000000;
inline int32_t degrees(int32_t angle) { return int32_t(int64_t(angle) * 360 / (int64_t(1) << 32)); }
inline uint32_t apart(int32_t angle) { return angle < 0 ? 0u - uint32_t(angle) : uint32_t(angle); }

// How the game measures a distance: the longer side and half the shorter.
inline int32_t distance(int32_t dx, int32_t dy) {
    const int64_t x = std::abs(int64_t(dx)), y = std::abs(int64_t(dy));
    return int32_t(std::min<int64_t>((std::max(x, y) * 2 + std::min(x, y)) / 2, INT32_MAX));
}

// How far the ship has still to turn for her guns to bear on what lies `bearing` off her bow, in degrees: to the right above
// 0, to the left below; 0: they bear. They do within `arc` of straight abeam.
inline int32_t turn_to_bear(int32_t bearing, int32_t arc) {
    const uint32_t off = apart(bearing), quarter = uint32_t(kQuarter);
    const int32_t right = bearing < 0 ? -1 : 1;
    if (off > quarter + uint32_t(arc)) return right * degrees(int32_t(off - quarter));
    if (off + uint32_t(arc) < quarter) return -right * degrees(int32_t(quarter - off));
    return 0;
}

// How near the battle is to ending in the dusk, in percent: after `steps` without a shot, with the sun `hour` past midnight
// in the game's measure (0x4791AB and 0x479265).
inline int32_t way_out(int32_t away, int32_t steps, int32_t hour) {
    const int32_t dusk = std::clamp(std::abs(1200 - hour) - 500, 0, 1000);
    const int32_t ends = 2 * (5000 - steps - dusk);
    return ends <= 0 ? 100 : std::clamp(int32_t(int64_t(away / 100) * 100 / ends), 0, 100);
}

// What an enemy captain is about, as the game decides it each step (0x478730).
enum class Means : uint8_t { Fight, Board, Flee, Strike, Escort };
struct Side {
    int32_t sails = 0, hull = 0, crew = 0, worth = 0, guns = 0, speed = 0, nation = 0;
};
// `table`: the game's, of 27, by who has the better sails, crew and guns. `reach`: of her round shot; `mine`: the player's ship.
inline Means means(const Side& hers, const Side& mine, const std::array<int8_t, 27>& table, int32_t away, int32_t reach, bool bears) {
    const auto better = [](int32_t a, int32_t b, int32_t more, int32_t less) { return a * less > b * more ? 1 : b * less > a * more ? -1 : 0; };
    const int32_t sails = better(100 - hers.sails, 100 - mine.sails, 3, 2);
    int32_t crew = better(hers.crew * hers.worth, mine.crew * mine.worth, 2, 1);
    if (hers.nation == 4) crew = 1;
    if (hers.nation >= 5) crew = -1;
    const auto served = [](const Side& s) { return std::min(std::max(s.guns, 0), s.crew / 2); };
    const int32_t guns = better(served(hers), served(mine), 3, 2);
    int32_t is = table[size_t(13 + guns + 3 * crew + 9 * sails)];
    if (is == 3 && hers.nation == 4) is = 0;
    if (is == 0 && hers.guns == 0) is = 2;
    if (guns == -1 && crew == -1 && sails == 0 && hers.speed < mine.speed && hers.guns) is = 0;
    if (hers.sails >= 100) is = 3;
    if (is == 2 && away < 4000 && mine.speed > hers.speed) is = 0;
    if (hers.crew == 0) is = 3;
    else if (is == 0 && hers.hull < mine.hull && away > int64_t(reach) * (mine.guns + 4) / (hers.guns + 4) && !bears) is = 1;
    return Means(std::clamp(is, 0, 4));
}

// Where something is, for who looks `bearing` away from it.
inline const char* whither(int32_t bearing) {
    static constexpr const char* kWhere[] = {"ahead", "ahead to the right", "to the right", "behind to the right",
                                             "behind", "behind to the left", "to the left", "ahead to the left"};
    return kWhere[(uint32_t(bearing) + 0x10000000u) >> 29];
}

// How a company on land bears up: the game's word for it.
inline const char* spirit(int32_t lost) {
    return lost >= 100 ? "routed" : lost >= 75 ? "panicked" : lost >= 50 ? "wavering" : lost >= 25 ? "angry" : "steady";
}
inline const char* company(int32_t kind) {
    static constexpr const char* kKinds[] = {"Pirates", "Buccaneers", "Infantry", "Cavalry", "Artillery", "Archers", "Company", "Scouts", "Guards", "Officers"};
    return kind >= 0 && kind < 10 ? kKinds[kind] : "Company";
}

}  // namespace qilin::host::fight
