// What the game itself leaves undone and stops at, put right in its memory (d3d9_game.cpp, before each picture is shown).
#pragma once

#include <string>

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

// "The governor's daughter is held hostage in the forecastle." was written and never shown: the game starts the scene's
// text anew after it, where it goes on with it everywhere else. Put back in front, before the lines are broken. (Only
// this program's own English sentence; another language's has another place.)
inline void settle_daughter(rt::Context& c) {
    namespace at = game::at;
    if (ld32(c, c.esp) != at::kDaughterText) return;
    const auto read = [&](uint32_t from, size_t most) {
        std::string text;
        for (uint8_t ch; text.size() < most && (ch = ld8(c, from + uint32_t(text.size()))) != 0;) text += char(ch);
        return text;
    };
    const std::string sentence = read(at::kDaughterSentence, 200), text = read(at::kTextWritten, 1000);
    if (!sentence.starts_with("The governor's daughter") || text.starts_with(sentence) || sentence.size() + text.size() > 1000) return;
    const std::string whole = sentence + text;
    for (uint32_t k = 0; k <= whole.size(); ++k) st8(c, at::kTextWritten + k, k < whole.size() ? uint8_t(whole[k]) : 0);
}

}  // namespace qilin::host
