// The captain's book (see captains_book.hpp).
#include "captains_book.hpp"

#include <bit>
#include <optional>
#include <string_view>
#include <utility>

#include "captains_book_rules.hpp"
#include "comfort_rules.hpp"
#include "game_addresses.hpp"
#include "sched.hpp"

namespace qilin::host::book {
namespace {

namespace at = game::at;
using ui::CaptainsBook;

int32_t whole(const rt::Context& c, uint32_t a) { return int32_t(ld32(c, a)); }
int32_t word(const rt::Context& c, uint32_t a) { return int16_t(ld16(c, a)); }

// The game's letters are Windows' Latin ones; the menu's are UTF-8.
std::string latin(const rt::Context& c, uint32_t a, uint32_t most) {
    std::string text;
    for (uint32_t k = 0; k < most && guest_readable(a + k, 1); ++k) {
        const uint8_t ch = ld8(c, a + k);
        if (!ch) break;
        if (ch < 0x80) text += ch < 0x20 ? ' ' : char(ch);
        else if (ch >= 0xA0) text += char(0xC0 | ch >> 6), text += char(0x80 | (ch & 63));
    }
    return text;
}
// One of its tables of names: each of 12 bytes, the last four where the text is.
std::string name(const rt::Context& c, uint32_t table, uint32_t which) {
    const uint32_t text = ld32(c, table + at::kNameSize * which + at::kNameText);
    return text ? latin(c, text, 40) : std::string();
}

uint32_t town(uint32_t place) { return at::kTowns + at::kTownSize * place; }
uint32_t trade_of(uint32_t place) { return at::kTrades + at::kTradeSize * place; }

// What the game writes its texts into, as it was once this is gone.
class AsItWas {
public:
    explicit AsItWas(rt::Context& c) : c_(c), was_(c) {
        for (uint32_t k = 0; k < kept_.size(); ++k) kept_[k] = ld32(c, at::kTextWritten + 4 * k);
    }
    ~AsItWas() {
        for (uint32_t k = 0; k < kept_.size(); ++k) st32(c_, at::kTextWritten + 4 * k, kept_[k]);
        c_ = was_;
    }
    AsItWas(const AsItWas&) = delete;
    AsItWas& operator=(const AsItWas&) = delete;

private:
    rt::Context& c_;
    const rt::Context was_;
    std::array<uint32_t, 1024> kept_{};
};

// The game's own words, in its language, as its texts have them: a list of them for each name a text can have in it
// ("@RANK"), which 0x4F61A0 looks up. `words` is filled as far as there are any.
template <size_t N>
void own_words(const rt::Context& c, std::string_view of, std::array<std::string, N>& words) {
    const auto there = [&](uint32_t a, uint32_t size) { return a && guest_readable(a, size); };
    const uint32_t names = ld32(c, at::kTexts + at::kTextNames), count = std::min(ld32(c, at::kTexts + at::kTextNameCount), 500u);
    if (!there(names, 4 * count)) return;
    for (uint32_t k = 0; k < count; ++k) {
        const uint32_t each = ld32(c, names + 4 * k);
        if (!there(each, 12) || ld32(c, each) != at::kTextNameList) continue;
        std::string called = latin(c, ld32(c, each + 4), 40);
        if (called.starts_with('@')) called.erase(0, 1);
        if (called != of) continue;
        const uint32_t list = ld32(c, each + 8);
        if (!there(list, 16)) return;
        const uint32_t first = ld32(c, list + 4), all = std::min(ld32(c, list + 12), uint32_t(N));
        for (uint32_t which = 0; there(first, 4 * all) && which < all; ++which)
            if (const uint32_t text = ld32(c, first + 4 * which)) words[which] = latin(c, text, 60);
        return;
    }
}

struct Words {
    std::array<std::string, at::kShipKindCount> ships;
    std::array<std::string, 8> upgrades, effects, specialists;
    std::array<std::string, 11> ranks;
};
const Words& words(const rt::Context& c) {
    static Words known;
    if (known.ships[0].empty()) {
        own_words(c, "SHIPTYPE", known.ships), own_words(c, "UPGRADE", known.upgrades), own_words(c, "UPGRADED", known.effects);
        own_words(c, "SPEC", known.specialists), own_words(c, "RANK", known.ranks);
    }
    return known;
}

CaptainsBook::Way way_between(int32_t x, int32_t y, int32_t to_x, int32_t to_y) {
    return {leagues(to_x - x, to_y - y), way(to_x - x, to_y - y)};
}

CaptainsBook::Port port(const rt::Context& c, uint32_t place) {
    const uint32_t a = town(place), trade = trade_of(place), flags = ld32(c, a + at::kTownFlags);
    CaptainsBook::Port p;
    p.place = place;
    p.x = whole(c, a + at::kTownX), p.y = whole(c, a + at::kTownY);
    p.name = place_name(c, place);
    p.nation = int8_t(ld8(c, a + at::kTownNation));
    p.way = way_to(c, place);
    p.people = 200 * ld8(c, a + at::kTownPeople);
    p.soldiers = 20 * std::max(int32_t(int8_t(ld8(c, a + at::kTownSoldiers))), 0);
    p.wealth = std::clamp(whole(c, a + at::kTownWealth) / 50, 0, 3);
    p.visited = (flags & at::kTownVisited) != 0;
    p.known = (flags & at::kTownKnown) != 0 || (ld32(c, at::kCareerFlags) & at::kAllTownsKnown);
    const bool stands = place < at::kPortCount && !(flags & at::kTownInRuins);
    if (stands) {
        for (uint32_t k = 0; k < CaptainsBook::kGoods; ++k) {
            p.prices[k] = word(c, trade + at::kTradePrices + 2 * k);
            p.stock[k] = whole(c, trade + at::kTradeStock + 4 * k);
            p.market |= p.prices[k] > 0;
        }
        p.merchants_gold = whole(c, trade + at::kTradeMerchantsGold);
        p.recruits = word(c, trade + at::kTradeRecruits);
    }
    if (stands && !(flags & at::kNoShipwright) && whole(c, a + at::kTownKind) < 4) p.upgrade = shipwright(ld32(c, trade + at::kTradeNumber), place);
    if (const int32_t how = word(c, trade + at::kTradeDaughter); how > 0) p.daughter = how, p.beauty = int32_t(ld32(c, trade + at::kTradeNumber) & 3);
    return p;
}

// A ship of the fleet without its names.
std::optional<CaptainsBook::Ship> ship(const rt::Context& c, uint32_t which) {
    const uint32_t a = at::kFleet + at::kFleetSize * which;
    const int32_t kind = word(c, a);
    if (kind < 0 || kind >= int32_t(at::kShipKindCount)) return std::nullopt;
    const uint32_t made = at::kShipKinds + at::kShipKindSize * uint32_t(kind);
    CaptainsBook::Ship s;
    s.crew = word(c, a + at::kFleetCrew), s.hull = std::clamp(word(c, a + at::kFleetHull), 0, 100), s.sails = std::clamp(word(c, a + at::kFleetSails), 0, 100);
    s.upgrades = ld32(c, a + at::kFleetUpgrades) & 0xFF;
    s.needed = crew_needed(kind, whole(c, made + at::kKindNeeds), s.hull + s.sails, whole(c, at::kDifficulty));
    s.room = whole(c, made + at::kKindCrew), s.hold = whole(c, made + at::kKindHold), s.guns = whole(c, made + at::kKindGuns);
    for (uint32_t k = 0; k < 16; ++k) s.best = std::max(s.best, int32_t(int8_t(ld8(c, at::kWindTable + 16 * (uint32_t(kind) % 9) + k))));
    if (s.upgrades & 4) s.room += s.room / 2;  // (the third, more hammocks)
    return s;
}

// Somebody sought, as far as the game's map tells of them (0x44D2E0).
std::optional<CaptainsBook::Person> person(const rt::Context& c, uint32_t which) {
    const uint32_t a = at::kSought + at::kSoughtSize * which;
    if (!word(c, a)) return std::nullopt;
    const uint32_t who = ld16(c, a + at::kSoughtWho), known = ld16(c, a + at::kSoughtKnown);
    if (!(known & 0x48)) return std::nullopt;
    CaptainsBook::Person p;
    if (who >= 1 && who <= 9) p.name = name(c, at::kPirateNames, who);
    else if (who >= 0x1E && who <= 0x27) p.name = name(c, at::kWantedNames, who - 0x1E);
    else if (who >= 0x28 && who <= 0x2A) p.name = name(c, at::kEvilNames, who - 0x28);
    if (p.name.empty()) return std::nullopt;
    if (known & 8) p.home = place_name(c, ld16(c, a + at::kSoughtHome));
    if (known & 0x40) {
        const uint32_t seen = ld16(c, a + at::kSoughtSeen), going = ld16(c, a + at::kSoughtGoing);
        p.seen = place_name(c, seen);
        if (going != seen) p.going = place_name(c, going);
        p.months_ago = std::max(whole(c, at::kCareerTime) - whole(c, a + at::kSoughtTime), 0) / int32_t(at::kMonth);
        if (seen < at::kTownCount) p.place = seen, p.way = way_to(c, seen);
    }
    return p;
}

int32_t deed_count(const rt::Context& c) { return std::clamp(whole(c, at::kDeedCount), 0, 999); }
uint32_t deed(int32_t which) { return at::kDeeds + at::kDeedSize * uint32_t(which); }
constexpr bool remembered(int32_t type) { return (type >= 36 && type <= 39) || (type >= 41 && type <= 46) || type == 48 || type == 49 || type == 51; }
// One of its events as the game says it. (Within an AsItWas.)
std::string deed_text(rt::Context& c, int32_t which) {
    // (Its number, the three values of it, and a place for what the game thinks of it: one of its stack.)
    const uint32_t a = deed(which);
    c.esp -= 16;
    c.eax = ld32(c, a + 4), c.ecx = uint32_t(which);
    call_guest(c, at::kDeedText, {ld32(c, a + 8), ld32(c, a + 12), c.esp});
    c.esp += 16;
    return latin(c, at::kTextWritten, 200);
}

// The career's log: how often what happened, and the days worth remembering in the game's own words.
void deeds(rt::Context& c, CaptainsBook& book) {
    static std::vector<CaptainsBook::Deed> said;
    static std::array<int32_t, 2> said_at{-1, -1};
    const int32_t count = deed_count(c);
    const bool again = std::exchange(said_at, {count, book.time}) != std::array{count, book.time};
    if (again) said.clear();
    CaptainsBook::Counts& n = book.counts;
    for (int32_t k = 0; k < count; ++k) {
        const uint32_t a = at::kDeeds + at::kDeedSize * uint32_t(k);
        const int32_t type = int8_t(ld8(c, a)), what = whole(c, a + 4);
        if (type <= 0) continue;  // (one the game keeps to itself)
        switch (type) {
        case 33: ++n.taken, ++n.taken_from[size_t(what >> 8 & 7)]; break;
        case 34: ++n.sunk; break;
        case 35: ++n.visited; break;
        case 36: n.promotions += (what & 15) > 1; break;
        case 39: ++n.criminals; break;
        case 41: ++n.suitors; break;
        case 44: ++n.treasures; break;
        case 45: ++n.relatives; break;
        case 46: ++n.cities; break;
        case 47: n.sacked += 1; break;
        case 48: ++n.pirates; break;
        case 49: ++(what == -1 ? n.marooned : n.jailed); break;
        default: break;
        }
    }
    if (again) {
        const AsItWas after(c);
        for (int32_t k = 0; k < count; ++k) {
            const uint32_t a = at::kDeeds + at::kDeedSize * uint32_t(k);
            if (remembered(int8_t(ld8(c, a)))) said.push_back({deed_text(c, k), whole(c, a + 16)});
        }
    }
    book.milestones = said;
}

}  // namespace

std::string place_name(const rt::Context& c, uint32_t place) { return place < at::kTownCount ? name(c, at::kTownNames, place) : std::string(); }
std::string captain(const rt::Context& c) { return name(c, at::kCaptainEntry, 0); }

ui::Land land(const rt::Context& c) {
    if (!sched::on_main_thread() || !career(c)) return {};
    std::vector<int8_t> cells(at::kGroundAcross * at::kGroundUp);
    for (uint32_t k = 0; k < cells.size(); ++k) cells[k] = int8_t(ld8(c, at::kGround + k));
    return ui::land_of(cells, int32_t(at::kGroundAcross), int32_t(at::kGroundUp));
}

CaptainsBook::Way way_to(const rt::Context& c, uint32_t place) {
    const int32_t unit = int32_t(at::kMapUnit);
    return way_between(whole(c, at::kShipX) / unit, whole(c, at::kShipY) / unit, whole(c, town(place) + at::kTownX), whole(c, town(place) + at::kTownY));
}

CaptainsBook::Ship flagship(const rt::Context& c) { return ship(c, 0).value_or(CaptainsBook::Ship{}); }
int32_t hands_needed(const rt::Context& c) {
    int32_t all = 0;
    for (uint32_t k = 0; k < at::kFleetCount; ++k)
        if (const auto s = ship(c, k)) all += s->needed;
    return all;
}

int32_t hands_room(const rt::Context& c) {
    int32_t all = 0;
    for (uint32_t k = 0; k < at::kFleetCount; ++k)
        if (const auto s = ship(c, k)) all += s->room;
    return all;
}
int32_t hold_free(const rt::Context& c) {
    int32_t all = 0;
    for (uint32_t k = 0; k < at::kFleetCount; ++k)
        if (const auto s = ship(c, k)) all += s->hold;
    for (uint32_t k = 0; k < CaptainsBook::kGoods; ++k) all -= whole(c, at::kFood + 4 * k);
    return all;
}
int32_t shipwrights_upgrade(const rt::Context& c, uint32_t place) { return place < at::kPortCount ? port(c, place).upgrade : -1; }

std::pair<uint32_t, std::string> somebody_near(const rt::Context& c, int32_t leagues) {
    std::pair<uint32_t, std::string> nearest{at::kTownCount, {}};
    for (uint32_t k = 0; k < at::kSoughtCount; ++k) {
        const auto p = person(c, k);
        if (!p || p->place >= at::kTownCount || !p->going.empty() || p->way.leagues > leagues) continue;
        leagues = p->way.leagues, nearest = {p->place, p->name};
    }
    return nearest;
}

bool career(const rt::Context& c) {
    const auto within = [](int32_t n, int32_t least, int32_t most) { return n >= least && n <= most; };
    return within(whole(c, at::kCrew), 1, 9999) && within(whole(c, at::kFirstYear), 1500, 1800) && within(whole(c, at::kCareerTime), 0, 6000 * 12 * 100) &&
           within(word(c, at::kFleet), 0, int32_t(at::kShipKindCount) - 1) && within(whole(c, at::kDifficulty), 0, 4) &&
           within(whole(c, at::kShipX) / int32_t(at::kMapUnit), 1, 1000) && within(whole(c, at::kShipY) / int32_t(at::kMapUnit), 1, 1000);
}

CaptainsBook read(rt::Context& c, bool all) {
    CaptainsBook book;
    if (!sched::on_main_thread() || !career(c)) return book;
    const Words& own = words(c);
    book.under_way = true;
    book.captain = captain(c);
    book.time = whole(c, at::kCareerTime);
    comfort::Career when;
    when.time = book.time, when.first_year = book.first_year = whole(c, at::kFirstYear);
    book.date = comfort::date(when);
    book.crew = whole(c, at::kCrew), book.gold = whole(c, at::kGold);
    book.specialists = ld32(c, at::kSpecialists);
    book.upgrade_names = own.upgrades, book.upgrade_effects = own.effects, book.kind_names = own.ships, book.specialist_names = own.specialists, book.rank_names = own.ranks;
    for (uint32_t k = 0; k < at::kTownCount; ++k) {
        const int32_t kind = whole(c, town(k) + at::kTownKind);
        if (kind < 0 || kind > 7 || whole(c, town(k) + at::kTownX) <= 0) continue;
        CaptainsBook::Port p = port(c, k);
        if (p.name.empty() || !(p.known || all)) continue;
        if (!p.visited && !all) p.upgrade = -1;
        book.ports.push_back(std::move(p));
    }
    for (uint32_t k = 0; k < at::kPortCount; ++k) book.acres += 50 * std::max(whole(c, trade_of(k) + at::kTradeAcres), 0);

    for (uint32_t k = 0; k < at::kFleetCount; ++k) {
        auto s = ship(c, k);
        if (!s) continue;
        s->name = name(c, at::kShipNames, k), s->kind = own.ships[ld16(c, at::kFleet + at::kFleetSize * k)];
        book.crew_needed += s->needed, book.crew_room += s->room, book.hold_all += s->hold;
        book.fleet.push_back(*std::move(s));
    }
    book.hold_room = book.hold_all;
    for (uint32_t k = 0; k < CaptainsBook::kGoods; ++k) book.hold[k] = whole(c, at::kFood + 4 * k), book.hold_room -= book.hold[k];

    for (uint32_t k = 0; k < uint32_t(CaptainsBook::kNations); ++k) {
        CaptainsBook::Nation& n = book.nations[k];
        n.standing = word(c, at::kStanding + 2 * k), n.rank = std::clamp(word(c, at::kRank + 2 * k), 0, 10);
        for (uint32_t other = 0; other < uint32_t(CaptainsBook::kNations); ++other) n.towards[other] = other == k ? 0 : whole(c, at::kAccords + 4 * (k + 8 * other));
    }
    book.wealth = whole(c, at::kPlunderOfAll) + 10 * book.acres;
    book.next_wealth = next_wealth(book.wealth);
    for (uint32_t k = 0; k < at::kSoughtCount; ++k)
        if (auto p = person(c, k)) book.people.push_back(*std::move(p));
    for (uint32_t k = 0; k < 4; ++k) {
        const uint32_t a = at::kQuests + at::kQuestSize * k, pieces = ld32(c, a + at::kQuestPieces);
        if (whole(c, a) <= 0) continue;
        // (Until its first piece is there, the quest is only heard of.)
        book.quests.push_back({int32_t(k), (pieces & 0x80000000) ? 4 : std::popcount(pieces >> 8 & 15)});
    }
    deeds(c, book);
    return book;
}

std::vector<ui::Career::Event> great_events(rt::Context& c, const std::vector<ui::Career::Event>& known) {
    std::vector<ui::Career::Event> fresh;
    constexpr int32_t kSacked = 47, kUnit = int32_t(at::kMapUnit);
    std::optional<AsItWas> after;
    for (int32_t k = 0, count = deed_count(c); k < count; ++k) {
        const uint32_t a = deed(k);
        const int32_t type = int8_t(ld8(c, a)), time = whole(c, a + 16);
        if (!remembered(type) && type != kSacked) continue;
        if (std::ranges::any_of(known, [&](const ui::Career::Event& e) { return e.time == time && e.type == type; })) continue;
        if (!after) after.emplace(c);
        fresh.push_back({time, type, whole(c, a + 20) / kUnit, whole(c, a + 24) / kUnit, deed_text(c, k)});
    }
    return fresh;
}

uint32_t kinds_taken(const rt::Context& c) {
    uint32_t kinds = 0;
    for (int32_t k = 0, count = deed_count(c); k < count; ++k)
        if (const uint32_t a = deed(k), kind = ld32(c, a + 4) & 0xFF; int8_t(ld8(c, a)) == 33 && kind < at::kShipKindCount) kinds |= 1u << kind;
    return kinds;
}

uint32_t merchants_window(const rt::Context& c) {
    constexpr uint32_t kDeep = 0x3000;
    for (uint32_t a = c.esp & ~3u; a < (c.esp & ~3u) + kDeep; a += 4) {
        if (!(a & 0xFFF) || a == (c.esp & ~3u))
            if (!guest_readable(a, 4)) return 0;
        if (ld32(c, a) != at::kMerchantMade || a < c.esp + at::kMerchantKept) continue;
        // (What it was given is overwritten there; its maker's ebp, which it keeps, is the window too.)
        const uint32_t window = ld32(c, a - at::kMerchantKept);
        return window && guest_readable(window, 0x64) ? window : 0;
    }
    return 0;
}

int32_t pointed_at(const rt::Context& c, uint32_t window) {
    const uint32_t rows = ld32(c, window + 0x60);
    if (!rows || !guest_readable(rows, 12)) return -1;
    const int32_t at = whole(c, rows + 8);
    return at >= 0 && at <= 5 ? at + 8 : at >= 6 && at <= 11 ? at - 6 : -1;
}

int32_t marked(const rt::Context& c, uint32_t window) {
    const int32_t good = whole(c, window + at::kMerchantMarked);
    return good >= 1 && good <= 6 ? good - 1 : -1;
}

bool trade(rt::Context& c, uint32_t window, int32_t pointed, int32_t most) {
    if (pointed < 0) return false;
    const bool buys = pointed >= 8;
    const uint32_t good = uint32_t(pointed % 8) + 1, store = at::kGold + 4 * good;
    const rt::Context was = c;
    const uint32_t before = ld32(c, store);
    for (int32_t k = 0; k < most; ++k) {
        const uint32_t had = ld32(c, store);
        c.ebx = 0;  // without its sound each time
        c.edi = buys ? window : good;
        call_guest(c, buys ? at::kBuyOne : at::kSellOne, {buys ? good : window});
        if (ld32(c, store) == had) break;
    }
    c = was;
    return ld32(c, store) != before;
}

}  // namespace qilin::host::book
