// The game for a player who sees or hears little ([access] in pirates.ini): its texts read aloud by the system's voice,
// where the ship is in words, notes for the steps of a dance, a duel and a course, and what the menu draws over the
// game for them (GameHooks). Everything at its default leaves the game alone. On the game's thread.
#pragma once

#include <optional>
#include <string>

#include "../platform/settings.hpp"
#include "../ui/game_hooks.hpp"
#include "host.hpp"

namespace qilin::host::aloud {

using Access = platform::Settings::Access;

// `language`: the one of the game's texts, its place in kMenuLanguages.
void choose(const Access& access, size_t language);

void drawn(rt::Context& c);    // the game is about to draw a text (game::at::kText)
void read(std::string words);  // one of the game's own, UTF-8: said now, and by `again`
void picture();                // a picture is shown
void pointer(float x, float y, float rested);  // on the picture, 0 to 1, and for how many seconds there
void again();                                  // the last text; while the voice speaks, it ends
std::string where();           // the ship's heading, the wind and the nearest port, in English; empty: not at sea

void dance(uint32_t beats, uint32_t beat, uint32_t next);  // the dance asks for the time
void duel(uint32_t foe_does, uint32_t captain_does);
void at_sea(rt::Context& c, int32_t course);  // a step; the port a course is set for, or -1
void left();                                  // none of these any more

std::optional<ui::GameHooks::Beat> beat();
std::optional<ui::GameHooks::Compass> compass();

}  // namespace qilin::host::aloud
