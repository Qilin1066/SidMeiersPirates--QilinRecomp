// What a dance and a duel want pressed, by the game's own numbers, in words (scenes.cpp).
#pragma once

#include <cstdint>
#include <string>

namespace qilin::host::scenes {

// The dance's steps, 1 to 6, as its table has them, and the key of the number pad each is made with.
inline const char* dance_step(uint32_t step) {
    switch (step) {
    case 1: return "4 (left)";
    case 2: return "6 (right)";
    case 3: return "3 (turn left)";
    case 4: return "1 (turn right)";
    case 5: return "8 (forward)";
    case 6: return "2 (back)";
    default: return nullptr;
    }
}
// `now`: the step to be made, `next`: the one after.
inline std::string dance_words(uint32_t now, uint32_t next) {
    std::string out;
    if (const char* const step = dance_step(now)) out = std::string("Now: ") + step;
    if (const char* const step = dance_step(next)) out += std::string(out.empty() ? "" : "\n") + "Next: " + step;
    return out;
}

// What answers what the opponent does: the same that the game shows an Apprentice on its picture of the number pad (0x41FD06).
inline std::string duel_words(uint32_t foe_does, uint32_t captain_does) {
    if (captain_does == 1 || captain_does == 7 || captain_does == 8) return {};  // (an attack of the captain's own is on its way)
    switch (foe_does) {
    case 1: return "Duck: 2";
    case 7: return "Jump: 8";
    case 8: return "Parry: 5";
    case 9: return "Thrust: 4";
    default: return {};
    }
}

}  // namespace qilin::host::scenes
