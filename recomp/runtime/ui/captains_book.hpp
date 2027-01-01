// What the captain knows of the world, for the menu's Captain page: the host fills it in from the game's memory
// (host/captains_book.hpp) while a career is under way, and the menu shows it.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace qilin::ui {

// How far two places of the game's map lie apart, in leagues (0x45FCB0 and the signs at sea).
constexpr int32_t leagues(int32_t x, int32_t y) {
    x = x < 0 ? -x : x, y = y < 0 ? -y : y;
    return 5 * (std::max(x, y) + std::min(x, y) / 2);
}

struct CaptainsBook {
    static constexpr size_t kGoods = 6;    // food, luxuries, goods, spice, sugar, cannons
    static constexpr int32_t kNations = 4;  // Spain, England, France, the Dutch; above them pirates, Indians and Jesuits

    struct Way {
        int32_t leagues = 0;
        uint32_t to = 0;  // 0 north, then clockwise in eighths
    };
    struct Port {
        uint32_t place = 0;  // the game's own number of it
        int32_t x = 0, y = 0;
        std::string name;
        int32_t nation = 0;
        Way way;
        int32_t people = 0, soldiers = 0, wealth = 0;  // wealth: 0 to 3
        bool market = false, visited = false, known = false;
        std::array<int32_t, kGoods> prices{};
        int32_t upgrade = -1;   // what its shipwright can fit; -1: not known, or none
        int32_t daughter = -1;  // how far the captain is with the governor's: 0 and more; -1: not met
        int32_t beauty = 0;     // 0 to 3
        // What only somebody who sees everything knows.
        int32_t merchants_gold = 0, recruits = 0;
        std::array<int32_t, kGoods> stock{};
    };
    struct Ship {
        std::string name, kind;
        int32_t crew = 0, needed = 0, room = 0, hold = 0, hull = 0, sails = 0;  // hull and sails: damage in percent
        int32_t guns = 0, best = 0;  // the most she takes; her speed with the best wind for her, in the game's measure
        uint32_t upgrades = 0;       // a bit for each
    };
    struct Nation {
        int32_t standing = 0, rank = 0;
        std::array<int32_t, kNations> towards{};  // the other nations: below 0 at war, above 0 a treaty
    };
    struct Person {
        std::string name, ship, seen, going, home;  // empty: not known; `going`: on the way there from `seen`
        int32_t months_ago = -1;                    // since seen; -1: not seen
        uint32_t place = UINT32_MAX;                // the number of `seen`
        Way way;
    };
    struct Quest {
        int32_t kind = 0;     // 0 treasure, 1 a relative, 2 a lost city, 3 a hideout
        int32_t missing = 0;  // pieces of its map, of four
    };
    struct Deed {
        std::string text;
        int32_t time = 0;
    };
    // How often, from the game's log of the career.
    struct Counts {
        int32_t taken = 0, sunk = 0, sacked = 0, promotions = 0, pirates = 0, treasures = 0, criminals = 0, relatives = 0, cities = 0,
                 suitors = 0, marooned = 0, jailed = 0, visited = 0;
        std::array<int32_t, 8> taken_from{};  // by nation
    };

    bool under_way = false;
    std::string captain, date;
    int32_t time = 0, first_year = 0;
    std::array<int32_t, kGoods> hold{};  // what the fleet carries
    int32_t crew = 0, gold = 0, hold_room = 0, hold_all = 0, crew_needed = 0, crew_room = 0;
    int32_t wealth = 0, acres = 0, next_wealth = 0;  // next_wealth: what one more point of fame for it takes; 0: all there is
    uint32_t specialists = 0;
    std::vector<Port> ports;
    std::vector<Ship> fleet;
    std::array<Nation, kNations> nations{};
    std::vector<Person> people;
    std::vector<Quest> quests;
    std::vector<Deed> milestones;
    Counts counts;
    int32_t course = -1;  // the place a course is set for
    // The game's own words, in its language; empty where it couldn't be asked.
    std::array<std::string, 8> upgrade_names, upgrade_effects, specialist_names;
    std::array<std::string, 11> rank_names;
    std::array<std::string, 27> kind_names;  // of ships
};

}  // namespace qilin::ui
