// Help in battles, on land and in a town one sneaks through (see fight_help.hpp).
#include "fight_help.hpp"

#include <array>
#include <chrono>
#include <cmath>
#include <numbers>
#include <utility>

#include "comfort_rules.hpp"
#include "fight_rules.hpp"
#include "game_addresses.hpp"
#include "../platform/saves.hpp"
#include "../ui/menu_text.hpp"
#include "win32_window.hpp"
#include "winhost.hpp"

namespace qilin::host::fight {
namespace {

namespace at = game::at;
using text::filled;

int32_t whole(const rt::Context& c, uint32_t a) { return int32_t(ld32(c, a)); }
int32_t word(const rt::Context& c, uint32_t a) { return int16_t(ld16(c, a)); }
void line(std::string& all, const std::string& one) { all += (all.empty() ? "" : "\n") + one; }

// The game's angle from one place to another, as it has headings: 0 is up the map, clockwise from there.
int32_t angle(int32_t dx, int32_t dy) {
    if (!dx && !dy) return 0;
    return int32_t(uint32_t(int64_t(std::atan2(double(dx), double(dy)) / (2 * std::numbers::pi) * 4294967296.0)));
}
int32_t less(int32_t a, int32_t b) { return int32_t(uint32_t(a) - uint32_t(b)); }

// ---- At sea.
constexpr uint32_t ship(uint32_t side, uint32_t which) { return at::kBattleShips + (side * 4 + which) * at::kBattleShipSize; }
int32_t reach(const rt::Context& c, uint32_t s, int32_t shot) {
    const int32_t longer = (ld32(c, s + at::kShipExtras) >> 6) & 1;
    return whole(c, at::kShotReach + 4 * uint32_t(std::clamp(shot, 0, 2) + 4 * longer)) * 100000;
}
bool afloat(const rt::Context& c, uint32_t s) { return (ld32(c, s + at::kShipFlags) & 2) && whole(c, s + at::kShipHull) < 100; }
Side side_of(const rt::Context& c, uint32_t s) {
    return {whole(c, s + at::kShipSails), whole(c, s + at::kShipHull), whole(c, s + at::kShipCrew), whole(c, s + at::kShipWorth), whole(c, s + at::kShipGuns),
            whole(c, s + at::kShipSpeed), whole(c, s + at::kShipNation)};
}
struct Foe {
    uint32_t ship = 0;
    int32_t away = 0, bearing = 0;  // as the player's ship has her
    int32_t mine = 0;               // and she that one
};
Foe nearest(const rt::Context& c) {
    Foe is;
    const uint32_t me = ship(0, 0);
    for (uint32_t k = 0; k < 2; ++k) {
        const uint32_t s = ship(1, k);
        if (!afloat(c, s)) continue;
        const int32_t dx = less(whole(c, s + at::kBattleX), whole(c, me + at::kBattleX)), dy = less(whole(c, s + at::kBattleY), whole(c, me + at::kBattleY));
        const int32_t away = distance(dx, dy);
        if (is.ship && away >= is.away) continue;
        is = {s, away, less(angle(dx, dy), whole(c, me + at::kShipHeading)), less(angle(-dx, -dy), whole(c, s + at::kShipHeading))};
    }
    return is;
}
// (A step takes 31 ms.)
std::string seconds(int32_t steps) { return std::to_string((steps * 31 + 999) / 1000); }

uint32_t g_fire = 0;  // the key that is to fire once the guns are loaded; 0: none
int32_t g_reload = 0;
int32_t g_hurt = 2;  // how badly the captain's ship was damaged a step ago (at first: nothing to tell)
int32_t g_foe_did = 0;
uint32_t g_seen = 0;

constexpr uint16_t kShort = 0x9000;

}  // namespace

std::string at_sea(rt::Context& c, const Play& play) {
    const uint32_t me = ship(0, 0);
    const int32_t left = whole(c, me + at::kShipReload);
    if (!left && g_reload > 0 && play.rumble_cues) win::shake(0x4000, kShort, 180);
    g_reload = left;
    if (g_fire && !(ld32(c, at::kCareerFlags) & at::kPausedAtSea) && !left) win::press_again(std::exchange(g_fire, 0));
    if (play.warn_damage) {
        const int32_t hull = whole(c, me + at::kShipHull), sails = whole(c, me + at::kShipSails), hurt = hull >= 50 ? 2 : sails >= 50 ? 1 : 0;
        if (std::exchange(g_hurt, hurt) < hurt) platform::saves::tell(hurt == 2 ? "Her hull is badly damaged." : "Her sails are badly damaged.");
    }
    if (!play.battle_mine && !play.battle_foe && !play.battle_odds && !play.battle_away) return {};
    if (!afloat(c, me)) return {};
    const Foe foe = nearest(c);
    std::string all;
    const Side mine = side_of(c, me);
    if (play.battle_mine) {
        std::string guns = mine.guns <= 0 || mine.crew <= 0 ? std::string("My guns: none") : !left ? std::string("My guns: loaded") : filled("My guns: loaded in {0} s", {seconds(left)});
        if (g_fire) guns = filled("My guns fire in {0} s", {seconds(left)});
        line(all, guns);
        if (foe.ship) {
            // How far off abeam the guns can still be laid, by the difficulty (0x477FE9).
            constexpr int32_t kArcs[] = {8, 5, 3, 2, 2, 2}, kFive = 0x38E38E3;
            const int32_t arc = kArcs[std::min(ld32(c, at::kDifficulty) + (ld32(c, at::kPlayMode) != 1 ? 1 : 0), 5u)] * kFive;
            const int32_t turn = turn_to_bear(foe.bearing, arc), far = reach(c, me, whole(c, me + at::kShipShot));
            if (far > 0 && foe.away > far) line(all, filled("She is out of reach: {0}% too far", {std::to_string(int64_t(foe.away - far) * 100 / far + 1)}));
            else if (turn) line(all, filled(turn > 0 ? "Turn right to bear: {0} degrees" : "Turn left to bear: {0} degrees", {std::to_string(std::max(std::abs(turn), 1))}));
            else line(all, "My guns bear on her");
        }
        std::array<int32_t, 16> table{};
        const uint32_t kind = ld32(c, me) % 9;
        for (uint32_t k = 0; k < 16; ++k) table[k] = int8_t(ld8(c, at::kWindTable + 16 * kind + k));
        const uint32_t to_wind = ld32(c, me + at::kShipHeading) - ld32(c, at::kBattleWind);
        line(all, filled("Speed in this wind: {0}% of her best", {std::to_string(comfort::wind_used(table, to_wind))}));
        if (const int32_t turn = comfort::turn_for_speed(table, to_wind)) line(all, filled(turn > 0 ? "Faster to the right: {0} degrees" : "Faster to the left: {0} degrees", {std::to_string(std::abs(turn))}));
    }
    if (!foe.ship) return all;
    const Side hers = side_of(c, foe.ship);
    if (play.battle_foe) {
        std::array<int8_t, 27> table{};
        for (uint32_t k = 0; k < 27; ++k) table[k] = int8_t(ld8(c, at::kEnemyMeans + k));
        static constexpr const char* kMeans[] = {"She means to fight", "She means to board you", "She flees", "She is about to surrender", "She guards another ship"};
        constexpr int32_t kAbeam = 0xE38E38E;
        const bool second = foe.ship != ship(1, 0), bears = turn_to_bear(foe.mine, kAbeam) == 0;
        const Means does = second ? Means::Escort : means(hers, mine, table, foe.away, reach(c, foe.ship, 0), bears);
        line(all, kMeans[size_t(does)]);
        const int32_t hers_left = whole(c, foe.ship + at::kShipReload);
        line(all, hers.guns <= 0 || hers.crew <= 0 ? std::string("Her guns: none") : !hers_left ? std::string("Her guns: loaded") : filled("Her guns: loaded in {0} s", {seconds(hers_left)}));
        line(all, filled("Damage to her: hull {0}%, sails {1}%", {std::to_string(std::clamp(hers.hull, 0, 100)), std::to_string(std::clamp(hers.sails, 0, 100))}));
    }
    if (play.battle_odds) {
        // (A man counts for more on a well-trained ship, by what the game multiplies the crews with.)
        const int64_t we = int64_t(std::max(mine.crew, 0)) * std::max(mine.worth, 1), they = int64_t(std::max(hers.crew, 0)) * std::max(hers.worth, 1);
        line(all, filled("If boarded: my {0} men against her {1}", {std::to_string(std::max(mine.crew, 0)), std::to_string(std::max(hers.crew, 0))}));
        line(all, we > they * 2 ? "My crew is far stronger" : we * 4 > they * 5 ? "My crew is stronger" : we * 5 >= they * 4 ? "The crews are equal" : we * 2 >= they ? "Her crew is stronger" : "Her crew is far stronger");
    }
    if (play.battle_away)
        line(all, filled("On the way out of this battle: {0}%", {std::to_string(way_out(foe.away, whole(c, at::kBattleQuiet), whole(c, at::kHour)))}));
    return all;
}

bool chasing(const rt::Context& c) {
    const Foe foe = nearest(c);
    return foe.ship && foe.away > std::max(reach(c, ship(0, 0), 0), reach(c, foe.ship, 0));
}

// ---- On land. A company's place among the 16 of its side.
namespace {
constexpr uint32_t company_at(uint32_t side, uint32_t which) { return at::kCompanies + (side * 16 + which) * at::kCompanySize; }
bool stands(const rt::Context& c, uint32_t u) { return word(c, u) != -1 && word(c, u + at::kCompanyMen) > 0 && word(c, u + at::kCompanyLost) < 100; }
std::string told(const rt::Context& c, uint32_t u) {
    return filled("{0} {1}, {2}", {std::to_string(word(c, u + at::kCompanyMen) * whole(c, at::kCompanyScale)), text::say(company(word(c, u))), text::say(spirit(word(c, u + at::kCompanyLost)))});
}
}  // namespace

std::string on_land(rt::Context& c, const Play& play) {
    std::string all;
    if (whole(c, at::kLandBalance) != 0) return all;  // (won or lost)
    const uint32_t chosen = ld32(c, at::kLandChosen);
    const bool mine = whole(c, at::kLandSide) == 0;
    if (play.land_units) {
        uint32_t count = 0, waiting = 0;
        std::string companies;
        for (uint32_t k = 0; k < 16; ++k) {
            const uint32_t u = company_at(0, k);
            if (!stands(c, u)) continue;
            ++count;
            const int32_t moves = word(c, u + at::kCompanyMoves);
            const bool moved = (ld32(c, u + at::kCompanyFlags) & 0x1000) != 0 || moves <= 0;
            waiting += moved ? 0 : 1;
            std::string one = (k == chosen ? "> " : "   ") + told(c, u);
            if (const int32_t far = int8_t(ld8(c, at::kCompanyKinds + 7 * uint32_t(std::clamp(word(c, u), 0, 9)) + 4)); far > 1) one += ", " + filled(text::say("range {0}"), {std::to_string(far)});
            one += ", " + (moved || !mine ? text::say("done") : filled(text::say("moves {0}"), {std::to_string(moves)}));
            line(companies, one);
        }
        if (count) line(all, mine ? filled("My turn: {0} of {1} still to move", {std::to_string(waiting), std::to_string(count)}) : std::string("The enemy's turn")), line(all, companies);
    }
    if (play.land_target && mine && chosen < 16) {
        // (Who its fire would hit now: its companies' list, and which of them is picked.)
        const uint32_t picked = ld32(c, at::kLandPicked), many = ld32(c, at::kLandTargets);
        if (many && many <= 16 && picked < many)
            if (const uint32_t k = ld32(c, at::kLandTargetList + 4 * picked); k < 16 && stands(c, company_at(1, k))) line(all, filled("Aimed at: {0}", {told(c, company_at(1, k))}));
    }
    return all;
}

bool enemys_turn(const rt::Context& c) { return whole(c, at::kLandSide) == 1; }

// ---- In a town at night. 32 people of 0x44 bytes, the captain the first.
std::string in_town(rt::Context& c, const Play& play) {
    const int32_t alarm = whole(c, at::kAlarm);
    uint32_t seen = 0, guard = 0;
    int32_t near = 0;
    const int32_t x = whole(c, at::kPeople + 4), y = whole(c, at::kPeople + 8);
    for (uint32_t k = 1; k < 32; ++k) {
        const uint32_t p = at::kPeople + k * at::kPersonSize;
        const uint32_t flags = ld32(c, p + at::kPersonFlags);
        if (!ld32(c, p) || flags & 0x20) continue;
        if (ld32(c, p + at::kPersonSees)) ++seen;
        const int32_t away = distance(less(whole(c, p + 4), x), less(whole(c, p + 8), y));
        if (!guard || away < near) guard = p, near = away;
    }
    if (seen > g_seen && play.rumble_cues) win::shake(kShort, 0x6000, 250);
    g_seen = seen;
    if (!play.sneak_line) return {};
    std::string all;
    line(all, seen ? "A guard sees you" : alarm > 0 ? "They look for you" : "Nobody has noticed you");
    if (alarm > 0) line(all, filled("Alarm: {0}%", {std::to_string(std::clamp(alarm / 10, 1, 100))}));
    if (guard)
        line(all, filled("Nearest guard: {0} steps, {1}", {std::to_string((near + 500) / 1000), text::say(whither(less(angle(less(whole(c, guard + 4), x), less(whole(c, guard + 8), y)), whole(c, at::kPeople + at::kPersonHeading))))}));
    return all;
}

void duel(rt::Context& c, const Play& play) {
    const int32_t does = ld32(c, at::kFoeTime) < 1000 ? whole(c, at::kFoeDoes) : 0;
    const bool attacks = does == 1 || does == 7 || does == 8;
    if (attacks && does != g_foe_did && play.rumble_cues) win::shake(0, kShort, 120);
    g_foe_did = attacks ? does : 0;
}

std::string ship_near(rt::Context& c) {
    const uint32_t which = ld32(c, at::kNearestShip);
    constexpr int32_t kAttackable = 150;
    if (which >= at::kFleetMost || whole(c, at::kNearestDistance) >= kAttackable) return {};
    const uint32_t s = at::kShipKind + which * at::kFleetShipSize;
    const int32_t nation = word(c, s + 4);
    static constexpr const char* kNations[] = {"Spain", "England", "France", "Netherlands"};
    const std::string armed = filled("{0} guns, {1} men", {std::to_string(word(c, s + 0x28)), std::to_string(word(c, s + 0x26))});
    if (nation < 0 || nation > 3) return "Ship near: " + armed;
    const bool war = word(c, at::kStanding + 2 * uint32_t(nation)) < 0;
    return "Ship near: " + armed + "\n" + filled(war ? "She sails for your enemy: {0}" : "An attack on her would cost you the favour of: {0}", {kNations[nation]});
}

bool key(const uint8_t* memory, const Play& play, Where where, uint32_t key, bool shift) {
    const auto at32 = [&](uint32_t a) { return int32_t(uint32_t(memory[a]) | uint32_t(memory[a + 1]) << 8 | uint32_t(memory[a + 2]) << 16 | uint32_t(memory[a + 3]) << 24); };
    constexpr uint32_t kSpace = 0x20, kMiddle = 0x0C, kPageDown = 0x22;
    if (where == Where::Sea && play.fire_waits && (key == kSpace || key == kMiddle)) {
        const uint32_t me = ship(0, 0);
        if (at32(me + at::kShipReload) <= 0 || at32(me + at::kShipGuns) <= 0 || at32(at::kCareerFlags) & int32_t(at::kPausedAtSea)) return true;
        g_fire = key;
        return false;
    }
    if (where == Where::Land && play.ask_withdraw && key == kPageDown && shift && !at32(at::kLandBalance)) {
        static std::chrono::steady_clock::time_point pressed{};
        const auto now = std::chrono::steady_clock::now();
        if (now - std::exchange(pressed, now) < std::chrono::seconds(5)) return pressed = {}, true;
        platform::saves::tell("This gives up the battle and withdraws your men: press it again to do so.");
        return false;
    }
    return true;
}

void left() { g_fire = 0, g_reload = 0, g_foe_did = 0, g_seen = 0, g_hurt = 2; }

}  // namespace qilin::host::fight
