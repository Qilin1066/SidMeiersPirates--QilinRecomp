// What makes playing easier on the player (see comfort.hpp).
#include "comfort.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstring>
#include <charconv>
#include <filesystem>
#include <optional>

#include "../platform/file_store.hpp"
#include "../platform/saves.hpp"
#include "../ui/menu_text.hpp"
#include "aloud.hpp"
#include "captains_book.hpp"
#include "comfort_rules.hpp"
#include "fight_help.hpp"
#include "game_addresses.hpp"
#include "journal.hpp"
#include "log.hpp"
#include "miles_own.hpp"
#include "original_faults.hpp"
#include "path.hpp"
#include "port_desk.hpp"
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
const uint8_t* g_memory = nullptr;  // the game's, once it shows pictures
std::filesystem::path g_folder;

Part g_part = Part::None;
bool g_asked = false;  // since the last picture
uint32_t g_percent = 100;

// The career's difficulty while a part has its own: what it is, and what stands there.
std::optional<std::array<uint32_t, 2>> g_level;

// At sea.
int32_t g_month = -1;
bool g_left_port = false;
bool g_at_sea = false, g_away = false;  // g_away: another page was up since the last step
std::optional<std::string> g_arrival;  // the time of the save the game makes as it enters a port
std::string g_status;
std::string g_fight;  // the same in a battle or a town at night
bool g_chasing = false, g_enemys_turn = false;
std::optional<Career> g_career;  // as of the last step at sea
bool g_ship_near = false, g_course_near = false;
Journal g_journal;
uint32_t g_message_steps = 0;
int32_t g_food = -1, g_mood = -1, g_career_time = -1;
uint64_t g_sea_ms = 0;
bool g_save_soon = false;
uint64_t g_unsaved_ms = 0;  // played since the last save
int32_t g_unsaved_time = -1;  // the career's time as that was counted
uint32_t g_counted_ms = 0;
uint32_t g_last_ms = 0;

int32_t g_hurt = -1, g_hands = -1;  // whether the ship was badly damaged, and the crew too small, when last looked
uint32_t g_near = at::kTownCount;  // the port nearby where somebody was seen

// At the merchant's.
uint32_t g_merchant = 0;
std::string g_trade;
bool g_trade_asked = false;
int32_t g_trade_amount = 0;

// A new career's page.
bool g_choosing = false;
std::array<uint32_t, 3> g_chosen{};

// ---- What the player has set down for a career, in captain.txt beside the settings: a line for each, the career (its
// captain and the year it began), what it is, a number and a text, with a tab between them.
struct Line {
    std::string career, what;
    int32_t number = 0;
    std::string text;
};
std::vector<Line> g_lines;
bool g_lines_read = false;
std::filesystem::path lines_file() { return g_folder / "captain.txt"; }

std::vector<Line>& lines() {
    if (std::exchange(g_lines_read, true)) return g_lines;
    std::string text;
    if (!platform::read_file(lines_file(), text)) return g_lines;
    for (size_t from = 0; from < text.size();) {
        const size_t end = std::min(text.find('\n', from), text.size());
        const std::string each = text.substr(from, end - from);
        from = end + 1;
        const size_t a = each.find('\t'), b = a == std::string::npos ? a : each.find('\t', a + 1), d = b == std::string::npos ? b : each.find('\t', b + 1);
        int32_t number = 0;
        if (d == std::string::npos || std::from_chars(each.data() + b + 1, each.data() + d, number).ptr != each.data() + d) continue;
        g_lines.push_back({each.substr(0, a), each.substr(a + 1, b - a - 1), number, each.substr(d + 1)});
    }
    return g_lines;
}
void keep_lines() {
    std::string text;
    for (const Line& each : lines()) text += each.career + "\t" + each.what + "\t" + std::to_string(each.number) + "\t" + each.text + "\n";
    if (!platform::atomic_write(lines_file(), text)) log_error("qilin_run: %s can't be written\n", utf8_path(lines_file()).c_str());
}
std::string career_name(const rt::Context& c) { return book::captain(c) + " " + std::to_string(ld32(c, at::kFirstYear)); }

