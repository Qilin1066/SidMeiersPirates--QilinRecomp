#include "earlier_saves.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <optional>
#include <string_view>
#include <system_error>

#include "file_store.hpp"
#include "log.hpp"
#include "path.hpp"
#include "saves.hpp"

namespace qilin::platform {
namespace fs = std::filesystem;
namespace {

constexpr const char* kAskedFile = "restore-save.txt";
constexpr int kKept = 8;            // the history's copies of a file
constexpr int64_t kOneSaving = 30;  // seconds: changes this close together are one saving of the game's

fs::path history_root(const fs::path& data) { return data / "save-history"; }

int64_t seconds_of(fs::file_time_type t) {
    using namespace std::chrono;
    // The same file must give the same second at every call: the player's choice is found again by it at the next
    // start. (By its distance from now, each clock rounded on its own, it was one second or the next, and a copy a
    // second older than the choice was passed over.) So the distance between the two clocks' beginnings is taken
    // once, to the minute, which it is whole in on every library (clock_cast isn't in every one).
    static const minutes between =
        round<minutes>(system_clock::now().time_since_epoch() -
                       duration_cast<system_clock::duration>(fs::file_time_type::clock::now().time_since_epoch()));
    return floor<seconds>(t.time_since_epoch()).count() + seconds(between).count();
}

struct Copy {
    fs::path file;
    int64_t at = 0;
};
// A file's copies, oldest first: by their numbers, which are the order they were made in whatever the clock did.
// Where it was set back, a copy from before is dated later than one made after it: it counts as made one saving
// earlier than that. (Sorted by their dates, the newest copy stood among the old ones, and an older one was given
// back for it.)
std::vector<Copy> copies_of(const fs::path& folder) {
    std::vector<Copy> found;
    for (int n = kKept; n >= 1; --n) {
        std::error_code ec;
        const fs::path file = folder / (std::to_string(n) + ".bin");
        const auto t = fs::last_write_time(file, ec);
        if (!ec) found.push_back({file, seconds_of(t)});
    }
    for (size_t k = found.size(); k-- > 1;)
        if (found[k - 1].at > found[k].at) found[k - 1].at = found[k].at - kOneSaving - 1;
    return found;
}

// The copy that holds the file as it was until `before`: the oldest made then
// or after. Null: it hasn't changed since. *lost: there may have been an older
// one, which the history no longer has.
const Copy* copy_at(const std::vector<Copy>& copies, int64_t before, bool* lost) {
    const auto at = std::ranges::find_if(copies, [&](const Copy& c) { return c.at >= before; });
    if (at == copies.end()) return nullptr;
    if (at == copies.begin() && copies.size() == size_t(kKept) && at->at > before + kOneSaving) *lost = true;
    return &*at;
}

std::string local_time(int64_t seconds) {
    const std::time_t t = std::time_t(seconds);
    std::tm at{};
#if defined(_WIN32)
    if (localtime_s(&at, &t) != 0) return {};
#else
    if (!localtime_r(&t, &at)) return {};
#endif
    char text[32];
    return std::strftime(text, sizeof text, "%Y-%m-%d %H:%M", &at) ? text : "";
}

// One of the game's saves under documents, and nothing above or beside them.
bool save_file(const std::string& file) {
    const fs::path p = native_path(file);
    if (p.empty() || p.is_absolute() || p.has_root_path() || *p.begin() != fs::path("My Games") ||
        !saves::is_save(utf8_path(p.filename())))
        return false;
    return std::ranges::none_of(p, [](const fs::path& part) { return part == ".." || part == "." || part.empty(); });
}

}  // namespace

std::vector<EarlierSave> earlier_saves(const fs::path& folder_of_data) {
    std::vector<EarlierSave> found;
    std::error_code ec;
    const fs::path whole = fs::absolute(folder_of_data, ec),
                   data = ec ? folder_of_data : long_folder(whole);  // (the history's names pass 260 characters)
    ec.clear();
    const fs::path root = history_root(data);
    for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        std::error_code entry;
        if (!it->is_directory(entry) || !saves::is_save(utf8_path(it->path().filename()))) continue;
        it.disable_recursion_pending();
        std::string file = utf8_path(it->path().lexically_relative(root));
        std::ranges::replace(file, '\\', '/');
        if (!save_file(file)) continue;
        const std::vector<Copy> copies = copies_of(it->path());
        const std::string name = utf8_path(it->path().stem());
        std::vector<EarlierSave> here;
        // (From the saving's first change on: counted from the change before, savings a few seconds apart ran
        // together into one, however many, and only the state before the first of them was offered.)
        std::optional<int64_t> first;
        for (const Copy& c : copies) {
            if (first && c.at - *first <= kOneSaving) continue;
            first = c.at;
            here.push_back({file, name, c.at, local_time(c.at)});
            if (std::FILE* const f = open_file(c.file, "rb")) {
                std::string start(512, '\0');
                start.resize(std::fread(start.data(), 1, start.size(), f));
                std::fclose(f);
                const saves::Title title = saves::title(start);
                here.back().where = title.place + (title.place.empty() || title.date.empty() ? "" : ", ") + title.date;
            }
        }
        found.insert(found.end(), here.rbegin(), here.rend());
    }
    return found;
}

