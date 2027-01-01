// What makes playing easier on the player (see comfort.hpp).
#include "comfort.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <optional>

#include "../platform/file_store.hpp"
#include "../platform/saves.hpp"
#include "comfort_rules.hpp"
#include "game_addresses.hpp"
#include "journal.hpp"
#include "log.hpp"
#include "path.hpp"
#include "scenes.hpp"
#include "sched.hpp"
#include "win32_window.hpp"
#include "winhost.hpp"

namespace qilin::host::comfort {
namespace {

namespace at = game::at;
using Play = platform::Settings::Play;

enum class Part : uint8_t { None, Sailing, Duel, Land, Sneaking, Battle, Dance };

constexpr uint32_t kHurry = 3;
constexpr uint32_t kPassing = 5000;  // percent: a view of several seconds in a few pictures
constexpr int kFirstSlot = 13, kSlots = 3;

Play g_play;
bool g_hurried = false;
std::filesystem::path g_folder;

Part g_part = Part::None;
const uint8_t* g_memory = nullptr;  // the game's, once it shows pictures
bool g_asked = false;  // since the last picture
uint32_t g_percent = 100;

// The career's difficulty while a part has its own: what it is, and what stands there.
std::optional<std::array<uint32_t, 2>> g_level;

// At sea.
bool g_at_sea = false, g_away = false;  // g_away: another page was up since the last step
std::optional<std::string> g_arrival;  // the time of the save the game makes as it enters a port
std::string g_status;
std::optional<Career> g_career;  // as of the last step at sea
bool g_ship_near = false;
Journal g_journal;
uint32_t g_message_steps = 0;
int32_t g_food = -1, g_mood = -1, g_career_time = -1;
uint64_t g_sea_ms = 0;
uint32_t g_last_ms = 0;

// A new career's page.
bool g_choosing = false;
std::array<uint32_t, 3> g_chosen{};

Part part_of(uint32_t asked) {
    if (asked == at::kDanceAsked) return Part::Dance;
    constexpr Part kParts[] = {Part::Sailing, Part::Duel, Part::Land, Part::Sneaking, Part::Battle};
    static_assert(std::size(kParts) == std::size(at::kStepWaits));
    for (size_t k = 0; k < std::size(kParts); ++k)
        if (at::kStepWaits[k].asked == asked) return kParts[k];
    return Part::None;
}

uint32_t percent_of(Part part) {
    const bool held_back = g_play.slow_near_ships && g_ship_near;
    const uint32_t own = part == Part::Sailing    ? (held_back ? std::min(g_play.sail_speed, 100u) : g_play.sail_speed)
                         : part == Part::Duel     ? g_play.duel_speed
                         : part == Part::Land     ? g_play.land_speed
                         : part == Part::Sneaking ? g_play.sneak_speed
                         : part == Part::Battle   ? g_play.battle_speed
                                                  : 100;
    // (A dance goes by its music, which has one speed, and nobody is in a hurry in a duel.)
    const bool hurries = part != Part::Dance && part != Part::Duel;
    return g_hurried && hurries ? std::max(own, 100 * kHurry) : own;
}

void set_percent(uint32_t percent) {
    if (std::exchange(g_percent, percent) != percent) win::set_game_speed(percent);
}

int32_t level_of(Part part) {
    return part == Part::Duel       ? g_play.duel_level
           : part == Part::Land     ? g_play.land_level
           : part == Part::Sneaking ? g_play.sneak_level
           : part == Part::Battle   ? g_play.battle_level
           : part == Part::Dance    ? g_play.dance_level
                                    : -1;
}

void put_level_back(rt::Context& c) {
    if (!g_level) return;
    if (ld32(c, at::kDifficulty) == (*g_level)[1]) st32(c, at::kDifficulty, (*g_level)[0]);
    g_level.reset();
}

void enter(rt::Context& c, Part part) {
    if (part == g_part) return;
    put_level_back(c);
    g_part = part;
    if (const int32_t level = level_of(part); level >= 0) {
        const uint32_t own = ld32(c, at::kDifficulty);
        if (own > 4 || own == uint32_t(level)) return;
        g_level = {own, uint32_t(level)};
        st32(c, at::kDifficulty, uint32_t(level));
    }
}

Career career(rt::Context& c) {
    const auto word = [&](uint32_t a) { return int32_t(int16_t(ld16(c, a))); };
    const uint32_t specialists = ld32(c, at::kSpecialists);
    return {.crew = int32_t(ld32(c, at::kCrew)),
            .gold = int32_t(ld32(c, at::kGold)),
            .food = int32_t(ld32(c, at::kFood)),
            .food_over = int32_t(ld32(c, at::kFoodOver)),
            .difficulty = int32_t(ld32(c, at::kDifficulty)),
            .time = int32_t(ld32(c, at::kCareerTime)),
            .first_year = int32_t(ld32(c, at::kFirstYear)),
            .discontent = word(at::kDiscontent),
            .undivided = word(at::kUndivided),
            .cheer = int32_t(int8_t(ld8(c, at::kCheer))),
            .cooper = (specialists & at::kCooper) != 0,
            .quartermaster = (specialists & at::kQuartermaster) != 0};
}

// ---- Saves made by themselves
// They go round the last three of the game's own slots, so that its Load page has them. A slot is taken only where it
// is empty or holds what was saved here before: each one's file time is kept beside the settings.
std::string slot_name(int slot) { return "slot" + std::to_string(slot); }
std::string stamp_of(const std::string& name) {
    std::error_code ec;
    const std::filesystem::path file = win::host_file(win::documents_path() + "\\My Games\\Pirates\\" + name + ".pirates_savegame");
    if (file.empty()) return {};
    const auto time = std::filesystem::last_write_time(file, ec);
    return ec ? std::string() : std::to_string(int64_t(time.time_since_epoch().count()));
}
struct Slots {
    std::array<std::string, kSlots> stamps;
    int next = 0;
};
std::filesystem::path slots_file() { return g_folder / "autosaves.txt"; }
Slots read_slots() {
    Slots s;
    std::string text;
    if (!platform::read_file(slots_file(), text)) return s;
    for (size_t k = 0; k <= kSlots; ++k) {
        const size_t end = std::min(text.find('\n'), text.size());
        const std::string line = text.substr(0, end);
        if (k < kSlots) s.stamps[k] = line;
        else if (line.size() == 1 && line[0] >= '0' && line[0] < '0' + kSlots) s.next = line[0] - '0';
        text.erase(0, std::min(end + 1, text.size()));
    }
    return s;
}

void autosave(rt::Context& c) {
    g_sea_ms = 0;
    Slots s = read_slots();
    int slot = -1;
    for (int k = 0; k < kSlots && slot < 0; ++k) {
        const int i = (s.next + k) % kSlots;
        const std::string there = stamp_of(slot_name(kFirstSlot + i));
        if (there.empty() || there == s.stamps[size_t(i)]) slot = i;
    }
    if (slot < 0) return platform::saves::tell("No autosave: slots 13 to 15 hold saves of your own.");
    // The name in the game's own memory for the call, below what its stack holds.
    const rt::Context was = c;
    const std::string name = slot_name(kFirstSlot + slot);
    c.esp -= 32;
    const uint32_t text = c.esp;
    for (uint32_t k = 0; k <= name.size(); ++k) st8(c, text + k, k < name.size() ? uint8_t(name[k]) : 0);
    const bool saved = (call_guest(c, at::kSave, {text, 0, 0}) & 0xFF) != 0;
    c.eax = was.eax, c.ecx = was.ecx, c.edx = was.edx, c.esp = was.esp, c.ret_to = was.ret_to;
    if (!saved) return platform::saves::tell("The autosave couldn't be written.");
    s.stamps[size_t(slot)] = stamp_of(name);
    s.next = (slot + 1) % kSlots;
    std::string kept;
    for (const std::string& stamp : s.stamps) kept += stamp + "\n";
    if (!platform::atomic_write(slots_file(), kept + std::to_string(s.next) + "\n"))
        log_error("qilin_run: %s can't be written\n", utf8_path(slots_file()).c_str());
    platform::saves::tell("Autosaved in slot " + std::to_string(kFirstSlot + slot) + ".");
}

// ---- The journal
std::string letters_at(rt::Context& c, uint32_t from, size_t most) {
    std::string text;
    for (uint32_t k = 0; from >= 0x10000 && k < most; ++k) {
        const uint8_t ch = ld8(c, from + k);
        if (!ch) break;
        text += char(ch);
    }
    return text;
}
std::string captain(rt::Context& c) { return journal_text(letters_at(c, ld32(c, at::kCaptainsName), 60)); }
void note(rt::Context& c, const Career& now, const std::string& letters, bool told) {
    const std::string text = journal_text(letters);
    if (!text.empty() && !g_journal.note(captain(c), date(now) + ": " + text, told))
        log_error("qilin_run: %s can't be written\n", utf8_path(g_journal.file()).c_str());
}

// ---- At sea
void message(rt::Context& c, const Career& now) {
    const uint32_t steps = ld8(c, at::kSeaMessageSteps), before = std::exchange(g_message_steps, steps);
    if (!steps || steps <= before) return;
    note(c, now, letters_at(c, at::kSeaMessage, 400), false);
    if (g_play.message_time > 100) {
        g_message_steps = std::min(steps * g_play.message_time / 100, 255u);
        st8(c, at::kSeaMessageSteps, uint8_t(g_message_steps));
    }
}

// What the game writes at a month's end about its food and never shows, on its own paper.
void tell_food(rt::Context& c, const Career& now) {
    if (ld8(c, at::kSeaMessageSteps)) return;  // (something else is being said)
    const int32_t months = food_months(now);
    const rt::Context was = c;
    c.esi = at::kTexts;
    call_guest(c, at::kFormat, {months <= 3 ? at::kFoodLow : at::kFoodMonths, uint32_t(months)});
    call_guest(c, at::kWrap, {32, 0});
    c = was;
    for (uint32_t k = 0, skipped = 0; k + skipped < at::kTextMost; ++k) {
        // ("1 months")
        if (months == 1 && !skipped && k > 2 && ld8(c, at::kTextWritten + k) == 's' && ld8(c, at::kTextWritten + k - 1) == 'h' &&
            ld8(c, at::kTextWritten + k - 2) == 't')
            skipped = 1;
        const uint8_t ch = ld8(c, at::kTextWritten + k + skipped);
        st8(c, at::kSeaMessage + k, ch);
        if (!ch) break;
    }
    st8(c, at::kSeaMessageSteps, 100);
}

void warn(rt::Context& c, const Career& now) {
    const int32_t food = food_months(now), feeling = mood(now);
    // (Another career, or an earlier save of this one: nothing of the last is compared with it.)
    const bool month = now.time / int32_t(at::kMonth) != g_career_time / int32_t(at::kMonth);
    const bool same = g_career_time >= 0 && now.time >= g_career_time && now.time - g_career_time < int32_t(at::kMonth);
    g_career_time = now.time;
    const int32_t food_was = std::exchange(g_food, food), mood_was = std::exchange(g_mood, feeling);
    if (!same) return;
    if (month && g_play.tell_food) tell_food(c, now);
    if (const int32_t least = int32_t(g_play.warn_food); least && food < least && food_was >= least)
        platform::saves::tell(food < 1 ? "The food won't last another month." : food == 1 ? "The food lasts for 1 more month."
                                                                                            : "The food lasts for " + std::to_string(food) + " more months.");
    if (g_play.warn_mood && feeling < mood_was) platform::saves::tell("The crew is " + std::string(kMoods[size_t(feeling)]) + " now.");
}

void at_sea(rt::Context& c) {
    g_journal.show(captain(c));
    const uint32_t flags = ld32(c, at::kCareerFlags);
    const Career now = career(c);
    const uint32_t ms = win::tick_count(), passed = std::exchange(g_last_ms, ms);
    const bool ashore = (flags & at::kAshore) != 0;
    g_at_sea = now.crew > 0 && !ashore;
    g_career = now;
    constexpr uint32_t kNear = 300;
    g_ship_near = ld32(c, at::kNearestShip) != 0xFFFFFFFF && ld32(c, at::kNearestDistance) < kNear;
    message(c, now);
    if ((flags & at::kPausedAtSea) || !g_at_sea) return;
    warn(c, now);
    g_status.clear();
    if (g_play.status) {
        g_status = "Crew: " + std::to_string(now.crew) + ", " + std::string(kMoods[size_t(mood(now))]);
        g_status += "\nGold for each of them: " + std::to_string(std::max(now.gold, 0) / std::max(now.crew, 1));
        std::array<int32_t, 16> table{};
        const uint32_t kind = ld16(c, at::kShipKind) % 9;
        for (uint32_t k = 0; k < 16; ++k) table[k] = int8_t(ld8(c, at::kWindTable + 16 * kind + k));
        g_status += "\nSpeed in this wind: " + std::to_string(wind_used(table, ld32(c, at::kHeading) - ld32(c, at::kWind))) + "% of her best";
        g_status += "\nMonths since the plunder was divided: " + std::to_string(now.undivided);
    }
    // (Minutes of the player's, however fast the game goes.)
    if (ms - passed < 1000) g_sea_ms += (ms - passed) * 100 / g_percent;
    // (A port is one page after another, and begins with the game's save of the arrival.)
    if (std::exchange(g_away, false) || !g_arrival) {
        const std::string arrival = stamp_of("arrival");
        const bool left = g_arrival && arrival != *g_arrival;
        g_arrival = arrival;
        if (left && g_play.autosave_ports) return autosave(c);
    }
    if (g_play.autosave_minutes && g_sea_ms >= uint64_t(g_play.autosave_minutes) * 60000) autosave(c);
}

// ---- The films. Config.ini's own flags for them.
void films(rt::Context& c) {
    static bool logos = false, all = false;
    const bool no_logos = g_play.films != Play::Films::All, none = g_play.films == Play::Films::None;
    if (no_logos) st8(c, at::kSkipLogos, 1), logos = true;
    else if (std::exchange(logos, false)) st8(c, at::kSkipLogos, 0);
    if (none) st8(c, at::kSkipFilms, 1), all = true;
    else if (std::exchange(all, false)) st8(c, at::kSkipFilms, 0);
}

// ---- A new career's page: what was chosen last stands there.
constexpr uint32_t kChoices[] = {at::kDifficulty, at::kSkill, at::kFirstYear};
std::filesystem::path choices_file() { return g_folder / "last_career.txt"; }
void new_career(rt::Context& c) {
    const bool choosing = ld32(c, at::kFirstYear) <= 4;
    if (choosing && !g_choosing && g_play.keep_career) {
        std::string text;
        if (platform::read_file(choices_file(), text) && text.size() >= 3 &&
            std::ranges::all_of(text.substr(0, 3), [](char ch) { return ch >= '0' && ch <= '4'; }))
            for (size_t k = 0; k < 3; ++k) st32(c, kChoices[k], uint32_t(text[k] - '0'));
    }
    if (choosing)
        for (size_t k = 0; k < 3; ++k) g_chosen[k] = std::min(ld32(c, kChoices[k]), 4u);
    if (!choosing && g_choosing && g_play.keep_career) {
        std::string text;
        for (const uint32_t each : g_chosen) text += char('0' + each);
        if (!platform::atomic_write(choices_file(), text + "\n"))
            log_error("qilin_run: %s can't be written\n", utf8_path(choices_file()).c_str());
    }
    g_choosing = choosing;
}

}  // namespace

void choose(const Play& play) { g_play = play, win::set_calm_questions(play.calm_questions); }
void hurry(bool held) { g_hurried = held; }
void set_data_dir(const std::filesystem::path& folder) { g_folder = folder, g_journal.read(folder / "journal.txt"); }

void time_asked(rt::Context& c) {
    if (!sched::on_main_thread()) return;
    films(c);
    const Part part = part_of(ld32(c, c.esp));
    if (part == Part::None) return;
    // (A step's wait asks many times.)
    const bool first = !std::exchange(g_asked, true);
    enter(c, part);
    if (first && part == Part::Sailing) scenes::sea(c, g_play), at_sea(c);
    if (first && part == Part::Dance) scenes::dance(c, g_play);
    if (first && part == Part::Duel) scenes::duel(c, g_play);
    set_percent(percent_of(part));
}

// (The next save may come before the part's difficulty was taken back: a town entered by sneaking.)
void saving(rt::Context& c) {
    put_level_back(c);
    g_part = Part::None;
}

void picture(rt::Context& c) {
    g_memory = c.mem;
    const bool passing = scenes::passing();  // (a view that led to this step is over)
    if (std::exchange(g_asked, false)) return;
    // No step since the last picture: another page is up, or the part is over.
    put_level_back(c);
    scenes::left(c);
    g_part = Part::None;
    g_at_sea = false, g_away = true;
    set_percent(passing ? kPassing : percent_of(Part::None));
    new_career(c);
}

// (The first number behind the text and its place is its size in percent; names and figures are written at 40 to 55.)
void text(rt::Context& c) {
    if (!g_play.large_text) return;
    constexpr uint32_t kSize = 16, kSmall = 58;
    if (const uint32_t size = ld32(c, c.esp + kSize); size >= 30 && size <= kSmall) st32(c, c.esp + kSize, size * 6 / 5);
}

void said(rt::Context& c) {
    const Career now = career(c);
    if (now.crew <= 0 || now.first_year <= 4) return;
    constexpr size_t kShortest = 30;
    if (const std::string said = before_the_answers(letters_at(c, at::kTextWritten, at::kTextMost)); said.size() >= kShortest) note(c, now, said, true);
}

bool letter(uint32_t typed) {
    static uint32_t pressed = 0;
    static std::chrono::steady_clock::time_point pressed_at{};
    if (!g_play.ask_load || !g_at_sea || (typed != at::kLoadsQuick && typed != at::kLoadsArrival)) return true;
    const auto now = std::chrono::steady_clock::now();
    const auto passed = now - std::exchange(pressed_at, now);
    const bool again = std::exchange(pressed, typed) == typed && passed < std::chrono::seconds(5);
    if (again) return pressed = 0, true;
    platform::saves::tell(typed == at::kLoadsQuick ? "This loads your quick save: press it again to go back to it."
                                                   : "This loads the save from your last arrival in a port: press it again to go back to it.");
    return false;
}

bool sleeping(rt::Context& c) { return scenes::slept(c, g_play); }
bool steps_crowd(float rate) { return 1000.0f / float(step_ms(at::kStepWaits[0].step)) > rate; }
const std::string& hint() { return scenes::hint(); }

std::string status() { return g_at_sea && g_play.status ? g_status : std::string(); }
std::vector<std::string> crew() {
    if (!g_career || g_career->crew <= 0) return {};
    const Career& s = *g_career;
    std::vector<std::string> lines{"Crew: " + std::to_string(s.crew) + ", " + std::string(kMoods[size_t(mood(s))])};
    constexpr int32_t kMost = 24;
    const int32_t months = content_months(s, kMost), mine = captains_gold(s);
    if (months >= kMost) lines.push_back("With this gold they stay content for two years or more.");
    else if (months > 0) lines.push_back("Without more gold they stay content for months: " + std::to_string(months));
    else lines.push_back("They want more gold, or the plunder divided.");
    lines.push_back("Divided now, you keep " + std::to_string(mine) + " gold and each of them has " +
                    std::to_string((s.gold - mine) / s.crew) + ".");
    return lines;
}
std::vector<std::string> prices() {
    std::vector<std::string> out;
    if (!g_memory || !g_career) return out;
    const auto read = [](uint32_t where, auto value) {
        std::memcpy(&value, g_memory + where, sizeof value);
        return value;
    };
    for (uint32_t town = 0; town < at::kTowns; ++town) {
        if (!(read(at::kTownFlags + town * at::kTownFlagsRow, uint32_t()) & at::kTownKnown)) continue;
        std::string name;
        const uint32_t letters = read(at::kTownName + town * at::kTownNameRow, uint32_t());
        for (uint32_t k = 0; letters >= 0x10000 && k < 40; ++k) {
            if (!g_memory[letters + k]) break;
            name += char(g_memory[letters + k]);
        }
        if (name.empty()) continue;
        out.push_back(journal_text(name));
        for (uint32_t ware = 0; ware < 5; ++ware)
            out.push_back(std::to_string(read(at::kTownPrices + town * at::kTownPricesRow + 2 * ware, int16_t())));
    }
    return out;
}
const std::vector<std::string>& sea_log() { return g_journal.sea(); }
const std::vector<std::string>& talk_log() { return g_journal.told(); }
uint32_t step_ms(uint32_t step) { return std::max(step * 100 / g_percent, 1u); }

}  // namespace qilin::host::comfort
