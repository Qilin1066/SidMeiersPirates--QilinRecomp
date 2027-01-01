// Help inside the game's scenes ([play] in pirates.ini, the menu's Play page), and what in them goes by the pictures shown
// where it should go by time. Done to the game from outside, on its thread; comfort.cpp calls these.
#pragma once

#include <string>

#include "../platform/settings.hpp"
#include "host.hpp"

namespace qilin::host::scenes {

using Play = platform::Settings::Play;

void dance(rt::Context& c, const Play& play);  // the dance asks for the time, first after a picture
void duel(rt::Context& c, const Play& play);   // and the duel
void sea(rt::Context& c, const Play& play);    // and a step at sea
void left(rt::Context& c);                     // a picture without any of these

// A Sleep of the game's. True: it isn't wanted.
bool slept(rt::Context& c, const Play& play);
bool passing();  // since the last call, a scene to be passed over quickly slept

// What to press now and next, in English, a line each; empty: nothing to say.
const std::string& hint();

}  // namespace qilin::host::scenes
