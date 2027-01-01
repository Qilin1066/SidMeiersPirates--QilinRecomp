// The pages of a port and the captain's own, as a player wants to get around them: which one is up, keys and buttons the
// game hasn't for them, and a merchant's or a shipwright's work done for a whole fleet or hold at once. What is ordered
// goes through the game's own buttons and keys, so its prices and limits hold. On the game's thread.
#pragma once

#include <filesystem>
#include <string>

#include "../platform/settings.hpp"
#include "../ui/port_desk.hpp"
#include "host.hpp"

namespace qilin::host::desk {

void choose(const platform::Settings::Play& play);
void set_data_dir(const std::filesystem::path& folder);

void text(rt::Context& c);     // the game begins to draw a text (game::at::kText): its pages are known by where
void picture(rt::Context& c);  // it shows a page's picture, and no step of a part that is played
void played(rt::Context& c);   // a step of one that is
// A key goes down, or one of the mouse's two at its side (5 and 6), by Windows' number; true: the game isn't told.
bool key(uint32_t key, bool shift);

ui::PortDesk now();
bool trade(int32_t good, int32_t amount);  // at the merchant's: 0 (food) to 5; above 0 bought, below 0 sold
void untrade();                            // everything as it was when the merchant's page came up
void provision(int32_t months);            // food bought until it lasts for so many
void order(ui::PortOrder what, uint32_t ships);  // at the shipwright's: a bit for each ship
bool repair_all();                               // false: no shipwright's page is up

bool can_show(uint32_t place);  // on the game's map, from the page that is up
void show(uint32_t place);
int32_t shown_port();  // the one whose signboard the game's map shows, -1: none
std::string note();    // about the save marked on the game's Load or Save page, in English; empty: nothing

}  // namespace qilin::host::desk
