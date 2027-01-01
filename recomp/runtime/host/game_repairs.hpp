// What the game itself leaves undone and stops at, put right in its memory (d3d9_game.cpp, before each picture is shown;
// the sentences as it is loaded).
#pragma once

#include <algorithm>
#include <string>
#include <string_view>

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

// Mistakes in the game's own English sentences, put right where they stand: only the very sentence, and none longer than
// its place.
struct Spelling {
    uint32_t place;
    const char* was;
    const char* is;
    uint32_t from = 0;  // where in the sentence
};
inline constexpr Spelling kSpellings[] = {
    {0x6F65D0, "insure that this vessel arrives safely at it's destination.\n", "ensure that this vessel arrives safely at its destination.\n", 8},
    {0x6F9050, "a eager band of @NUM men offers to join your current crew of @NUM.\n Welcome aboard mates!\n Sorry lads, we're full.\n",
     "an eager band of @NUM men offers to join your current crew of @NUM.\n Welcome aboard mates!\n Sorry lads, we're full.\n", 35},
    {0x6F9718, "an @NATIONALITY Letter of Marque. ", "the @NATIONALITY Letter of Marque. ", 80},
    {0x703A78, "! emerges from hiding below decks. ", " emerges from hiding below decks. ", 17},
    {0x704548, "in @NATIONALITY city of @CITYNAME. He's the mayor of one of the local settlements I believe.'\n",
     "in the @NATIONALITY city of @CITYNAME. He's the mayor of one of the local settlements I believe.'\n", 45},
    {0x706C20, "consumate sea-dog, Swashbuckler will test", "consummate seadog, Swashbuckler will test", 8},
    {0x707FF8, "crewman is a skilled @SPEC who can @SPECED. ", "crewmen is a skilled @SPEC who can @SPECED. ", 24},
    {0x6FA0B0, "indian territory.", "Indian territory.", 104},
    {0x6FA6A8, "indian attack might", "Indian attack might", 39},
    {0x701620, "indians attacked @CITYNAME", "Indians attacked @CITYNAME", 0},
    {0x7038C0, "indian territory.", "Indian territory.", 105},
    {0x703B28, "@CHAR @NPCNAME", "@CHAR. @NPCNAME", 4},
    {0x703C10, "indian medicine man has", "Indian medicine man has", 4},
    {0x703C98, "indian medicine man works", "Indian medicine man works", 4},
    {0x704458, "indian attack.", "Indian attack.", 61},
    {0x7047C0, "indians are quite", "Indians are quite", 126},
    {0x704BF8, "spaniard: Colonel", "Spaniard: Colonel", 43},
    {0x708160, "indian mercenaries", "Indian mercenaries", 81},
};
inline void settle_spelling(rt::Context& c) {
    for (const Spelling& each : kSpellings) {
        const uint32_t place = each.place + each.from;
        const std::string_view was(each.was), is(each.is);
        bool same = true;
        for (uint32_t k = 0; same && k < was.size(); ++k) same = ld8(c, place + k) == uint8_t(was[k]);
        // (A longer one needs the empty bytes behind it, and one more as its end.)
        for (uint32_t k = uint32_t(was.size()); same && is.size() > was.size() && k <= is.size(); ++k) same = ld8(c, place + k) == 0;
        for (uint32_t k = 0; same && k < std::max(was.size(), is.size()); ++k) st8(c, place + k, k < is.size() ? uint8_t(is[k]) : 0);
    }
}

// "1 months" and its like, in a text about to be drawn: without the s. Only in the place where the game puts its texts
// together, which is written anew for each.
inline void settle_one(rt::Context& c) {
    namespace at = game::at;
    const uint32_t text = arg(c, 0);
    if (text < at::kTextWritten || text >= at::kTextWritten + at::kTextMost) return;
    for (uint32_t k = text; k < at::kTextWritten + at::kTextMost; ++k) {
        const uint8_t ch = ld8(c, k);
        if (!ch) return;
        if (ch != '1' || (k > text && ((ld8(c, k - 1) >= '0' && ld8(c, k - 1) <= '9') || ld8(c, k - 1) == ',' || ld8(c, k - 1) == '.'))) continue;
        for (const std::string_view many : {" months", " tons", " knots", " guns", " leagues", " moves"}) {
            bool same = k + 1 + many.size() < at::kTextWritten + at::kTextMost;
            for (uint32_t n = 0; same && n < many.size(); ++n) same = ld8(c, k + 1 + n) == uint8_t(many[n]);
            if (!same) continue;
            for (uint32_t to = k + uint32_t(many.size()); to + 1 < at::kTextWritten + at::kTextMost; ++to) {
                const uint8_t next = ld8(c, to + 1);
                st8(c, to, next);
                if (!next) break;
            }
        }
    }
}

}  // namespace qilin::host
