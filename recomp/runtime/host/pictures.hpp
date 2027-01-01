// The photo mode and the films (ui/game_hooks.hpp's part of them), for the run with the game's own renderer.
#pragma once

#include "../ui/game_hooks.hpp"

namespace qilin::host {

void connect_pictures(ui::GameHooks& hooks);
void finish_pictures();  // the run is over: a film under way is made whole

}  // namespace qilin::host