// The port a course is set for in the career under way; -1: none.
int32_t course(const rt::Context& c) {
    if (lines().empty()) return -1;
    const std::string career = career_name(c);
    for (const Line& each : lines())
        if (each.what == "course" && each.career == career && each.number >= 0 && each.number < int32_t(at::kTownCount)) return each.number;
    return -1;
}

Part part_of(uint32_t asked) {
    if (asked == at::kDanceAsked) return Part::Dance;
    constexpr Part kParts[] = {Part::Sailing, Part::Duel, Part::Land, Part::Sneaking, Part::Battle};
    static_assert(std::size(kParts) == std::size(at::kStepWaits));
    for (size_t k = 0; k < std::size(kParts); ++k)
        if (at::kStepWaits[k].asked == asked) return kParts[k];
    return Part::None;
}

uint32_t percent_of(Part part) {
    const bool held_back = (g_play.slow_near_ships && g_ship_near) || (g_play.slow_near_course && g_course_near);
    const uint32_t own = part == Part::Sailing    ? (held_back ? std::min(g_play.sail_speed, 100u) : g_play.sail_speed)
                         : part == Part::Duel     ? g_play.duel_speed
                         : part == Part::Land     ? g_play.land_speed
                         : part == Part::Sneaking ? g_play.sneak_speed
                         : part == Part::Battle   ? g_play.battle_speed
                                                  : 100;
    // (A dance goes by its music, which has one speed, and nobody is in a hurry in a duel.)
    const bool hurries = part != Part::Dance && part != Part::Duel;
    // (The enemy's turn on land, and a chase out of every gun's reach.)
    const uint32_t more = part == Part::Battle && g_chasing ? g_play.chase_speed : part == Part::Land && g_enemys_turn ? g_play.enemy_turn_speed : 100;
    const uint32_t goes = more == 100 ? own : std::min(own * more / 100, 400u);
    return g_hurried && hurries ? std::max(goes, 100 * kHurry) : goes;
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
            .quartermaster = (specialists & at::kQuartermaster) != 0,
            .glad = g_play.glad_crew};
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
    aloud::read(journal_text(letters_at(c, at::kSeaMessage, 400)));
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

// Whether this is the same career, a moment later.
bool warn(rt::Context& c, const Career& now) {
    const int32_t food = food_months(now), feeling = mood(now);
    // (Another career, or an earlier save of this one: nothing of the last is compared with it.)
    const bool month = now.time / int32_t(at::kMonth) != g_career_time / int32_t(at::kMonth);
    const bool same = g_career_time >= 0 && now.time >= g_career_time && now.time - g_career_time < int32_t(at::kMonth);
    g_career_time = now.time;
    const int32_t food_was = std::exchange(g_food, food), mood_was = std::exchange(g_mood, feeling);
    if (!same) return false;
    if (month && g_play.tell_food) tell_food(c, now);
    if (const int32_t least = int32_t(g_play.warn_food); least && food < least && food_was >= least)
        platform::saves::tell(food < 1 ? "The food won't last another month." : food == 1 ? "The food lasts for 1 more month."
                                                                                            : "The food lasts for " + std::to_string(food) + " more months.");
    if (g_play.warn_mood && feeling < mood_was) platform::saves::tell("The crew is " + std::string(kMoods[size_t(feeling)]) + " now.");
    return true;
}

