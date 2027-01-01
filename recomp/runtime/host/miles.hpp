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

// An IDirectSound over the mixer: what Bink plays a film's sound through.
uint32_t direct_sound_object(rt::Context& c);

}  // namespace qilin::host::win
