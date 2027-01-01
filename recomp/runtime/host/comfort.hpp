// What makes playing easier on the player ([play] in pirates.ini, the menu's Play page), done to the game from outside:
// how fast and how hard each of its parts is, its films, saves made by themselves, what is said at sea. Everything at
// its default leaves the game's memory and its time alone. On the game's thread.
#pragma once

#include <string>
#include <vector>

#include "../platform/settings.hpp"
#include "host.hpp"

namespace qilin::host::comfort {

void choose(const platform::Settings::Play& play);
void hurry(bool held);  // the player's key for it
void set_data_dir(const std::filesystem::path& folder);

void time_asked(rt::Context& c);  // the game asks for the time: its loops are known by where
void picture(rt::Context& c);     // and shows a picture

void saving(rt::Context& c);      // and begins to write a save

std::string status();  // the line at sea, in English; empty anywhere else
std::vector<std::string> crew();  // the same crew's prospects, for the menu's journal; empty without a career
const std::vector<std::string>& sea_log();
uint32_t step_ms(uint32_t step);  // how long a step of the game's that it takes so many ms for is now

}  // namespace qilin::host::comfort
