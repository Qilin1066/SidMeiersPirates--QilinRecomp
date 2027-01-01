// What is kept of every career the player has sailed (the menu's Captain page: the map of the voyage, the goals, all
// careers side by side, a career's story): a file for each in the data folder's `careers`, written by
// host/chronicle.cpp out of the captain's book once a month of the game's. The game knows nothing of it.
#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "captains_book.hpp"

namespace qilin::ui {

inline constexpr int32_t kGameMonth = 6000;  // of the game's time (game_addresses.hpp: kMonth)

// What can be counted of a career, for its curves, the records and the goals.
enum class Measure : uint8_t {
    Wealth, Gold, Crew, Ships, Ports, Taken, Sunk, Sacked, Treasures, Pirates, Criminals, Relatives, Cities, Suitors, Promotions, Leagues, Kinds, Land, Rank, Specialists, Courts, Refits,
};
inline constexpr size_t kMeasures = 22;
using Counted = std::array<int32_t, kMeasures>;
constexpr int32_t of(const Counted& all, Measure m) { return all[size_t(m)]; }

struct Career {
    struct Month {
        int32_t time = 0;
        Counted counted{};
        bool operator==(const Month&) const = default;
    };
    struct Place {
        int32_t time = 0, x = 0, y = 0;  // on the game's map
        bool operator==(const Place&) const = default;
    };
    struct Event {
        int32_t time = 0, type = 0, x = 0, y = 0;  // type: the game's own number of it (captains_book.cpp)
        std::string text;
        bool operator==(const Event&) const = default;
    };
    struct Goal {
        std::string name;
        int32_t time = 0;
        bool operator==(const Goal&) const = default;
    };
    std::string captain;
    int32_t first_year = 0, level = 0;
    uint32_t kinds = 0;    // the kinds of ships taken, a bit each
    uint32_t seconds = 0;  // played
    int32_t leagues = 0;   // sailed
    std::string file;      // its own, without the ending
    std::vector<Month> months;
    std::vector<Place> track;
    std::vector<Event> events;
    std::vector<Goal> goals;

