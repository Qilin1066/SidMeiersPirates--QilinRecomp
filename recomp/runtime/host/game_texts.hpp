// The game's own texts shown in the words of texts.txt, the player's and their mods' (platform/text_table.hpp).
#pragma once

#include "guest.hpp"

namespace qilin::host {

void load_game_texts();         // (again: as the files are now)
void list_game_texts(bool on);  // each text the game shows, from now on, put into texts-seen.txt in the data folder
// Before kText and kShowText: the text they are given is replaced.
void say_game_text(rt::Context& c, uint32_t function);

}  // namespace qilin::host
