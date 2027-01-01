// Read aloud, and told in notes (see aloud.hpp).
#include "aloud.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <utility>
#include <vector>

#include "../platform/speech.hpp"
#include "../ui/menu_text.hpp"
#include "captains_book.hpp"
#include "clock.hpp"
#include "game_addresses.hpp"
#include "journal.hpp"
#include "miles_own.hpp"
#include "winhost.hpp"

namespace qilin::host::aloud {
namespace {

namespace at = game::at;
namespace speech = platform::speech;
using win::own_sounds::note;

Access g_access;
size_t g_language = 0;
std::string g_last;  // what was read last, of the game's own

// The question on the screen: its words as they stand in the game's memory, and the answer that is lit.
std::string g_question, g_answer;
bool g_question_seen = false;  // since the last picture

// What is written on the screen, as of the last picture and of the one being drawn, and what of it was read.
struct Written {
    std::string words;
    float x = 0, y = 0, size = 0;  // in the game's own pixels
    uint32_t aligned = 0;
};
std::vector<Written> g_written, g_writing;
std::string g_pointed;
bool g_edging = false;  // the edge of a text is being drawn

uint32_t g_beat = 0, g_beats = 0, g_foe = 0;
std::optional<ui::GameHooks::Compass> g_compass;
clock::Clock::time_point g_noted_at{};

// kText's own, behind where it returns to.
constexpr uint32_t kTextAt = 4, kAcross = 8, kDown = 12, kSize = 16, kColour = 20, kAligned = 24;
// Where the loop of a question draws from: a line of its text, an answer that can't be chosen, the lit one, another.
constexpr uint32_t kLine = 0x43094E, kLineToo = 0x43096D, kClosed = 0x4309BA, kLit = 0x430A1D, kOther = 0x430AB1;

std::string letters(const rt::Context& c, uint32_t from, uint32_t most) {
    std::string text;
    for (uint32_t k = 0; from >= 0x10000 && k < most; ++k) {
        const uint8_t ch = ld8(c, from + k);
        if (!ch) break;
        text += char(ch);
    }
    return text;
}

void question(const rt::Context& c, bool lit) {
    g_question_seen = true;
    std::string all = letters(c, at::kTextWritten, at::kTextMost);
    if (all.starts_with('\xA9')) return;  // (the makers' page at the start)
    if (std::string& now = all; now != g_question) {
        g_question = std::move(now);
        g_answer.clear();
        read(journal_text(before_the_answers(g_question)));
    }
    if (!lit) return;
    std::string now = journal_text(letters(c, ld32(c, c.esp + kTextAt), 200));
    if (now.empty() || now == g_answer) return;
    const bool first = g_answer.empty();
    g_answer = std::move(now);
    speech::say(g_answer, g_language, first);  // (the first after the question, the others at once)
}

// The same text in black around where it is about to be drawn.
void edge(rt::Context& c) {
    if (g_edging) return;
    const uint32_t text = ld32(c, c.esp + kTextAt), colour = ld32(c, c.esp + kColour);
    const uint32_t light = (colour >> 16 & 255) + (colour >> 8 & 255) + (colour & 255);
    if (!text || !ld8(c, text) || light < 300 || colour >> 24 < 0x40) return;  // (dark writing stands on paper)
    g_edging = true;
    const rt::Context was = c;
    uint32_t args[8];
    for (uint32_t k = 0; k < 8; ++k) args[k] = ld32(c, c.esp + 4 + 4 * k);
    for (const auto& [x, y] : {std::pair{-1, -1}, {1, -1}, {-1, 1}, {1, 1}, {2, 2}}) {
        c.eax = was.eax, c.ecx = was.ecx, c.edx = was.edx, c.ebx = was.ebx, c.esi = was.esi, c.edi = was.edi, c.ebp = was.ebp;
        call_guest(c, at::kText, {args[0], args[1] + uint32_t(x), args[2] + uint32_t(y), args[3], colour & 0xFF000000, args[5], args[6], args[7]});
    }
    c = was;
    g_edging = false;
}

constexpr const char* kWays[] = {"north", "northeast", "east", "southeast", "south", "southwest", "west", "northwest"};
// The game's angles: a whole turn in 32 bits, 0 north, and on by east.
float clockwise(uint32_t angle) { return float(double(angle) / 4294967296.0 * 2 * std::numbers::pi); }
const char* way(float turned) {
    const int eighth = int(std::lround(turned / float(std::numbers::pi / 4)));
    return kWays[size_t(((eighth % 8) + 8) % 8)];
}

// A note from where the course's port lies: high ahead, low behind, and two when it is close.
void sound_course(float turned, int32_t leagues) {
    const auto now = clock::now();
    if (now - g_noted_at < std::chrono::seconds(4)) return;
    g_noted_at = now;
    const float side = std::sin(turned), ahead = std::cos(turned);
    const float pitch = 440 * std::pow(2.0f, ahead);
    note(pitch, 180, side, 0.4f);
    if (leagues < 60) note(pitch, 180, side, 0.4f, 240);
}

}  // namespace

void choose(const Access& access, size_t language) {
    if (g_access.read_game && !access.read_game) speech::silence();
    g_access = access, g_language = language;
    speech::set_voice(access.read_speed, access.read_volume);
}

void drawn(rt::Context& c) {
    if (g_access.read_game) {
        const uint32_t from = ld32(c, c.esp);
        if (from == kLine || from == kLineToo || from == kClosed || from == kOther) question(c, false);
        else if (from == kLit) question(c, true);
    }
    if (g_access.read_pointed && !g_edging && g_writing.size() < 400)
        g_writing.push_back({letters(c, ld32(c, c.esp + kTextAt), 400), float(int32_t(ld32(c, c.esp + kAcross))), float(int32_t(ld32(c, c.esp + kDown))),
                             float(ld32(c, c.esp + kSize)), ld32(c, c.esp + kAligned)});
    if (g_access.dark_edge) edge(c);
}

void read(std::string words) {
    if (words.empty()) return;
    g_last = std::move(words);
    if (g_access.read_game) speech::say(g_last, g_language);
}

void picture() {
    if (!std::exchange(g_question_seen, false)) g_question.clear(), g_answer.clear();
    g_written = std::exchange(g_writing, {});
}

void pointer(float x, float y, float rested) {
    if (!g_access.read_pointed || g_written.empty()) return;
    if (rested < 0.1f) return void(g_pointed.clear());
    rt::Context* const c = current_context();
    if (rested < 0.5f || !g_pointed.empty() || !c) return;
    const float across = x * float(ld32(*c, at::kScreenAcross)), down = y * float(ld32(*c, at::kScreenDown));
    const Written* best = nullptr;
    float least = 1e9f;
    for (const Written& each : g_written) {
        // (At 100 a line is about 20 pixels high and a letter 7.5 wide; a long text is broken at some width.)
        const float tall = 0.2f * each.size;
        float longest = 0, lines = 1, line = 0;
        for (const char ch : each.words) {
            if (ch == '\n' || (ch == ' ' && line > 60)) ++lines, line = 0;
            else longest = std::max(longest, ++line);
        }
        const float wide = longest * 0.075f * each.size, left = each.aligned & 4 ? each.x - wide / 2 : each.aligned & 2 ? each.x - wide : each.x;
        const float beside = std::max({left - across, across - left - wide, 0.0f}), above = std::max({each.y - down, down - each.y - lines * tall, 0.0f});
        if (above > 0.3f * tall || beside > 2 * tall) continue;
        if (const float far = above * 3 + beside; far < least) least = far, best = &each;
    }
    if (!best) return;
    g_pointed = journal_text(best->words);
    if (!g_pointed.empty()) g_last = g_pointed, speech::say(g_pointed, g_language);
}

void again() {
    if (speech::speaking()) return speech::silence();
    if (!g_last.empty()) speech::say(g_last, g_language);
}

std::string where() {
    rt::Context* const c = current_context();
    if (!c || !g_compass || !book::career(*c)) return {};
    std::string text = text::filled("Heading: {0}. Wind from: {1}.", {way(g_compass->heading), way(g_compass->wind)});
    uint32_t nearest = at::kTownCount;
    int32_t least = std::numeric_limits<int32_t>::max();
    for (uint32_t place = 0; place < at::kTownCount; ++place)
        if (const int32_t leagues = book::way_to(*c, place).leagues; leagues < least && !book::place_name(*c, place).empty()) least = leagues, nearest = place;
    if (nearest < at::kTownCount)
        text += "\n" + text::filled("Nearest place: {0}, {1} leagues, {2}", {book::place_name(*c, nearest), std::to_string(least), kWays[book::way_to(*c, nearest).to & 7]});
    return text;
}

// The next step is known from the measure's second beat on: then it is told, which leaves the rest of it to get ready.
void dance(uint32_t beats, uint32_t beat, uint32_t next) {
    if (!beats || beats > 8) return;
    const bool came = std::exchange(g_beat, beat) != beat;
    g_beats = beats;
    if (!g_access.tones || !came || beat % beats != 1) return;
    switch (next) {  // (scene_rules.hpp's)
    case 1: note(660, 140, -1); break;
    case 2: note(660, 140, 1); break;
    case 3: note(660, 90, -1), note(880, 90, -1, 0.5f, 120); break;
    case 4: note(660, 90, 1), note(880, 90, 1, 0.5f, 120); break;
    case 5: note(1047, 140, 0); break;
    case 6: note(330, 180, 0); break;
    default: break;
    }
}

void duel(uint32_t foe_does, uint32_t captain_does) {
    if (std::exchange(g_foe, foe_does) == foe_does || !g_access.tones || captain_does == 1 || captain_does == 7 || captain_does == 8) return;
    switch (foe_does) {
    case 1: note(1047, 140, 0); break;                            // high: duck
    case 7: note(262, 180, 0); break;                             // low: jump
    case 8: note(523, 70, 0), note(523, 70, 0, 0.5f, 100); break;  // a thrust: parry
    case 9: note(784, 60, 0), note(988, 60, 0, 0.5f, 80), note(1175, 90, 0, 0.5f, 160); break;  // open: thrust
    default: break;
    }
}

void at_sea(rt::Context& c, int32_t course) {
    ui::GameHooks::Compass now{clockwise(ld32(c, at::kHeading)), clockwise(ld32(c, at::kWind)), std::nullopt};
    if (course >= 0) {
        const auto way_there = book::way_to(c, uint32_t(course));
        now.course = float(way_there.to) * float(std::numbers::pi / 4);
        if (g_access.beacon) sound_course(*now.course - now.heading, way_there.leagues);
    }
    g_compass = now;
}

void left() { g_beats = 0, g_foe = 0, g_compass.reset(); }

std::optional<ui::GameHooks::Beat> beat() {
    if (!g_access.beat || !g_beats) return std::nullopt;
    return ui::GameHooks::Beat{g_beats, g_beat % g_beats};
}
std::optional<ui::GameHooks::Compass> compass() { return g_access.compass ? g_compass : std::nullopt; }

}  // namespace qilin::host::aloud