std::optional<std::pair<fs::path, std::string>> earlier_file(const fs::path& data, const EarlierSave& at,
                                                             std::string* why) {
    if (!save_file(at.file)) {
        *why = "it isn't one of the game's saves";
        return std::nullopt;
    }
    const fs::path file = native_path(at.file);
    const std::vector<Copy> copies = copies_of(history_root(data) / file);
    bool lost = false;
    const Copy* const copy = copy_at(copies, at.before, &lost);
    if (lost || !copy) {
        *why = lost ? "that state isn't kept any more" : "it hasn't changed since";
        return std::nullopt;
    }
    std::string bytes;
    if (!read_file(copy->file, bytes)) {
        *why = "its copy can't be read";
        return std::nullopt;
    }
    return std::pair(file, std::move(bytes));
}

bool put_earlier_back(const fs::path& data) {
    const auto asked = restore_asked(data);
    if (!asked) return false;
    std::string why;
    const auto earlier = earlier_file(data, *asked, &why);
    cancel_restore(data);  // (once: a copy that can't be put back isn't tried at every start)
    bool done = false;
    if (earlier) {
        const fs::path to = data / "documents" / earlier->first;
        std::error_code ec;
        fs::create_directories(to.parent_path(), ec);
        why = "it can't be written";
        done = saves::keep_history(data, to) && atomic_write(to, earlier->second);
    }
    if (done)
        log_out("qilin_run: the save %s is back as it was until %s\n", asked->file.c_str(), asked->when.c_str());
    else
        log_error("qilin_run: the earlier save asked for wasn't put back: %s\n", why.c_str());
    return done;
}

bool ask_restore(const fs::path& data, const EarlierSave& at) {
    return atomic_write(data / kAskedFile, std::to_string(at.before) + " " + at.file + "\n");
}

void cancel_restore(const fs::path& data) {
    std::error_code ec;
    fs::remove(data / kAskedFile, ec);
}

std::optional<EarlierSave> restore_asked(const fs::path& data) {
    std::string text;
    std::error_code ec;
    if (!fs::exists(data / kAskedFile, ec) || !read_file(data / kAskedFile, text)) return std::nullopt;
    long long before = 0;
    int read = 0;
    if (std::sscanf(text.c_str(), "%lld %n", &before, &read) != 1 || read <= 0) return std::nullopt;
    EarlierSave at;
    at.before = before;
    at.file = text.substr(size_t(read));
    while (!at.file.empty() && (at.file.back() == '\n' || at.file.back() == '\r')) at.file.pop_back();
    if (!save_file(at.file)) return std::nullopt;
    at.when = local_time(before);
    return at;
}

}  // namespace qilin::platform
