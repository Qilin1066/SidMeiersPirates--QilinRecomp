// A merchant or a shipwright as the menu's Captain page deals with them ("In port"): the host fills it in from the game
// while one of their pages is up (host/port_desk.hpp).
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace qilin::ui {

struct PortDesk {
    enum class Who : uint8_t { Nobody, Merchant, Shipwright } who = Who::Nobody;
    std::string port;
    int32_t gold = 0, hold_free = 0, months = 0;  // months: what the food lasts for
    bool busy = false;                            // an order is still being carried out

    // The merchant's.
    struct Good {
        int32_t mine = 0, theirs = 0, price = 0, traded = 0;  // traded: bought since the page came up, below 0 sold
    };
    std::array<Good, 6> goods{};
    int32_t merchants_gold = 0;

    // The shipwright's.
    struct Ship {
        std::string name, kind;
        int32_t hull = 0, sails = 0;  // damage in percent
        int32_t hold = 0, room = 0, guns = 0, best = 0;  // best: her speed with the wind where she likes it most, in the game's measure
        int32_t repair = 0, sale = 0, fitting = 0;       // in gold; fitting: what the upgrade offered here costs her
        bool fitted = false;                             // she has it
    };
    std::vector<Ship> fleet;  // the flagship first
    std::string fits;         // the upgrade offered here; empty: none
    int32_t crew = 0;
};

enum class PortOrder : uint8_t { Repair, Fit, Sell };

}  // namespace qilin::ui
