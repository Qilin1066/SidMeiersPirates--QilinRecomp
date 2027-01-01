// The record of every career (ui/careers.hpp), kept in the data folder's `careers` as it is sailed: once a month of the
// game's, and as something worth remembering is done. Read from the game's memory; nothing is written there.
#pragma once

#include <filesystem>
#include <string>

#include "../ui/careers.hpp"
#include "host.hpp"
#include "settings.hpp"

namespace qilin::host::chronicle {

void set_data_dir(const std::filesystem::path& folder);
void choose(const platform::Settings::Pictures& s);  // what is told of it
void picture(rt::Context& c);                        // before each of the game's pictures
const ui::Career* now();                             // the career under way; null: none
std::string take_moment();                           // what great thing was just done, in the menu's words; empty: nothing
void finish();                                       // the run is over

}  // namespace qilin::host::chronicle
