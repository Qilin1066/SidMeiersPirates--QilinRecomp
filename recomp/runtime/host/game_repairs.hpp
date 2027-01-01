// What the game itself leaves undone and stops at, put right in its memory (d3d9_game.cpp, before each picture is shown).
#pragma once

#include "game_addresses.hpp"
#include "host.hpp"

namespace qilin::host {

// The engine's effects let go of textures in video memory before a device reset, unless they did so for this reset
// already, by a count that starts at 0. What they compare it with is never set: what Windows left in the block, seldom 0,
// but always 0 in fresh memory here. Then the first change of the resolution at sea fails, and the game with it.
// True once there are effects, and no more is to be done.
inline bool settle_effects(rt::Context& c) {
    const uint32_t effects = ld32(c, game::at::kEffects);
    if (!effects) return false;
    for (const uint32_t at : {effects + game::at::kEffectsLost, effects + game::at::kEffectsLost + 4})
        if (!ld32(c, at)) st32(c, at, 0xFFFFFFFF);
    return true;
}

// A page of the Piracopedia without the link last pointed at stopped the game: the word it takes for that link's name
// then is given one that copies as none (only its first byte is the game's).
inline void settle_piracopedia(rt::Context& c) {
    const uint32_t flag = ld32(c, game::at::kPiracopediaFlag);
    if (flag <= 1) st32(c, game::at::kPiracopediaFlag, (game::at::kNoString & ~0xFFu) | flag);
}

}  // namespace qilin::host
