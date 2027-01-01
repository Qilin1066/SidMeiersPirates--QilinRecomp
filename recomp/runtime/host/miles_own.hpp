// Sounds of the runtime's own beside the game's: notes that say something to a player who can't see it, and music at sea,
// where the game has none. On the game's threads.
#pragma once

#include <cstdint>
#include <filesystem>

#include "../platform/settings.hpp"

namespace qilin::host::win::own_sounds {

// A short note of that pitch. `side`: -1 left to 1 right; `after`: milliseconds from now.
void note(float pitch, uint32_t milliseconds, float side, float volume = 0.5f, uint32_t after = 0);

// Where the pieces come from; `folder`: the player's own.
void choose_sea_music(platform::Settings::SeaMusic from, const std::filesystem::path& folder);
// A step at sea, in no battle: `volume` is the game's own for music, 0 to 1. And anywhere else, looked at with each picture.
void at_sea(float volume);
void not_at_sea(bool at_once);

}  // namespace qilin::host::win::own_sounds
