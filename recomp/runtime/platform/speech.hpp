// The settings menu read aloud by the system's own voice (Windows' SAPI), for a player who can't read it. What is said
// next takes the place of what is being said.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace qilin::platform::speech {

bool available();       // this system has a voice for it
bool screen_reader();   // and a screen reader is running
// `language`: its place in kMenuLanguages, for a voice that speaks it. Returns at once.
void say(const std::string& words, size_t language);
void silence();         // what is being said ends, and with it the thread that says it
// For a test: how many bytes of sound the voice makes of it, unheard. 0 where there is none.
size_t spoken_bytes(const std::string& words, size_t language);

}  // namespace qilin::platform::speech
