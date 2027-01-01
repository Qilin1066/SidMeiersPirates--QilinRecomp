#include "chronicle.hpp"

#include <map>
#include <optional>
#include <system_error>
#include <utility>

#include "captains_book.hpp"
#include "file_store.hpp"
#include "file_worker.hpp"
#include "game_addresses.hpp"
#include "log.hpp"
#include "menu_text.hpp"
#include "path.hpp"
#include "picture_words.hpp"
#include "saves.hpp"
#include "sched.hpp"
#include "winhost.hpp"

namespace qilin::host::chronicle {
namespace {

namespace at = game::at;
namespace fs = std::filesystem;
using ui::Career;

fs::path g_folder;
platform::Settings::Pictures g_said;
std::optional<Career> g_career;
std::map<ui::Measure, int32_t> g_best;  // of all other careers
std::string g_moment;
int32_t g_month = -1, g_deeds = -1;
uint32_t g_ms = 0, g_left_ms = 0;

int32_t whole(const rt::Context& c, uint32_t a) { return int32_t(ld32(c, a)); }
fs::path file_of(const std::string& name, const char* ending = ".txt") { return g_folder / native_path(name + ending); }

bool load(const fs::path& file, Career& career) {
    std::string text;
    return platform::read_file(file, text) && ui::read_career(text, career);
}
void keep(const Career& career, const char* ending = ".txt") {
    platform::file_writes().post([file = file_of(career.file, ending), text = ui::career_text(career)]() -> std::string {
        std::error_code ec;
        fs::create_directories(file.parent_path(), ec);
        if (!platform::atomic_write(file, text)) log_error("qilin_run: %s can't be written\n", utf8_path(file).c_str());
        return {};
    });
}

// A later state of the same career, put aside as an earlier save was loaded: taken up again where its own is.
bool same_way(const Career& known, int32_t time, const ui::Counted& counted) {
    const ui::Counted* const then = known.at(time);
    using enum ui::Measure;
    return then && known.now() >= time && std::ranges::all_of(std::array{Taken, Sunk, Sacked, Promotions, Treasures, Ports}, [&](ui::Measure m) { return of(*then, m) == of(counted, m); });
}

void look_at_others() {
    g_best.clear();
    std::error_code ec;
    for (fs::directory_iterator it(g_folder, ec), end; !ec && it != end; it.increment(ec)) {
        Career other;
        if (it->path().extension() != ".txt" || utf8_path(it->path().stem()) == g_career->file || !load(it->path(), other)) continue;
        for (const auto& [measure, name] : ui::kRecords)
            for (const Career::Month& m : other.months) g_best[measure] = std::max(g_best[measure], of(m.counted, measure));
    }
}

void open(rt::Context& c, const std::string& captain, int32_t year, int32_t time) {
    if (g_career) keep(*g_career);
    (void)platform::file_writes().wait(std::chrono::seconds(5));  // (what was kept a moment ago is read here)
    const std::string name = ui::for_a_name(captain) + " " + std::to_string(year);
    Career career;
    if (load(file_of(name), career) && ui::begins_anew(career, time)) {
        // The same captain once more: the earlier life keeps its place under another name.
        std::error_code ec;
        for (int n = 2; n < 1000; ++n) {
            const fs::path other = file_of(name + " (" + std::to_string(n) + ")");
            if (fs::exists(other, ec)) continue;
            fs::rename(file_of(name), other, ec);
            break;
        }
        career = {};
    }
    career.captain = captain, career.first_year = year, career.file = name, career.level = whole(c, at::kDifficulty);
    g_career = std::move(career), g_month = g_deeds = -1, g_ms = 0;
    look_at_others();
}

// A month is over, or something was done.
void count(rt::Context& c, int32_t time) {
    Career& career = *g_career;
    const bool fresh = career.months.empty();
    career.kinds |= book::kinds_taken(c);
    const ui::CaptainsBook book = book::read(c, false);
    if (!book.under_way) return;
    for (Career::Event& e : book::great_events(c, career.events)) {
        if (!fresh && time - e.time < int32_t(at::kMonth)) g_moment = e.text;
        career.events.push_back(std::move(e));
    }
    const ui::Counted counted = ui::counted(book, career);
    if (!fresh)
        for (const auto& [measure, name] : ui::kRecords) {
            const int32_t best = g_best[measure], now = of(counted, measure);
            if (best <= 0 || now <= best) continue;
            g_best.erase(measure);  // (told once)
            if (g_said.tell_records) platform::saves::tell(text::filled("A record of all your careers: {0}, {1}", {text::say(name), std::to_string(now)}));
        }
    career.count(time, counted);
    // (A career that is first seen in its tenth year has reached much long ago.)
    for (const ui::CareerGoal* const goal : ui::reach_goals(career, time, counted))
        if (!fresh && g_said.tell_goals) platform::saves::tell(text::filled("Goal reached: {0}", {text::say(goal->what)}));
    keep(career);
}

}  // namespace

void set_data_dir(const fs::path& folder) { g_folder = folder / "careers"; }
void choose(const platform::Settings::Pictures& s) { g_said = s; }
std::string take_moment() { return std::exchange(g_moment, {}); }

void picture(rt::Context& c) {
    if (g_folder.empty() || !sched::on_main_thread()) return;
    // (The main menu is over a career that was left, or none.)
    if (!book::career(c)) return;
    const int32_t time = whole(c, at::kCareerTime), year = whole(c, at::kFirstYear);
    const std::string captain = book::captain(c);
    if (captain.empty()) return;
    if (!g_career || g_career->captain != captain || g_career->first_year != year) open(c, captain, year, time);
    Career& career = *g_career;
    const uint32_t ms = win::tick_count(), passed = ms - std::exchange(g_ms, ms);
    if (passed < 1000 && (g_left_ms += passed) >= 1000) career.seconds += g_left_ms / 1000, g_left_ms %= 1000;
    const int32_t known = career.now(), month = time / int32_t(at::kMonth);
    if (time < known || (g_month >= 0 && month > g_month + 1)) {  // an earlier save was loaded, or a later one
        Career aside;
        const ui::Counted counted = ui::counted(book::read(c, false), {});
        if (time < known && known - time > int32_t(at::kMonth)) keep(career, ".later");
        if (time < known) career.go_back(time), g_deeds = -1;
        else if (load(file_of(career.file, ".later"), aside) && same_way(aside, time, counted)) {
            aside.go_back(time);
            aside.file = career.file, aside.seconds = career.seconds, career = std::move(aside);
        }
    }
    constexpr int32_t kUnit = int32_t(at::kMapUnit);
    career.sail({time, whole(c, at::kShipX) / kUnit, whole(c, at::kShipY) / kUnit});
    const int32_t deeds = whole(c, at::kDeedCount);
    const bool done = std::exchange(g_deeds, deeds) != deeds, later = std::exchange(g_month, month) != month;
    if (done || later) count(c, time);
}

const Career* now() { return g_career ? &*g_career : nullptr; }

void finish() {
    if (g_career) keep(*g_career);
}

}  // namespace qilin::host::chronicle
