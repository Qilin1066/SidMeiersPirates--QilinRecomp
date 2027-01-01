// Help inside the game's scenes (see scenes.hpp).
#include "scenes.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <utility>

#include "aloud.hpp"
#include "game_addresses.hpp"
#include "game_picture.hpp"
#include "scene_rules.hpp"
#include "winhost.hpp"

namespace qilin::host::scenes {
namespace {

namespace at = game::at;

std::string g_hint;
bool g_passing = false;
bool g_signs_hidden = false;  // the dance's flag taken away, to be given back
bool g_sea_life = false;
bool g_on_first = false, g_asked_for = false, g_was_right = false;  // of the dance's step under way
uint32_t g_steps = 0, g_right = 0;

// What the dance moves on by a fixed amount with every picture, made to go by the time since the last: as at the sixty a
// second the game was made for.
struct ByPicture {
    uint32_t place;
    int32_t value = 0;
    double rest = 0;
};
ByPicture g_moving[] = {{at::kDanceStumble}, {at::kDanceCamera}};
uint32_t g_dance_ms = 0;
bool g_dancing = false;

void even_dance(rt::Context& c) {
    const uint32_t now = win::tick_count(), passed = now - std::exchange(g_dance_ms, now);
    const bool begun = !std::exchange(g_dancing, true);
    const bool own_rate = game_picture().rate() == 0;
    for (ByPicture& each : g_moving) {
        const uint32_t where = c.esp + each.place;
        const int32_t is = int32_t(ld32(c, where)), by = is - each.value;
        if (!begun && !own_rate && passed <= 100 && (by == 25 || by == 10 || by == -5 || by == 5)) {
            const double wanted = by * double(passed) * 60 / 1000 + each.rest;
            const int32_t whole = int32_t(std::floor(wanted));
            each.rest = wanted - whole;
            st32(c, where, uint32_t(each.value + whole));
        } else {
            each.rest = 0;
        }
        each.value = int32_t(ld32(c, where));
    }
}

}  // namespace

void dance(rt::Context& c, const Play& play) {
    even_dance(c);
    const uint32_t beats = ld32(c, at::kDanceBeats), beat = ld32(c, c.esp + at::kDanceBeat);
    const bool first_beat = beats && beat % beats == 0;
    const uint32_t wanted = ld32(c, at::kDanceStep), pressed = ld32(c, at::kDancePressed);
    // The signs and the number pad are shown where the captain has never danced: that is what this flag says.
    if (const uint32_t flags = ld32(c, at::kSeenFlags); play.dance_steps && flags & at::kHasDanced)
        st32(c, at::kSeenFlags, flags & ~at::kHasDanced), g_signs_hidden = true;
    // A key pressed before its beat is still there as the beat begins, and only counted if pressed after.
    if (play.dance_early && first_beat && pressed && pressed == wanted) st32(c, at::kDanceRight, 1);
    const uint32_t row = ld32(c, c.esp + at::kDanceRow), column = ld32(c, c.esp + at::kDanceColumn);
    const uint32_t next = row < 64 && column < 8 ? ld8(c, at::kDanceTable + row * 8 + column) : 0;
    aloud::dance(beats, beat, next);
    g_hint.clear();
    // (A step is made on the first beat; whether it was right the game looks up, and forgets, as the second begins.)
    if (first_beat) g_asked_for = wanted != 0, g_was_right |= ld32(c, at::kDanceRight) != 0;
    else if (g_on_first && g_asked_for) ++g_steps, g_right += g_was_right ? 1 : 0;
    if (!first_beat) g_was_right = false;
    g_on_first = first_beat;
    if (play.dance_count && g_steps) g_hint = "Steps right: " + std::to_string(g_right) + " of " + std::to_string(g_steps);
    if (!play.dance_words) return;
    if (const std::string words = dance_words(first_beat ? wanted : 0, next); !words.empty()) g_hint = words + (g_hint.empty() ? "" : "\n") + g_hint;
}

void duel(rt::Context& c, const Play& play) {
    g_hint.clear();
    aloud::duel(ld32(c, at::kFoeTime) < 1000 ? ld32(c, at::kFoeDoes) : 0, ld32(c, at::kCaptainDoes));
    if (play.duel_hints && ld32(c, at::kFoeTime) < 1000)
        g_hint = duel_words(ld32(c, at::kFoeDoes), ld32(c, at::kCaptainDoes));
}

void sea(rt::Context& c, const Play& play) {
    if (!play.sea_life && !g_sea_life) return;
    // (How many at most; one in so many steps comes; how far from land, in the map's own numbers.)
    constexpr uint32_t kDolphins[] = {4, 250, 1}, kParrots[] = {6, 60, 2};
    for (uint32_t k = 0; k < 3; ++k) {
        st32(c, at::kDolphins + 4 * k, play.sea_life ? kDolphins[k] : 0);
        st32(c, at::kParrots + 4 * k, play.sea_life ? kParrots[k] : 0);
    }
    g_sea_life = play.sea_life;
}

void left(rt::Context& c) {
    g_hint.clear();
    g_dancing = false;
    g_on_first = g_asked_for = g_was_right = false, g_steps = g_right = 0;
    if (std::exchange(g_signs_hidden, false)) st32(c, at::kSeenFlags, ld32(c, at::kSeenFlags) | at::kHasDanced);
}

bool slept(rt::Context& c, const Play& play) {
    const uint32_t from = ld32(c, c.esp);
    if (from == at::kAfterGovernorsMap) return true;
    if (play.quick_scenes && std::ranges::find(at::kSceneSleeps, from) != std::end(at::kSceneSleeps)) g_passing = true;
    return false;
}

bool passing() { return std::exchange(g_passing, false); }

const std::string& hint() { return g_hint; }

}  // namespace qilin::host::scenes
