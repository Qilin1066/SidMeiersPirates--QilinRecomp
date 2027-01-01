// What makes playing easier on the player ([play] in pirates.ini, the menu's Play page), done to the game from outside:
// how fast and how hard each of its parts is, its films, saves made by themselves, what is said at sea. Everything at
// its default leaves the game's memory and its time alone. On the game's thread.
#pragma once

#include <string>
#include <vector>

#include "../platform/settings.hpp"
#include "../ui/game_hooks.hpp"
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
bool key(uint32_t pressed, bool shift);  // the player presses a key (Windows' number for it); false: the game isn't told
bool sleeping(rt::Context& c);    // it is about to sleep; true: it needn't
bool steps_crowd(float rate);     // the game's steps come faster than `rate` pictures a second

const std::string& hint();  // what to press now and next in a dance or a duel, in English; empty: nothing
std::string status();  // the line at sea, in English; empty anywhere else
const ui::CaptainsBook& captains_book();  // as things stand now
ui::Land land();                          // of the game's map
void set_course(int32_t place);           // -1: none
int32_t course();                         // the port it is for
// What the player asked to be told of: in so many months, and what is still to come.
void remind(int32_t months, const std::string& text);
std::vector<ui::GameHooks::Reminder> reminders();
void forget(size_t which);
std::string trade_hint();  // at the merchant's, and of a save on the game's own page; in English, empty anywhere else
// All of the good under the pointer there, or the one the arrow keys chose; at the shipwright's every repair; false: not there.
bool trade_all();
bool trade_marked(int32_t amount);  // so much of the one the arrow keys chose: above 0 bought

std::vector<std::string> crew();  // the same crew's prospects, for the menu's journal; empty without a career
const std::vector<std::string>& sea_log();
const std::vector<std::string>& talk_log();  // what this captain was told
uint32_t unsaved();  // seconds played in this career since it was last saved
bool save_now();     // an autosave at the next step at sea; false: not at sea
bool saves_soon();   // which hasn't come yet
uint32_t step_ms(uint32_t step);  // how long a step of the game's that it takes so many ms for is now

}  // namespace qilin::host::comfort
