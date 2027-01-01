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

void text(rt::Context& c);        // and to draw a text (game::at::kText)
void said(rt::Context& c);        // and to break the lines of what somebody says (game::at::kShowText)
bool letter(uint32_t typed);      // the player types a letter; false: the game isn't told
bool sleeping(rt::Context& c);    // it is about to sleep; true: it needn't
bool steps_crowd(float rate);     // the game's steps come faster than `rate` pictures a second

const std::string& hint();  // what to press now and next in a dance or a duel, in English; empty: nothing
std::string status();  // the line at sea, in English; empty anywhere else
std::vector<std::string> crew();  // the same crew's prospects, for the menu's journal; empty without a career
std::vector<std::string> prices();  // a row for each town whose prices the captain knows: its name, then the five
const std::vector<std::string>& sea_log();
const std::vector<std::string>& talk_log();  // what this captain was told
uint32_t step_ms(uint32_t step);  // how long a step of the game's that it takes so many ms for is now

}  // namespace qilin::host::comfort
