#include "save_shelf.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <string_view>
#include <system_error>

#include "file_store.hpp"
#include "file_worker.hpp"
#include "path.hpp"
#include "saves.hpp"

namespace qilin::platform::saves {
namespace fs = std::filesystem;
namespace {

constexpr const char* kNotesFile = "save-notes.txt";
constexpr const char* kBin = "save-bin";
std::mutex g_file;

std::string one_line(std::string_view text) {
    std::string out;
    for (const char ch : text) {
        if (ch == '\n') out += "\\n";
        else if (ch == '\\') out += "\\\\";
        else if (ch == '\t') out += ' ';
        else if (ch != '\r') out += ch;
    }
    return out;
}
std::string lines_again(std::string_view text) {
    std::string out;
    for (size_t k = 0; k < text.size(); ++k) {
        if (text[k] != '\\' || k + 1 == text.size()) out += text[k];
        else out += text[++k] == 'n' ? '\n' : text[k];
    }
    return out;
}

Notes read_notes(const fs::path& data) {
    Notes out;
    std::string text;
    if (!read_file_waiting(data / kNotesFile, text)) return out;
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find('\n', at), text.size());
        const std::string_view line = std::string_view(text).substr(at, end - at);
        at = end + 1;
        const size_t first = line.find('\t'), second = first == std::string_view::npos ? first : line.find('\t', first + 1);
        if (second == std::string_view::npos) continue;
        Note& note = out[std::string(line.substr(0, first))];
        const std::string_view kind = line.substr(first + 1, second - first - 1);
        std::string value = lines_again(line.substr(second + 1));
        if (kind == "name") note.title = std::move(value);
        else if (kind == "note") note.text = std::move(value);
        else if (kind == "mod") note.mods.push_back(std::move(value));
    }
    return out;
}
bool write_notes(const fs::path& data, const Notes& notes) {
    // (Notes that are there but couldn't be read aren't written over.)
    std::string before;
    std::error_code ec;
    if (fs::file_size(data / kNotesFile, ec) && !ec && !read_file(data / kNotesFile, before)) return false;
    std::string text;
    for (const auto& [save, note] : notes) {
        const auto put = [&](const char* kind, const std::string& value) {
            if (!value.empty()) text += save + "\t" + kind + "\t" + one_line(value) + "\n";
        };
        put("name", note.title), put("note", note.text);
        for (const std::string& mod : note.mods) put("mod", mod);
    }
    return atomic_write(data / kNotesFile, text);
}

fs::path file_of(const fs::path& data, const std::string& save) { return long_folder(game_folder(data)) / native_path(save + std::string(kSaveEnding)); }
// The note of a save that has another name now; "": none is kept.
const std::string kBinned = "save-bin/";
void move_note(const fs::path& data, const std::string& from, const std::string& to) {
    const std::lock_guard lock(g_file);
    Notes all = read_notes(data);
    auto note = all.extract(from);
    if (note.empty()) return;
    if (!to.empty()) all.insert_or_assign(to, std::move(note.mapped()));
    (void)write_notes(data, all);
}
std::string free_name(const fs::path& data, const std::string& save) {
    std::error_code ec;
    std::string name = save;
    for (int n = 2; fs::exists(existing_any_case(file_of(data, name)), ec); ++n) name = save + " (" + std::to_string(n) + ")";
    return name;
}
}  // namespace

Notes notes_of(const fs::path& data) {
    const std::lock_guard lock(g_file);
    return read_notes(data);
}
bool keep_note(const fs::path& data, const std::string& save, const std::string& title, const std::string& text) {
    const std::lock_guard lock(g_file);
    Notes all = read_notes(data);
    Note& note = all[save];
    if (note.title == title && note.text == text) return true;
    note.title = title, note.text = text;
    return write_notes(data, all);
}
void made_with(const fs::path& data, const std::string& save, const std::vector<std::string>& mods) {
    const std::lock_guard lock(g_file);
    Notes all = read_notes(data);
    const auto it = all.find(save);
    if (it == all.end() ? mods.empty() : it->second.mods == mods) return;
    all[save].mods = mods;
    (void)write_notes(data, all);
}

std::optional<std::string> copy_save(const fs::path& data, const std::string& save) {
    (void)file_writes().wait();  // (one still being put in its place)
    const std::string name = free_name(data, save);
    const fs::path to = file_of(data, name);
    std::error_code ec;
    if (!atomic_copy(file_of(data, save), to)) return std::nullopt;
    fs::last_write_time(to, fs::last_write_time(file_of(data, save), ec), ec);
    const std::lock_guard lock(g_file);
    Notes all = read_notes(data);
    if (const auto it = all.find(save); it != all.end()) {
        const Note same = it->second;
        all[name] = same;
        (void)write_notes(data, all);
    }
    return name;
}

// "20270101-201500 <name>.pirates_savegame"
bool bin_save(const fs::path& data, const std::string& save) {
    (void)file_writes().wait();
    const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm at{};
#if defined(_WIN32)
    localtime_s(&at, &now);
#else
    localtime_r(&now, &at);
#endif
    char stamp[32] = "";
    (void)std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S ", &at);
    const fs::path bin = long_folder(data) / kBin;
    std::error_code ec;
    fs::create_directories(bin, ec);
    fs::rename(file_of(data, save), bin / native_path(stamp + save + std::string(kSaveEnding)), ec);
    if (ec) return false;
    move_note(data, save, kBinned + (stamp + save));  // (the next save of that name is another one)
    return true;
}
std::vector<Binned> binned(const fs::path& data) {
    std::vector<Binned> out;
    std::error_code ec;
    for (fs::directory_iterator it(long_folder(data) / kBin, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = utf8_path(it->path().filename());
        if (!is_save(name) || name.size() < 17 + kSaveEnding.size() || name[8] != '-' || name[15] != ' ') continue;
        const auto part = [&](size_t from, size_t n) { return name.substr(from, n); };
        out.push_back({it->path(), name.substr(16, name.size() - 16 - kSaveEnding.size()),
                       part(0, 4) + "-" + part(4, 2) + "-" + part(6, 2) + " " + part(9, 2) + ":" + part(11, 2)});
    }
    std::ranges::sort(out, [](const Binned& a, const Binned& b) { return a.file.filename().native() > b.file.filename().native(); });
    return out;
}
std::optional<std::string> unbin(const fs::path& data, const Binned& which) {
    (void)file_writes().wait();
    const std::string name = free_name(data, which.name);
    std::error_code ec;
    fs::rename(which.file, file_of(data, name), ec);
    if (ec) return std::nullopt;
    move_note(data, kBinned + utf8_path(which.file.stem()), name);
    return name;
}
bool empty_bin(const fs::path& data) {
    std::error_code ec;
    for (const Binned& each : binned(data)) {
        std::error_code one;
        fs::remove(each.file, one);
        if (one) ec = one;
        else move_note(data, kBinned + utf8_path(each.file.stem()), "");
    }
    return !ec;
}

}  // namespace qilin::platform::saves