    int32_t now() const { return std::max(months.empty() ? 0 : months.back().time, track.empty() ? 0 : track.back().time); }
    // As it stood then; nothing before it began.
    const Counted* at(int32_t time) const {
        const Counted* found = nullptr;
        for (const Month& m : months)
            if (m.time <= time) found = &m.counted;
        return found;
    }
    const Counted& last() const {
        static constexpr Counted kNone{};
        return months.empty() ? kNone : months.back().counted;
    }
    // An earlier save was loaded: what came after it hasn't been.
    void go_back(int32_t time) {
        const auto later = [&](const auto& each) { return each.time > time; };
        std::erase_if(months, later), std::erase_if(track, later), std::erase_if(events, later), std::erase_if(goals, later);
        if (!months.empty()) leagues = std::min(leagues, std::max(of(months.back().counted, Measure::Leagues), 0));
        else leagues = 0;
    }
    // The ship is here now: a point of her track where she has come far enough, and the way added up.
    void sail(const Place& to) {
        constexpr int32_t kFar = 60;  // further than she sails between two looks: another save, or a passage overland
        if (track.empty()) return track.push_back(to);
        const int32_t dx = std::abs(to.x - track.back().x), dy = std::abs(to.y - track.back().y);
        if (std::max(dx, dy) < 2) return;
        if (std::max(dx, dy) < kFar) leagues += ui::leagues(dx, dy);
        track.push_back(to);
        if (track.size() > 20000)  // (a long life: every second point of the older half)
            for (size_t k = 1, half = track.size() / 2; k < half; ++k, --half) track.erase(track.begin() + std::ptrdiff_t(k));
    }
    // This month's figures; those of the month that isn't over give way to them.
    void count(int32_t time, const Counted& counted) {
        if (!months.empty() && months.back().time / kGameMonth == time / kGameMonth) months.back() = {time, counted};
        else months.push_back({time, counted});
    }
};

// A career that begins anew under a name there is already: the one before is kept under another.
inline bool begins_anew(const Career& known, int32_t time) { return time < 2 * kGameMonth && known.now() > 12 * kGameMonth; }

// What is counted of the career under way. `own`: what was kept of it, for the way sailed and the kinds taken.
inline Counted counted(const CaptainsBook& book, const Career& own) {
    Counted all{};
    const auto put = [&](Measure m, int32_t v) { all[size_t(m)] = std::max(v, 0); };
    const CaptainsBook::Counts& n = book.counts;
    put(Measure::Wealth, book.wealth), put(Measure::Gold, book.gold), put(Measure::Crew, book.crew), put(Measure::Ships, int32_t(book.fleet.size()));
    put(Measure::Ports, int32_t(std::ranges::count_if(book.ports, &CaptainsBook::Port::visited)));
    put(Measure::Taken, n.taken), put(Measure::Sunk, n.sunk), put(Measure::Sacked, n.sacked), put(Measure::Treasures, n.treasures), put(Measure::Pirates, n.pirates);
    put(Measure::Criminals, n.criminals), put(Measure::Relatives, n.relatives), put(Measure::Cities, n.cities), put(Measure::Suitors, n.suitors), put(Measure::Promotions, n.promotions);
    put(Measure::Leagues, own.leagues), put(Measure::Land, book.acres);
    const auto bits = [](uint32_t v) {
        int32_t count = 0;
        for (; v; v &= v - 1) ++count;
        return count;
    };
    put(Measure::Kinds, bits(own.kinds)), put(Measure::Specialists, bits(book.specialists & 0xFF));
    int32_t rank = 0, courts = 0;
    for (const CaptainsBook::Nation& each : book.nations) rank = std::max(rank, each.rank), courts += each.rank > 1;
    put(Measure::Rank, rank), put(Measure::Courts, courts);
    put(Measure::Refits, book.fleet.empty() ? 0 : bits(book.fleet.front().upgrades & 0xFF));
    // (The game's log holds the last 999 events: a long life's numbers don't fall when it lets go of the first.)
    if (!own.months.empty())
        for (const Measure m : {Measure::Taken, Measure::Sunk, Measure::Sacked, Measure::Treasures, Measure::Pirates, Measure::Criminals, Measure::Relatives, Measure::Cities,
                                Measure::Suitors, Measure::Promotions})
            put(m, std::max(of(all, m), of(own.last(), m)));
    return all;
}

// ---- Goals of the menu's own. Nothing depends on them.
struct CareerGoal {
    const char* name;
    const char* what;  // in the menu's English
    Measure of;
    int32_t from;
};
inline constexpr std::array<CareerGoal, 30> kCareerGoals = {{
    {"first prize", "Take a ship", Measure::Taken, 1},
    {"ten prizes", "Take 10 ships", Measure::Taken, 10},
    {"fifty prizes", "Take 50 ships", Measure::Taken, 50},
    {"hundred prizes", "Take 100 ships", Measure::Taken, 100},
    {"ten sunk", "Sink 10 ships", Measure::Sunk, 10},
    {"ten kinds", "Take ships of 10 kinds", Measure::Kinds, 10},
    {"twenty kinds", "Take ships of 20 kinds", Measure::Kinds, 20},
    {"six ships", "Sail with 6 ships", Measure::Ships, 6},
    {"large crew", "Lead 300 men", Measure::Crew, 300},
    {"first town", "Sack a town", Measure::Sacked, 1},
    {"ten towns", "Sack 10 towns", Measure::Sacked, 10},
    {"ten ports", "Visit 10 ports", Measure::Ports, 10},
    {"thirty ports", "Visit 30 ports", Measure::Ports, 30},
    {"thousand leagues", "Sail 5,000 leagues", Measure::Leagues, 5000},
    {"far sailor", "Sail 25,000 leagues", Measure::Leagues, 25000},
    {"ten thousand", "Be worth 10,000 gold", Measure::Wealth, 10000},
    {"fifty thousand", "Be worth 50,000 gold", Measure::Wealth, 50000},
    {"hundred thousand", "Be worth 100,000 gold", Measure::Wealth, 100000},
    {"landed", "Own 1,000 acres of land", Measure::Land, 1000},
    {"first promotion", "Be promoted by a nation", Measure::Promotions, 1},
    {"high rank", "Reach the seventh rank of a nation", Measure::Rank, 7},
    {"four courts", "Hold a rank of all four nations", Measure::Courts, 4},
    {"first treasure", "Dig up a treasure", Measure::Treasures, 1},
    {"great pirate", "Beat one of the great pirates", Measure::Pirates, 1},
    {"all pirates", "Beat all nine great pirates", Measure::Pirates, 9},
    {"criminals", "Catch 5 wanted criminals", Measure::Criminals, 5},
    {"relatives", "Free all four relatives", Measure::Relatives, 4},
    {"lost cities", "Find all four lost cities", Measure::Cities, 4},
    {"specialists", "Have all eight specialists aboard", Measure::Specialists, 8},
    {"refits", "Fit everything to your ship", Measure::Refits, 8},
}};
// Those reached only now, and noted.
inline std::vector<const CareerGoal*> reach_goals(Career& career, int32_t time, const Counted& now) {
    std::vector<const CareerGoal*> fresh;
    for (const CareerGoal& g : kCareerGoals)
        if (of(now, g.of) >= g.from && std::ranges::find(career.goals, g.name, &Career::Goal::name) == career.goals.end())
            career.goals.push_back({g.name, time}), fresh.push_back(&g);
    return fresh;
}

// ---- Records over all careers: the most of each, and whose it is.
inline constexpr std::array<std::pair<Measure, const char*>, 10> kRecords = {{
    {Measure::Wealth, "Wealth"}, {Measure::Taken, "Ships taken"}, {Measure::Sunk, "Ships sunk"}, {Measure::Sacked, "Towns sacked"}, {Measure::Treasures, "Treasures dug up"},
    {Measure::Pirates, "Great pirates beaten"}, {Measure::Ports, "Ports visited"}, {Measure::Leagues, "Leagues sailed"}, {Measure::Crew, "Hands"}, {Measure::Land, "Acres of land"},
}};
struct Best {
    int32_t value = 0;
    const Career* career = nullptr;
    int32_t time = 0;  // when it was reached
};
inline Best best_of(const std::vector<Career>& all, Measure m, const Career* but = nullptr) {
    Best best;
    for (const Career& c : all)
        for (const Career::Month& month : c.months)
            if (&c != but && of(month.counted, m) > best.value) best = {of(month.counted, m), &c, month.time};
    return best;
}

// ---- The file: a line for each, its kind first, tabs between.
inline std::string career_text(const Career& c) {
    std::string out = "pirates career 1\ncaptain\t" + c.captain + "\nyear\t" + std::to_string(c.first_year) + "\nlevel\t" + std::to_string(c.level) + "\nkinds\t" + std::to_string(c.kinds) +
                      "\nseconds\t" + std::to_string(c.seconds) + "\nleagues\t" + std::to_string(c.leagues) + "\n";
    const auto number = [&](int32_t v) { out += '\t', out += std::to_string(v); };
    for (const Career::Month& m : c.months) {
        out += "month", number(m.time);
        for (const int32_t v : m.counted) number(v);
        out += '\n';
    }
    for (const Career::Place& p : c.track) out += "at", number(p.time), number(p.x), number(p.y), out += '\n';
    for (const Career::Event& e : c.events) out += "event", number(e.time), number(e.type), number(e.x), number(e.y), out += '\t', out += e.text, out += '\n';
    for (const Career::Goal& g : c.goals) out += "goal", number(g.time), out += '\t', out += g.name, out += '\n';
    return out;
}
// What a damaged line says is left out.
inline bool read_career(std::string_view text, Career& c) {
    if (!text.starts_with("pirates career 1")) return false;
    c = {};
    while (!text.empty()) {
        const size_t end = std::min(text.find('\n'), text.size());
        std::string_view line = text.substr(0, end);
        text.remove_prefix(std::min(end + 1, text.size()));
        if (line.ends_with('\r')) line.remove_suffix(1);
        const auto next = [&] {
            const size_t tab = std::min(line.find('\t'), line.size());
            const std::string_view part = line.substr(0, tab);
            line.remove_prefix(std::min(tab + 1, line.size()));
            return part;
        };
        bool good = true;
        const auto number = [&](auto* to) {
            const std::string_view part = next();
            good = good && !part.empty() && std::from_chars(part.data(), part.data() + part.size(), *to).ptr == part.data() + part.size();
        };
        const std::string_view kind = next();
        if (kind == "captain") c.captain = line;
        else if (kind == "year") number(&c.first_year);
        else if (kind == "level") number(&c.level);
        else if (kind == "kinds") number(&c.kinds);
        else if (kind == "seconds") number(&c.seconds);
        else if (kind == "leagues") number(&c.leagues);
        else if (kind == "month") {
            Career::Month m;
            number(&m.time);
            for (int32_t& v : m.counted)
                if (!line.empty()) number(&v);
            if (good) c.months.push_back(m);
        } else if (kind == "at") {
            Career::Place p;
            number(&p.time), number(&p.x), number(&p.y);
            if (good) c.track.push_back(p);
        } else if (kind == "event") {
            Career::Event e;
            number(&e.time), number(&e.type), number(&e.x), number(&e.y), e.text = line;
            if (good) c.events.push_back(std::move(e));
        } else if (kind == "goal") {
            Career::Goal g;
            number(&g.time), g.name = line;
            if (good) c.goals.push_back(std::move(g));
        }
    }
    return !c.captain.empty();
}

// The game's date of a moment of a career: its month and year (0 to 11, and 1660 and on).
struct GameDate {
    int32_t month = 0, year = 0;
};
constexpr GameDate game_date(const Career& c, int32_t time) { return {time / kGameMonth % 12, c.first_year + time / kGameMonth / 12}; }

}  // namespace qilin::ui