// The line of a course: how far its port is, and where. It ends as the port is left.
std::string course_line(rt::Context& c, bool left_a_port) {
    g_course_near = false;
    const int32_t place = course(c);
    if (place < 0) return {};
    const ui::CaptainsBook::Way way = book::way_to(c, uint32_t(place));
    constexpr int32_t kThere = 25, kNear = 60;
    if (left_a_port && way.leagues < kThere) return set_course(-1), std::string();
    g_course_near = way.leagues < kNear;
    static constexpr const char* kWays[] = {"Course: {0}, {1} leagues, north",     "Course: {0}, {1} leagues, northeast", "Course: {0}, {1} leagues, east",
                                            "Course: {0}, {1} leagues, southeast", "Course: {0}, {1} leagues, south",     "Course: {0}, {1} leagues, southwest",
                                            "Course: {0}, {1} leagues, west",      "Course: {0}, {1} leagues, northwest"};
    return text::filled(kWays[way.to & 7], {book::place_name(c, uint32_t(place)), std::to_string(way.leagues)});
}

// What else a careful mate would say, each once as it comes to be so; and the player's own reminders.
void look_around(rt::Context& c, const Career& now, bool month, bool same) {
    if (g_play.warn_damage || g_play.warn_hands) {
        const ui::CaptainsBook::Ship hers = book::flagship(c);
        const int32_t hurt = hers.hull >= 50 ? 2 : hers.sails >= 50 ? 1 : 0;
        if (std::exchange(g_hurt, hurt) < hurt && g_hurt >= 0 && same && g_play.warn_damage)
            platform::saves::tell(hurt == 2 ? "Her hull is badly damaged." : "Her sails are badly damaged.");
        const int32_t needed = book::hands_needed(c), few = now.crew < needed;
        if (std::exchange(g_hands, few) < few && same && g_play.warn_hands)
            platform::saves::tell(text::filled("Too few hands for the fleet: {0}, and {1} are needed.", {std::to_string(now.crew), std::to_string(needed)}));
    }
    if (month && g_play.warn_undivided && now.undivided > 0 && now.undivided % int32_t(g_play.warn_undivided) == 0)
        platform::saves::tell("The plunder hasn't been divided for months: " + std::to_string(now.undivided));
    if (g_play.tell_people) {
        const auto [place, who] = book::somebody_near(c, 40);
        if (std::exchange(g_near, place) != place && place < at::kTownCount)
            platform::saves::tell(text::filled("{0} was last seen in {1}, close by.", {who, book::place_name(c, place)}));
    }
    if (month && !lines().empty()) {
        const std::string career = career_name(c);
        const auto due = [&](const Line& each) { return each.what == "remind" && each.career == career && each.number <= now.time; };
        for (const Line& each : lines())
            if (due(each)) platform::saves::tell(each.text);
        if (std::erase_if(lines(), due)) keep_lines();
    }
}

