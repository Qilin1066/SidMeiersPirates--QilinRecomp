// The sound's side of the library that the rest of the runtime sees (miles.cpp, sound_output.cpp, win32_dsound.cpp).
#pragma once

#include <cstdint>

#include "guest.hpp"

namespace qilin::host::win {

// Called as the game opens and closes its sound driver. Without them the mix runs unheard.
void set_sound_output(void (*open)(), void (*close)());
// The mix to the player's own device, through platform::AudioOut (sound_output.cpp; 48 kHz stereo).
void use_sound_device(const char* device);
void change_sound_device(const char* device);  // another from now on, also while the game plays

// How long after the mix its sound is heard, in milliseconds: a film's pictures wait for as long, and by the player's
// own word for longer (a wireless headset or a television says nothing of its delay).
void set_sound_delay(uint32_t (*milliseconds)());
void set_film_delay(uint32_t milliseconds);
// A piece of music that comes again goes on where it was broken off, not from its beginning.
void set_music_goes_on(bool on);
void set_music_even(bool on);  // the ports' pieces as loud as each other, from the next on
bool music_plays();            // a piece of the game's own, now

// An IDirectSound over the mixer: what Bink plays a film's sound through.
uint32_t direct_sound_object(rt::Context& c);

}  // namespace qilin::host::win
