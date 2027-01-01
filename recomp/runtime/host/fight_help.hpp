// What the player is told during a battle at sea, one on land and the way through a town at night, where they have asked for
// it (the menu's Play page); and the keys that wait, or are asked about, there. On the game's thread; everything off by
// default, and then nothing of the game's is read or written.
#pragma once

#include <cstdint>
#include <string>

#include "../platform/settings.hpp"
#include "host.hpp"

namespace qilin::host::fight {

using Play = platform::Settings::Play;

// Once a step of each: what is to stand over the picture, in English, a line each.
std::string at_sea(rt::Context& c, const Play& play);
std::string on_land(rt::Context& c, const Play& play);
std::string in_town(rt::Context& c, const Play& play);
void duel(rt::Context& c, const Play& play);
// The ship that could be attacked now, while sailing; empty: none.
std::string ship_near(rt::Context& c);

bool chasing(const rt::Context& c);     // in a battle at sea: no ship within the reach of any gun
bool enemys_turn(const rt::Context& c);  // in one on land
// A key goes down in a battle at sea or on land; false: the game isn't to hear of it (yet).
enum class Where : uint8_t { Else, Sea, Land };
bool key(const uint8_t* memory, const Play& play, Where where, uint32_t key, bool shift);
void left();  // another part of the game, or a page

}  // namespace qilin::host::fight