void at_sea(rt::Context& c) {
    g_journal.show(captain(c));
    aloud::at_sea(c, course(c));
    win::own_sounds::at_sea(std::bit_cast<float>(ld32(c, at::kMasterVolume)) * std::bit_cast<float>(ld32(c, at::kMusicVolume)));
    const uint32_t flags = ld32(c, at::kCareerFlags);
    const Career now = career(c);
    const uint32_t ms = win::tick_count(), passed = std::exchange(g_last_ms, ms);
    const bool ashore = (flags & at::kAshore) != 0;
    g_at_sea = now.crew > 0 && !ashore;
    g_career = now;
    constexpr uint32_t kNear = 300;
    g_ship_near = ld32(c, at::kNearestShip) != 0xFFFFFFFF && ld32(c, at::kNearestDistance) < kNear;
    message(c, now);
    // (Another career, or an earlier save of this one, was loaded: nothing of it is lost yet.)
    if (const int32_t was = std::exchange(g_unsaved_time, now.time); now.time < was || now.time - was > int32_t(at::kMonth)) g_unsaved_ms = 0;
    if ((flags & at::kPausedAtSea) || !g_at_sea) return;
    if (std::exchange(g_save_soon, false)) return autosave(c);
    const bool same = warn(c, now);
    const int32_t this_month = now.time / int32_t(at::kMonth), last_month = std::exchange(g_month, this_month);
    const bool month = same && last_month >= 0 && last_month != this_month;
    look_around(c, now, month, same);
    g_status.clear();
    const std::string course_now = course_line(c, std::exchange(g_left_port, false));
    if (g_play.status) {
        g_status = "Crew: " + std::to_string(now.crew) + ", " + std::string(kMoods[size_t(mood(now))]);
        g_status += "\nGold for each of them: " + std::to_string(std::max(now.gold, 0) / std::max(now.crew, 1));
        std::array<int32_t, 16> table{};
        const uint32_t kind = ld16(c, at::kShipKind) % 9;
        for (uint32_t k = 0; k < 16; ++k) table[k] = int8_t(ld8(c, at::kWindTable + 16 * kind + k));
        g_status += "\nSpeed in this wind: " + std::to_string(wind_used(table, ld32(c, at::kHeading) - ld32(c, at::kWind))) + "% of her best";
        g_status += "\nMonths since the plunder was divided: " + std::to_string(now.undivided);
    }
    if (g_play.tell_ship)
        if (const std::string ship = fight::ship_near(c); !ship.empty()) g_status += (g_status.empty() ? "" : "\n") + ship;
    if (!course_now.empty()) g_status += (g_status.empty() ? "" : "\n") + course_now;
    // (Minutes of the player's, however fast the game goes.)
    if (ms - passed < 1000) g_sea_ms += (ms - passed) * 100 / g_percent;
    // (A port is one page after another, and begins with the game's save of the arrival.)
    if (std::exchange(g_away, false) || !g_arrival) {
        const std::string arrival = stamp_of("arrival");
        const bool left = g_arrival && arrival != *g_arrival;
        g_arrival = arrival;
        g_left_port |= left;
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

// ---- "Disable Shaders", which helped old graphics cards, often comes along with an original's Config.ini: told once.
void shaders_off(rt::Context& c) {
    static bool told = false;
    if (told || !ld8(c, at::kShadersOff) || !ld8(c, at::kDisableShaders)) return;
    told = true;
    platform::saves::tell("The water and the light are plain: \"Disable Shaders\" is on in the game's own video settings. Turn it off there and start the game again.");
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

// ---- The merchant's window: what the known ports pay and ask, and all of a good at once.
std::string best_prices(rt::Context& c) {
    static constexpr const char* kLines[] = {"Food: {0} at most in {1}, {2} at least in {3}",   "Luxuries: {0} at most in {1}, {2} at least in {3}",
                                             "Goods: {0} at most in {1}, {2} at least in {3}",  "Spice: {0} at most in {1}, {2} at least in {3}",
                                             "Sugar: {0} at most in {1}, {2} at least in {3}", "Cannon: {0} at most in {1}, {2} at least in {3}"};
    const ui::CaptainsBook known = book::read(c, false);
    std::string text;
    for (size_t k = 0; k < ui::CaptainsBook::kGoods; ++k) {
        const ui::CaptainsBook::Port *most = nullptr, *least = nullptr;
        for (const ui::CaptainsBook::Port& p : known.ports) {
            if (!p.market) continue;
            if (!most || p.prices[k] > most->prices[k]) most = &p;
            if (!least || p.prices[k] < least->prices[k]) least = &p;
        }
        if (!most) return {};
        text += (text.empty() ? "" : "\n") +
                text::filled(kLines[k], {std::to_string(most->prices[k]), most->name, std::to_string(least->prices[k]), least->name});
    }
    return text;
}
void merchant(rt::Context& c) {
    const bool asked = std::exchange(g_trade_asked, false);
    const int32_t amount = std::exchange(g_trade_amount, 0);
    if (!g_play.trade_hint && g_play.trade_key.empty() && !g_play.trade_tens) return void(g_merchant = 0);
    const uint32_t window = book::merchants_window(c);
    if (std::exchange(g_merchant, window) != window) g_trade = window && g_play.trade_hint && book::career(c) ? best_prices(c) : std::string();
    if (!window || (!asked && !amount)) return;
    const int32_t pointed = book::pointed_at(c, window), marked = book::marked(c, window);
    if (amount) {
        if (marked >= 0) (void)book::trade(c, window, amount > 0 ? marked + 8 : marked, std::abs(amount));
    } else if (pointed >= 0) {
        (void)book::trade(c, window, pointed);
    } else if (marked >= 0) {  // (sold, and with none aboard bought)
        (void)book::trade(c, window, ld32(c, at::kFood + 4 * uint32_t(marked)) ? marked : marked + 8);
    }
}

}  // namespace

void choose(const Play& play) { g_play = play, desk::choose(play), win::set_calm_questions(play.calm_questions), faults::choose(play); }
void hurry(bool held) { g_hurried = held; }
void set_data_dir(const std::filesystem::path& folder) { g_folder = folder, desk::set_data_dir(folder), g_journal.read(folder / "journal.txt"); }

void time_asked(rt::Context& c) {
    if (!sched::on_main_thread()) return;
    films(c);
    const Part part = part_of(ld32(c, c.esp));
    if (part == Part::None) return;
    g_merchant = 0;
    if (!g_asked) desk::played(c);
    // (A step's wait asks many times.)
    const bool first = !std::exchange(g_asked, true);
    if (first) {
        const uint32_t ms = win::tick_count(), passed = ms - std::exchange(g_counted_ms, ms);
        if (passed < 1000) g_unsaved_ms += uint64_t(passed) * 100 / g_percent;
    }
    enter(c, part);
    if (first && part == Part::Sailing) scenes::sea(c, g_play), at_sea(c);
    if (first && part == Part::Dance) scenes::dance(c, g_play);
    if (first && part == Part::Duel) scenes::duel(c, g_play), fight::duel(c, g_play);
    if (first) {
        g_chasing = part == Part::Battle && g_play.chase_speed != 100 && fight::chasing(c);
        g_enemys_turn = part == Part::Land && g_play.enemy_turn_speed != 100 && fight::enemys_turn(c);
        g_fight = part == Part::Battle ? fight::at_sea(c, g_play) : part == Part::Land ? fight::on_land(c, g_play) : part == Part::Sneaking ? fight::in_town(c, g_play) : std::string();
    }
    if (part != Part::Sailing) win::own_sounds::not_at_sea(true);
    set_percent(percent_of(part));
}

// (The next save may come before the part's difficulty was taken back: a town entered by sneaking.)
void saving(rt::Context& c) {
    put_level_back(c);
    g_part = Part::None;
    g_unsaved_ms = 0;
}

void picture(rt::Context& c) {
    g_memory = c.mem;
    aloud::picture();
    const bool passing = scenes::passing();  // (a view that led to this step is over)
    if (std::exchange(g_asked, false)) return;
    // No step since the last picture: another page is up, or the part is over.
    put_level_back(c);
    scenes::left(c);
    fight::left();
    g_fight.clear(), g_chasing = g_enemys_turn = false;
    aloud::left();
    win::own_sounds::not_at_sea(false);
    g_part = Part::None;
    g_at_sea = false, g_away = true;
    if (!ld8(c, at::kNoMainMenu)) g_unsaved_ms = 0, g_career.reset(), shaders_off(c);  // (left, which the game asked about)
    set_percent(passing ? kPassing : percent_of(Part::None));
    new_career(c);
    merchant(c);
    desk::picture(c);
}

// (The first number behind the text and its place is its size in percent; names and figures are written at 40 to 55.)
void text(rt::Context& c) {
    if (sched::on_main_thread()) desk::text(c);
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

bool key(uint32_t pressed, bool shift) {
    const fight::Where where = g_part == Part::Battle ? fight::Where::Sea : g_part == Part::Land ? fight::Where::Land : fight::Where::Else;
    return !g_memory || where == fight::Where::Else || fight::key(g_memory, g_play, where, pressed, shift);
}
bool sleeping(rt::Context& c) { return scenes::slept(c, g_play); }
// (Not for a few in a hundred: 30 pictures a second hold its 30.3 steps back by less than anyone sees.)
bool steps_crowd(float rate) { return 1000.0f / float(step_ms(at::kStepWaits[0].step)) > rate * 1.1f; }
const std::string& hint() { return scenes::hint(); }

ui::Land land() {
    const rt::Context* const c = current_context();
    return c && !g_choosing ? book::land(*c) : ui::Land{};
}

const ui::CaptainsBook& captains_book() {
    static ui::CaptainsBook known;
    rt::Context* const c = current_context();
    if (!c || g_choosing || !sched::on_main_thread()) return known = {};
    known = book::read(*c, g_play.know_all);
    if (known.under_way) known.course = course(*c);
    return known;
}

int32_t course() {
    const rt::Context* const c = current_context();
    return c && book::career(*c) ? course(*c) : -1;
}
void set_course(int32_t place) {
    rt::Context* const c = current_context();
    if (!c || !book::career(*c)) return;
    const std::string career = career_name(*c);
    std::erase_if(lines(), [&](const Line& each) { return each.what == "course" && each.career == career; });
    if (place >= 0) lines().push_back({career, "course", place, {}});
    keep_lines();
}

void remind(int32_t months, const std::string& text) {
    rt::Context* const c = current_context();
    if (!c || !book::career(*c)) return;
    std::string line;
    for (const char ch : text) line += uint8_t(ch) < 0x20 ? ' ' : ch;
    lines().push_back({career_name(*c), "remind", int32_t(ld32(*c, at::kCareerTime)) + months * int32_t(at::kMonth), line});
    keep_lines();
}
std::vector<ui::GameHooks::Reminder> reminders() {
    std::vector<ui::GameHooks::Reminder> all;
    rt::Context* const c = current_context();
    if (!c || !book::career(*c)) return all;
    const std::string career = career_name(*c);
    const int32_t now = int32_t(ld32(*c, at::kCareerTime)), month = int32_t(at::kMonth);
    for (const Line& each : lines())
        if (each.what == "remind" && each.career == career) all.push_back({std::max((each.number - now + month - 1) / month, 0), each.text});
    return all;
}
void forget(size_t which) {
    rt::Context* const c = current_context();
    if (!c || !book::career(*c)) return;
    const std::string career = career_name(*c);
    for (auto it = lines().begin(); it != lines().end(); ++it) {
        if (it->what != "remind" || it->career != career || which--) continue;
        lines().erase(it);
        return keep_lines();
    }
}

std::string trade_hint() { return g_merchant && g_play.trade_hint ? g_trade : desk::note(); }
// (Done as the page is next shown: between two of the game's own looks at its numbers.)
bool trade_all() { return g_merchant ? (g_trade_asked = true) : desk::repair_all(); }
bool trade_marked(int32_t amount) { return g_merchant && (g_trade_amount = amount) != 0; }

std::string status() { return g_at_sea && g_fight.empty() ? g_status : g_fight; }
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
const std::vector<std::string>& sea_log() { return g_journal.sea(); }
const std::vector<std::string>& talk_log() { return g_journal.told(); }
uint32_t unsaved() { return uint32_t(std::min<uint64_t>(g_unsaved_ms / 1000, UINT32_MAX)); }
bool save_now() { return g_save_soon = g_at_sea; }
bool saves_soon() { return g_save_soon && g_at_sea; }
uint32_t step_ms(uint32_t step) { return std::max(step * 100 / g_percent, 1u); }

}  // namespace qilin::host::comfort
