// The game's map on a picture wider than 4:3 (docs/graphics.md, "The map").
//
// The map is a drawing of 2048, 4096 or 6144 pixels across, by the zoom, of which the game shows 1024 by 646 on its 2D's
// plane. On a wider picture more of it is drawn at both sides, as large as in the middle, by the game's own function; the
// place it is scrolled to stays where the picture ends with the drawing, the torn lower edge goes on to the picture's
// sides, and its corner with the buttons stands at the right one (hud_layout.hpp moves what the game draws there, and
// here go the zones it asks for the pointer). At 4:3 nothing is touched.
//
// Everything here runs on the game's thread.
#pragma once

#include <cstdint>

#include "guest.hpp"

namespace qilin::host::wide_map {

// rt::before_entry and rt::instead_of for the functions game_addresses.hpp names.
void before(rt::Context& c, uint32_t function);
bool instead(rt::Context& c, uint32_t function);

}  // namespace qilin::host::wide_map
