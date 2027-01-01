// The captain's book: what the player's captain has seen or been told of the Caribbean, read from the game's memory for
// the menu's Captain page, and what is done with it at sea: a course, warnings, reminders. Nothing is written there.
// On the game's thread.
#pragma once

#include <string>
#include <utility>

#include "../ui/captains_book.hpp"
#include "host.hpp"

namespace qilin::host::book {

// As things stand now; not under way while no career is. `all`: also what the captain can't know.
ui::CaptainsBook read(rt::Context& c, bool all);
bool career(const rt::Context& c);  // one is under way, and the numbers looked at are what they should be

ui::CaptainsBook::Way way_to(const rt::Context& c, uint32_t place);
std::string place_name(const rt::Context& c, uint32_t place);  // empty: none
std::string captain(const rt::Context& c);
ui::CaptainsBook::Ship flagship(const rt::Context& c);  // her damage and hands alone
int32_t hands_needed(const rt::Context& c);             // by the whole fleet
int32_t hands_room(const rt::Context& c);               // and the most it takes
int32_t hold_free(const rt::Context& c);                // tons
int32_t shipwrights_upgrade(const rt::Context& c, uint32_t place);  // what the one there fits; -1: none
// The nearest port within so many leagues where somebody sought was last seen, and who; none: no such place.
std::pair<uint32_t, std::string> somebody_near(const rt::Context& c, int32_t leagues);

// The merchant's window while it is open: where its numbers are, else 0.
uint32_t merchants_window(const rt::Context& c);
int32_t pointed_at(const rt::Context& c, uint32_t window);  // 0 to 5: the good, +8 on the merchant's side; -1: none
int32_t marked(const rt::Context& c, uint32_t window);      // the good the arrow keys chose; -1: none
bool trade(rt::Context& c, uint32_t window, int32_t pointed, int32_t most = 5000);  // as much as can be sold or bought, as its buttons do

}  // namespace qilin::host::book
