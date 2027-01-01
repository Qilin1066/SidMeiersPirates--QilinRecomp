// The pages of a port and the captain's own (see port_desk.hpp).
#include "port_desk.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <optional>
#include <utility>

#include "../platform/save_shelf.hpp"
#include "../platform/saves.hpp"
#include "../ui/menu_text.hpp"
#include "captains_book.hpp"
#include "comfort.hpp"
#include "comfort_rules.hpp"
#include "game_addresses.hpp"
#include "sched.hpp"
#include "win32_window.hpp"

namespace qilin::host::desk {
namespace {

namespace at = game::at;
using Play = platform::Settings::Play;
using ui::PortDesk;
using ui::PortOrder;

enum class Page : uint8_t { None, Other, Question, Town, Tavern, Shipwright, Map, Load, Save };

Play g_play;
std::filesystem::path g_folder;

Page g_page = Page::None, g_seen = Page::None;  // the one up, and the one the texts since the last picture tell of
int g_silent = 0;                               // pictures without a text
// A question's lines.
int32_t g_choices = 0;
uint32_t g_frame = 0;       // and where its numbers are
uint32_t g_barred = 0;      // a bit for each that can't be chosen
bool g_by_digit = false;    // one begins with a digit, which chooses it already
int32_t g_marked = -1;      // the save marked on a page of them
std::string g_sign;         // the last text on a port's signboard on the map
int g_sign_age = 99;
std::string g_course_name;  // of the port a course is set for
std::chrono::steady_clock::time_point g_escape{};
uint32_t g_held_back = 0;  // men in the tavern who weren't asked
std::string g_note;
int32_t g_noted = -2;

// The merchant's page as it came up.
uint32_t g_window = 0;
std::array<uint32_t, 7> g_before{};  // the gold and the six goods

// An order at the shipwright's.
struct Order {
    PortOrder what;
    uint32_t ships;
    int wait = 0, tries = 0;
    uint32_t count = 0;    // ships as the last was offered for sale
    bool offered = false;  // and that has been done
    int32_t done = 0, paid = 0, gold = 0;
};
std::optional<Order> g_order;
int32_t g_to_show = -1;
int g_to_show_wait = 0;

uint32_t ship(uint32_t which) { return at::kFleet + at::kFleetSize * which; }
int32_t word(const rt::Context& c, uint32_t a) { return int16_t(ld16(c, a)); }
int32_t whole(const rt::Context& c, uint32_t a) { return int32_t(ld32(c, a)); }
bool press(rt::Context& c, uint32_t code) {
    if (ld32(c, at::kKeyWaiting)) return false;
    return st32(c, at::kKeyWaiting, code), true;
}
// A question's line marked and chosen, while it waits for an answer.
bool answer(rt::Context& c, int32_t line) {
    if (c.esp >= g_frame || g_frame - c.esp > 0x1000 || line < 0 || line >= g_choices || (g_barred >> line & 1) || !press(c, 13)) return false;
    st32(c, g_frame + at::kQuestionMarked, uint32_t(line));
    return true;
}
int32_t asked_of(rt::Context& c, uint32_t function, uint32_t which, uint32_t town) {
    const rt::Context was = c;
    c.ecx = which, c.eax = town;
    const uint32_t answer = call_guest(c, function, {});
    c = was;
    return int32_t(answer);
}
comfort::Career career(const rt::Context& c) {
    comfort::Career s;
    s.crew = whole(c, at::kCrew), s.gold = whole(c, at::kGold), s.food = whole(c, at::kFood), s.food_over = whole(c, at::kFoodOver);
    s.cooper = (ld32(c, at::kSpecialists) & at::kCooper) != 0;
    return s;
}
// The captain's pages with their row of buttons at the foot.
bool tabs(const rt::Context& c) {
    const uint32_t pages = ld32(c, at::kStatusPages);
    return pages && guest_readable(pages, 16) && ld8(c, pages + 12);
}
uint32_t tab(const rt::Context& c) { return ld32(c, ld32(c, at::kStatusPages)); }

// A question's frame, from one of its lines being drawn.
void question(const rt::Context& c, uint32_t returns) {
    const uint32_t frame = c.esp + 4 + 8 * 4;
    if (g_seen != Page::Question && g_seen != Page::Town && g_seen != Page::Tavern) {
        g_by_digit = false;
        const uint32_t from = ld32(c, frame + at::kAskedFrom);
        g_seen = from >= at::kTavern && from < at::kTavernEnd ? Page::Tavern : Page::Question;
        if (from == at::kAskedInPort)
            for (uint32_t k = 1; k < 24 && g_seen != Page::Town; ++k)
                if (ld32(c, frame + at::kAskedFrom + 4 * k) == at::kPortAsks) g_seen = Page::Town;
    }
    if (returns == at::kQuestionWords) return;
    g_frame = frame;
    g_choices = whole(c, frame + at::kQuestionChoices), g_barred = ld32(c, frame + at::kQuestionBarred);
    const uint32_t line = ld32(c, c.esp + 4);
    for (uint32_t k = 0; k < 3 && guest_readable(line + k, 1); ++k) {
        const uint8_t ch = ld8(c, line + k);
        if (ch != ' ') return void(g_by_digit |= ch >= '0' && ch <= '9');
    }
}

std::string letters(const rt::Context& c, uint32_t a, size_t most) {
    std::string text;
    for (uint32_t k = 0; k < most && guest_readable(a + k, 1); ++k) {
        const uint8_t ch = ld8(c, a + k);
        if (!ch) break;
        if (ch < 0x80) text += char(ch);
        else text += char(0xC0 | ch >> 6), text += char(0x80 | (ch & 63));
    }
    return text;
}

// The next ship of an order, and what the game is told for it.
void carry_out(rt::Context& c) {
    Order& o = *g_order;
    if (g_page == Page::None) return g_order.reset();
    if (o.wait > 0) return void(--o.wait);
    if (o.what == PortOrder::Sell && o.offered && g_page == Page::Question) {
        // (Its first answer is yes.)
        if (answer(c, 0)) o.wait = 4;
        return;
    }
    if (g_page != Page::Shipwright) {
        if (++o.tries > 90) g_order.reset();
        return;
    }
    const uint32_t count = std::min(uint32_t(std::max(word(c, at::kFleetShips), 0)), at::kFleetCount), town = ld32(c, at::kInPort);
    if (std::exchange(o.offered, false) && count < o.count) ++o.done, o.ships &= ~(1u << count), o.tries = 0;
    const auto left = [&](uint32_t k) {
        if (!(o.ships >> k & 1)) return false;
        const int32_t gold = whole(c, at::kGold);
        if (o.what == PortOrder::Sell) return k > 0 && count > 1;
        if (o.what == PortOrder::Repair)
            return (word(c, ship(k) + at::kFleetHull) > 0 || word(c, ship(k) + at::kFleetSails) > 0) && asked_of(c, at::kRepairCosts, k, town) <= gold;
        const int32_t fits = book::shipwrights_upgrade(c, town);
        return fits >= 0 && !(ld32(c, ship(k) + at::kFleetUpgrades) >> fits & 1) && asked_of(c, at::kUpgradeCosts, k, town) < gold;
    };
    // (From the last: a ship sold moves those behind it up.)
    int32_t next = -1;
    for (uint32_t k = 0; k < count; ++k)
        if (left(k)) next = int32_t(k);
    if (next < 0 || ++o.tries > 12) {
        const int32_t gold = whole(c, at::kGold) - o.gold;
        platform::saves::tell(o.what == PortOrder::Sell ? text::filled("Sold for {0} gold.", {std::to_string(gold)}) : text::filled("Done for {0} gold.", {std::to_string(-gold)}));
        return g_order.reset();
    }
    if (ld32(c, at::kShipwrightsShip) != uint32_t(next)) {
        if (press(c, at::kShowShip + uint32_t(next))) o.wait = 3;
        return;
    }
    if (!press(c, o.what == PortOrder::Repair ? 512u : o.what == PortOrder::Sell ? 513u : 514u)) return;
    o.wait = 3, o.count = count;
    if (o.what == PortOrder::Sell) o.offered = true;
    else o.ships &= ~(1u << next), o.tries = 0;
}

// The map, and then the port on it.
void go_and_show(rt::Context& c) {
    if (g_to_show < 0) return;
    if (++g_to_show_wait > 60 || g_page == Page::None) return void(g_to_show = -1);
    if (g_to_show_wait % 4 != 1) return;
    if (g_page != Page::Map) {
        if (tabs(c)) (void)press(c, at::kFirstTab + 5);
        return;
    }
    if (press(c, at::kShowPort + uint32_t(g_to_show))) g_to_show = -1;
}

// Only so many men of those in the tavern are asked; the others are there again as the captain leaves it.
bool in_tavern(const rt::Context& c) {
    if (g_page == Page::Tavern || g_page == Page::Town || g_page == Page::Shipwright || g_page == Page::Map || g_window) return g_page == Page::Tavern;
    constexpr uint32_t kDeep = 0x3000;  // (its room has no question up: known by who called it)
    const uint32_t from = c.esp & ~3u;
    for (uint32_t a = from; a < from + kDeep; a += 4) {
        if ((!(a & 0xFFF) || a == from) && !guest_readable(a, 4)) return false;
        if (ld32(c, a) == at::kTavernLeft || ld32(c, a) == at::kTavernLeftByNight) return true;
    }
    return false;
}
void hire(rt::Context& c, bool inside) {
    inside = inside && g_play.hire_most != Play::Hire::All && in_tavern(c);
    if (!inside) {
        if (const uint32_t back = std::exchange(g_held_back, 0u)) st32(c, at::kMenInTavern, ld32(c, at::kMenInTavern) + back);
        return;
    }
    const int32_t most = (g_play.hire_most == Play::Hire::Needed ? book::hands_needed(c) : book::hands_room(c)) - whole(c, at::kCrew);
    const int32_t there = whole(c, at::kMenInTavern), asked = std::clamp(there, 0, std::max(most, 0));
    if (there <= asked || there > 2000) return;
    g_held_back += uint32_t(there - asked);
    st32(c, at::kMenInTavern, uint32_t(asked));
}

// The save marked on the game's page: the player's own name for it, and when it was written.
void look_at_save() {
    if (!g_play.save_names || (g_page != Page::Load && g_page != Page::Save) || g_marked < 0 || g_marked > 18) {
        if (g_page != Page::Load && g_page != Page::Save) g_noted = -2;
        g_note.clear();
        return;
    }
    if (std::exchange(g_noted, g_marked) == g_marked) return;
    g_note.clear();
    static constexpr const char* kOthers[] = {"quick", "arrival", "battle", "quit"};
    const std::string file = g_marked < 15 ? "slot" + std::to_string(g_marked + 1) : kOthers[g_marked - 15];
    const std::filesystem::path folder = platform::saves::game_folder(g_folder);
    std::string newest, newest_when;
    for (const platform::saves::Listed& each : platform::saves::listed(folder)) {
        if (each.when > newest_when) newest_when = each.when, newest = each.name;
        if (each.name == file) g_note = text::filled("Written {0}", {each.when});
    }
    if (g_note.empty()) return;
    if (newest == file) g_note += "\nThe newest of all";
    const platform::saves::Notes notes = platform::saves::notes_of(g_folder);
    const auto own = notes.find(file);
    if (own == notes.end()) return;
    if (!own->second.text.empty()) g_note = own->second.text + "\n" + g_note;
    if (!own->second.title.empty()) g_note = own->second.title + "\n" + g_note;
}

rt::Context* in_game() {
    rt::Context* const c = current_context();
    return c && sched::on_main_thread() ? c : nullptr;
}

}  // namespace

void choose(const Play& play) { g_play = play; }
void set_data_dir(const std::filesystem::path& folder) { g_folder = folder; }

void text(rt::Context& c) {
    const uint32_t from = ld32(c, c.esp);
    if (from >= at::kQuestion && from < at::kQuestionEnd) {
        if (from == at::kQuestionWords || from == at::kQuestionBarredLine || from == at::kQuestionMarkedLine || from == at::kQuestionLine) question(c, from);
        return;
    }
    const auto within = [from](uint32_t first, uint32_t end) { return from >= first && from < end; };
    if (g_seen == Page::Question || g_seen == Page::Town || g_seen == Page::Tavern) return;  // (it is before the page)
    if (within(at::kShipwright, at::kShipwrightEnd)) g_seen = Page::Shipwright;
    else if (within(at::kMap, at::kMapEnd)) {
        g_seen = Page::Map;
        if (from == at::kMapSign) g_sign = letters(c, ld32(c, c.esp + 4), 120), g_sign_age = 0;
        else if ((from == at::kMapName || from == at::kMapNameFar || from == at::kMapNameSlanted) && !g_course_name.empty() &&
                 letters(c, ld32(c, c.esp + 4), 40) == g_course_name)
            st32(c, c.esp + 20, 0xFF000000u | at::kCourseColour);
    } else if (from == at::kLoadTitle) g_seen = Page::Load, g_marked = whole(c, c.esp + 36 + 0x14);
    else if (from == at::kSaveTitle) g_seen = Page::Save, g_marked = whole(c, c.esp + 36 + 0x20);
    else if (g_seen == Page::None) g_seen = Page::Other;
}

void played(rt::Context& c) {
    g_page = g_seen = Page::None, g_silent = 0, g_window = 0, g_to_show = -1;
    g_order.reset();
    hire(c, false);
}

void picture(rt::Context& c) {
    if (const Page seen = std::exchange(g_seen, Page::None); seen != Page::None) g_page = seen, g_silent = 0;
    else if (++g_silent > 30) g_page = Page::None;
    ++g_sign_age;
    const uint32_t window = g_page == Page::Shipwright || g_page == Page::Map ? 0 : book::merchants_window(c);
    if (std::exchange(g_window, window) != window && window)
        for (uint32_t k = 0; k < g_before.size(); ++k) g_before[k] = ld32(c, at::kGold + 4 * k);
    g_course_name.clear();
    if (g_page == Page::Map)
        if (const int32_t place = comfort::course(); place >= 0) g_course_name = book::place_name(c, uint32_t(place));
    hire(c, true);
    look_at_save();
    if (g_order) carry_out(c);
    else go_and_show(c);
}

bool key(uint32_t key, bool shift) {
    rt::Context* const c = in_game();
    if (!c || g_page == Page::None || win::typing_field()) return false;
    constexpr uint32_t kTab = 9, kReturn = 13, kEscape = 27, kSpace = 32, kPageUp = 0x21, kPageDown = 0x22, kLeft = 0x25, kRight = 0x27, kSide1 = 5, kSide2 = 6;
    const bool asks = g_page == Page::Question || g_page == Page::Town || g_page == Page::Tavern;
    if (asks && key >= '1' && key <= '9' && !g_by_digit) return answer(*c, int32_t(key - '1'));
    // (Return and Space with no line marked leave it too.)
    const bool nothing = (key == kReturn || key == kSpace) && c->esp < g_frame && g_frame - c->esp <= 0x1000 && whole(*c, g_frame + at::kQuestionMarked) < 0;
    if (g_page == Page::Town && (key == kEscape || nothing) && g_play.ask_leave) {
        const auto pressed = std::chrono::steady_clock::now();
        if (pressed - std::exchange(g_escape, pressed) < std::chrono::seconds(4)) return false;
        platform::saves::tell("This leaves the port: press it again to sail away.");
        return true;
    }
    if (g_window && shift && g_play.trade_tens && (key == kLeft || key == kRight)) return comfort::trade_marked(key == kLeft ? 10 : -10);
    if (asks || g_page == Page::Shipwright || g_window) return false;
    if (tabs(*c)) {
        // (The book of words turns its own pages by the mouse's two.)
        const bool side = tab(*c) != 8;
        if (key == kPageUp || (key == kSide1 && side)) return press(*c, at::kTabBefore);
        if (key == kPageDown || (key == kSide2 && side)) return press(*c, at::kTabAfter);
        if (key >= '0' && key <= '9') return press(*c, at::kFirstTab + (key == '0' ? 9 : key - '1'));
    }
    if (g_page != Page::Map) return false;
    if (key == kTab) {
        const int32_t place = shown_port();
        if (place < 0) return false;
        const bool set = comfort::course() != place;
        comfort::set_course(set ? place : -1);
        platform::saves::tell(text::filled(set ? "Your course: {0}" : "No course for {0} any more.", {book::place_name(*c, uint32_t(place))}));
        return true;
    }
    if (key >= 'A' && key <= 'Z') {
        // The next port the captain knows by that letter, after the one shown.
        const int32_t shown = shown_port();
        int32_t first = -1, after = -1;
        for (const ui::CaptainsBook::Port& p : book::read(*c, false).ports) {
            if (p.name.empty() || (p.name[0] & ~32) != char(key)) continue;
            if (first < 0) first = int32_t(p.place);
            if (after < 0 && int32_t(p.place) > shown) after = int32_t(p.place);
        }
        if (first < 0) return false;
        return press(*c, at::kShowPort + uint32_t(after >= 0 ? after : first));
    }
    return false;
}

PortDesk now() {
    PortDesk d;
    rt::Context* const at_work = in_game();
    if (!at_work || !book::career(*at_work)) return d;
    rt::Context& c = *at_work;
    const uint32_t town = ld32(c, at::kInPort);
    d.gold = whole(c, at::kGold), d.crew = whole(c, at::kCrew), d.months = comfort::food_months(career(c)), d.busy = g_order.has_value();
    d.hold_free = book::hold_free(c);
    if (town < at::kTownCount) d.port = book::place_name(c, town);
    if (g_window) {
        d.who = PortDesk::Who::Merchant;
        d.merchants_gold = whole(c, g_window + 16);
        for (uint32_t k = 0; k < d.goods.size(); ++k) {
            const int32_t mine = whole(c, at::kFood + 4 * k);
            d.goods[k] = {mine, whole(c, g_window + 20 + 4 * k), whole(c, g_window + 48 + 4 * k), mine - int32_t(g_before[k + 1])};
        }
    } else if (g_page == Page::Shipwright && town < at::kTownCount) {
        d.who = PortDesk::Who::Shipwright;
        const ui::CaptainsBook known = book::read(c, false);
        const int32_t fits = book::shipwrights_upgrade(c, town);
        if (fits >= 0) d.fits = known.upgrade_names[size_t(fits & 7)];
        for (uint32_t k = 0; k < known.fleet.size(); ++k) {
            const ui::CaptainsBook::Ship& s = known.fleet[k];
            const int32_t best = s.best;
            d.fleet.push_back({.name = s.name, .kind = s.kind, .hull = s.hull, .sails = s.sails, .hold = s.hold, .room = s.room, .guns = s.guns, .best = best,
                               .repair = s.hull > 0 || s.sails > 0 ? asked_of(c, at::kRepairCosts, k, town) : 0, .sale = asked_of(c, at::kShipSells, k, town),
                               .fitting = fits >= 0 ? asked_of(c, at::kUpgradeCosts, k, town) : 0, .fitted = fits >= 0 && (s.upgrades >> fits & 1)});
        }
    }
    return d;
}

bool trade(int32_t good, int32_t amount) {
    rt::Context* const c = in_game();
    if (!c || !g_window || good < 0 || good > 5 || !amount) return false;
    return book::trade(*c, g_window, amount > 0 ? good + 8 : good, std::abs(amount));
}
void untrade() {
    rt::Context* const c = in_game();
    if (!c || !g_window) return;
    const auto more = [&](int32_t k) { return whole(*c, at::kFood + 4 * uint32_t(k)) - int32_t(g_before[size_t(k) + 1]); };
    // (What was bought goes back first, for its gold and its room; twice, as the merchant may run out of gold on the way.)
    for (int round = 0; round < 2; ++round) {
        for (int32_t k = 0; k < 6; ++k)
            if (more(k) > 0) (void)trade(k, -more(k));
        for (int32_t k = 0; k < 6; ++k)
            if (more(k) < 0) (void)trade(k, -more(k));
    }
}
void provision(int32_t months) {
    rt::Context* const c = in_game();
    if (!c || !g_window) return;
    comfort::Career s = career(*c);
    const int32_t had = s.food;
    while (comfort::food_months(s) < months && s.food < had + 5000) ++s.food;
    if (s.food > had) (void)trade(0, s.food - had);
}

void order(PortOrder what, uint32_t ships) {
    if (rt::Context* const c = in_game(); c && g_page == Page::Shipwright && !g_order) g_order = Order{.what = what, .ships = ships & 0xFF, .gold = whole(*c, at::kGold)};
}
bool repair_all() {
    if (!in_game() || g_page != Page::Shipwright) return false;
    order(PortOrder::Repair, 0xFF);
    return true;
}

bool can_show(uint32_t place) {
    const rt::Context* const c = in_game();
    return c && place < at::kPortCount && (g_page == Page::Map || (g_page != Page::None && tabs(*c)));
}
void show(uint32_t place) {
    if (can_show(place)) g_to_show = int32_t(place), g_to_show_wait = 0;
}
int32_t shown_port() {
    const rt::Context* const c = in_game();
    if (!c || g_page != Page::Map || g_sign_age > 3) return -1;
    int32_t found = -1;
    size_t longest = 0;
    for (uint32_t k = 0; k < at::kTownCount; ++k)
        if (const std::string name = book::place_name(*c, k); name.size() > longest && g_sign.find(name) != std::string::npos) longest = name.size(), found = int32_t(k);
    return found;
}
std::string note() { return g_page == Page::Load || g_page == Page::Save ? g_note : std::string(); }

}  // namespace qilin::host::desk
