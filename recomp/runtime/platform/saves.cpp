// The game's saves as a whole (see saves.hpp).
#include "saves.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

#include "file_store.hpp"
#include "file_time.hpp"
#include "log.hpp"
#include "path.hpp"

namespace qilin::platform::saves {
namespace fs = std::filesystem;
namespace {

constexpr std::string_view kPrefix = "pirates-saves-", kZip = ".zip";
constexpr int kHistory = 5;
constexpr uint64_t kMost = uint64_t(256) << 20;  // all the saves together: far past what a player has

char lower(char ch) { return ch >= 'A' && ch <= 'Z' ? char(ch - 'A' + 'a') : ch; }
std::string lower(std::string_view s) {
    std::string out(s);
    for (char& ch : out) ch = lower(ch);
    return out;
}

void say(std::string* error, std::string why) {
    if (error) *error = std::move(why);
}

// ---- times
int64_t unix_time(const fs::path& p) {
    std::error_code ec;
    const auto t = fs::last_write_time(p, ec);
    if (ec) return 0;
    return std::chrono::floor<std::chrono::seconds>(qilin::unix_time(t)).count();
}
void set_unix_time(const fs::path& p, int64_t time) {
    if (time <= 0) return;
    std::error_code ec;
    const std::chrono::microseconds began = qilin::unix_time(fs::file_time_type{});  // (the file clock's beginning)
    fs::last_write_time(p,
                        fs::file_time_type(std::chrono::duration_cast<fs::file_time_type::duration>(
                            std::chrono::seconds(time) - began)),
                        ec);
}
std::tm local(int64_t time) {
    std::tm out{};
    const std::time_t t = std::time_t(time);
#if defined(_WIN32)
    localtime_s(&out, &t);
#else
    localtime_r(&t, &out);
#endif
    return out;
}

// ---- names
bool is_utf8(std::string_view text) {
    for (size_t at = 0; at < text.size();) {
        const uint8_t lead = uint8_t(text[at]);
        const size_t more = lead < 0x80                   ? 0
                            : lead >= 0xC2 && lead < 0xE0 ? 1
                            : lead >= 0xE0 && lead < 0xF0 ? 2
                            : lead >= 0xF0 && lead < 0xF5 ? 3
                                                          : 9;
        if (more >= text.size() - at) return false;
        uint32_t c = more ? lead & (0x3Fu >> more) : lead;
        for (size_t k = 1; k <= more; ++k) {
            if ((uint8_t(text[at + k]) & 0xC0) != 0x80) return false;
            c = c << 6 | (uint8_t(text[at + k]) & 0x3Fu);
        }
        if ((more == 2 && c < 0x800) || (more == 3 && (c < 0x10000 || c > 0x10FFFF)) || (c >= 0xD800 && c < 0xE000))
            return false;
        at += more + 1;
    }
    return true;
}
// A path in an archive as the game's own, or "" for anything else: "<save>.pirates_savegame" without the folders
// above it, or "Custom/..." (the player's flags and faces); not a name that would leave the folder, or that a host
// reads as something else than one name (a drive, a stream, a device).
std::string own_name(std::string_view name) {
    if (!is_utf8(name)) return {};  // (a path made of it throws)
    std::vector<std::string> parts;
    for (size_t at = 0; at <= name.size();) {
        const size_t end = std::min(name.find_first_of("/\\", at), name.size());
        parts.emplace_back(name.substr(at, end - at));
        at = end + 1;
    }
    size_t first = parts.size();
    if (is_save(parts.back())) {
        first = parts.size() - 1;
    } else {
        for (size_t k = 0; k + 1 < parts.size() && first == parts.size(); ++k)
            if (lower(parts[k]) == "custom") first = k;
    }
    if (first == parts.size()) return {};
    std::string out;
    for (size_t k = first; k < parts.size(); ++k) {
        const std::string& part = parts[k];
        if (part.empty() || part.size() > 200 || part.find_first_not_of('.') == std::string::npos ||
            part.back() == '.' || part.back() == ' ')
            return {};
        for (const char ch : part)
            if (uint8_t(ch) < 0x20 || std::string_view("<>:\"|?*").contains(ch)) return {};
        const std::string stem = lower(std::string_view(part).substr(0, part.find('.')));
        if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul") return {};
        if (stem.size() == 4 && (stem.starts_with("com") || stem.starts_with("lpt")) && stem[3] >= '0' &&
            stem[3] <= '9')
            return {};
        out += (out.empty() ? "" : "/") + part;
    }
    return out;
}

// The file `name` under `folder`, each folder and the file itself by the
// name it has there, whatever its case.
fs::path place(const fs::path& folder, std::string_view name) {
    fs::path p = folder;
    for (size_t at = 0; at <= name.size();) {
        const size_t end = std::min(name.find('/', at), name.size());
        p = existing_any_case(p / native_path(name.substr(at, end - at)));
        at = end + 1;
    }
    return p;
}

// ---- the archive
uint32_t crc32(std::string_view bytes) {
    static constexpr auto table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t k = 0; k < 256; ++k) {
            uint32_t c = k;
            for (int bit = 0; bit < 8; ++bit) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[k] = c;
        }
        return t;
    }();
    uint32_t c = 0xFFFFFFFFu;
    for (const char ch : bytes) c = table[(c ^ uint8_t(ch)) & 0xFF] ^ (c >> 8);
    return ~c;
}
void put16(std::string& out, uint32_t v) { out += char(v & 0xFF), out += char(v >> 8 & 0xFF); }
void put32(std::string& out, uint32_t v) { put16(out, v & 0xFFFF), put16(out, v >> 16); }
uint32_t get16(std::string_view in, size_t at) {
    return uint32_t(uint8_t(in[at])) | uint32_t(uint8_t(in[at + 1])) << 8;
}
uint32_t get32(std::string_view in, size_t at) { return get16(in, at) | get16(in, at + 2) << 16; }

uint32_t dos_time(int64_t time) {
    const std::tm t = local(time);
    if (time <= 0 || t.tm_year < 80 || t.tm_year > 207) return 0x00210000;  // 1980-01-01
    return uint32_t(t.tm_year - 80) << 25 | uint32_t(t.tm_mon + 1) << 21 | uint32_t(t.tm_mday) << 16 |
           uint32_t(t.tm_hour) << 11 | uint32_t(t.tm_min) << 5 | uint32_t(t.tm_sec / 2);
}
int64_t from_dos_time(uint32_t v) {
    std::tm t{};
    t.tm_year = int(v >> 25) + 80, t.tm_mon = int(v >> 21 & 15) - 1, t.tm_mday = int(v >> 16 & 31);
    t.tm_hour = int(v >> 11 & 31), t.tm_min = int(v >> 5 & 63), t.tm_sec = int(v & 31) * 2;
    t.tm_isdst = -1;
    return std::max<int64_t>(0, int64_t(std::mktime(&t)));
}

bool same(const std::vector<File>& a, const std::vector<File>& b) {
    return std::ranges::equal(a, b,
                              [](const File& x, const File& y) { return x.name == y.name && x.bytes == y.bytes; });
}
void sort(std::vector<File>& files) { std::ranges::sort(files, {}, &File::name); }

// (Windows: the files of the saves and the backups pass its 260 characters in a
// long data folder. For the system alone: what is shown and kept in a file is
// the path as it was given.)
fs::path long_form(const fs::path& folder) {
    std::error_code ec;
    const fs::path whole = fs::absolute(folder, ec);
    return ec ? folder : long_folder(whole);
}
bool unfinished(std::string_view name) {
    return name.starts_with(".qilin.tmp.write.");
}  // file_store.cpp's temporaries
}  // namespace

bool is_save(std::string_view name) {
    const std::string l = lower(name);
    return l.size() > kSaveEnding.size() && l.ends_with(kSaveEnding);
}
std::string damage(std::string_view start, uint64_t size) {
    // The length of the line the list shows, the line (name|(difficulty)|place|date), and the world: a little over a
    // megabyte, whoever's it is.
    constexpr uint64_t kWorld = 1'000'000;
    constexpr uint32_t kLongestLine = 400;
    uint32_t line = 0;
    for (size_t k = 0; k < 4 && k < start.size(); ++k) line |= uint32_t(uint8_t(start[k])) << 8 * k;
    if (start.size() < 4 || line == 0 || line > kLongestLine || start.size() - 4 < std::min<uint64_t>(line, size - 4) ||
        std::ranges::count(start.substr(4, line), '|') < 3)
        return "it isn't a saved game";
    return size < line + kWorld ? "a part of it is missing" : "";
}
Title title(std::string_view start) {
    if (start.size() < 4 || !damage(start, uint64_t(1) << 40).empty()) return {};
    uint32_t line = 0;
    for (size_t k = 0; k < 4; ++k) line |= uint32_t(uint8_t(start[k])) << 8 * k;
    std::string_view rest = start.substr(4, line);
    std::array<std::string, 4> part;  // captain, (difficulty), place, date
    for (size_t k = 0; k < part.size(); ++k) {
        const size_t cut = k + 1 < part.size() ? rest.find('|') : std::string_view::npos;
        for (const char each : rest.substr(0, cut)) {
            // (Code page 1252, whose letters are Latin-1's.)
            const uint8_t c = uint8_t(each);
            if (c >= 0xA0) part[k] += char(0xC0 | c >> 6), part[k] += char(0x80 | (c & 0x3F));
            else if (c >= 0x20 && c < 0x80) part[k] += char(c);
        }
        rest = cut == std::string_view::npos ? std::string_view() : rest.substr(cut + 1);
    }
    return {std::move(part[0]), std::move(part[2]), std::move(part[3])};
}
std::vector<Listed> listed(const fs::path& folder) {
    std::vector<Listed> out;
    std::error_code ec;
    for (fs::directory_iterator it(long_form(folder), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string file = utf8_path(it->path().filename());
        std::error_code entry;
        if (!is_save(file) || !it->is_regular_file(entry)) continue;
        Listed one;
        one.name = file.substr(0, file.size() - kSaveEnding.size());
        one.time = unix_time(it->path());
        const std::tm at = local(one.time);
        char when[32];
        if (std::strftime(when, sizeof when, "%Y-%m-%d %H:%M", &at)) one.when = when;
        std::string start(512, '\0');
        std::FILE* const f = open_file(it->path(), "rb");
        start.resize(f ? std::fread(start.data(), 1, start.size(), f) : 0);
        if (f) std::fclose(f);
        const uint64_t size = it->file_size(entry);
        one.damage = !f || entry ? "it can't be read" : damage(start, size);
        one.title = title(start);
        out.push_back(std::move(one));
    }
    std::ranges::sort(out, [](const Listed& a, const Listed& b) { return a.time != b.time ? a.time > b.time : a.name < b.name; });
    return out;
}
fs::path game_folder(const fs::path& data) { return data / "documents" / "My Games" / "Pirates"; }

bool collect(const fs::path& given, std::vector<File>& files, std::string* error) {
    const fs::path folder = long_form(given);
    files.clear();
    uint64_t total = 0;
    const auto failed = [&](const fs::path& at, const std::string& why) {
        say(error, utf8_path(at.filename()) + " can't be read" + (why.empty() ? "" : " (" + why + ")"));
        files.clear();
        return false;
    };
    const auto take = [&](const fs::directory_entry& e) {
        std::error_code entry;
        if (!e.is_regular_file(entry) || unfinished(utf8_path(e.path().filename()))) return true;
        File f;
        f.name = own_name(utf8_path(e.path().lexically_relative(folder)));
        if (f.name.empty()) return true;
        total += e.file_size(entry);
        if (entry || total > kMost) return failed(e.path(), entry ? entry.message() : "the saves' folder is too large");
        if (!read_file_waiting(e.path(), f.bytes)) return failed(e.path(), "");
        f.time = unix_time(e.path());
        files.push_back(std::move(f));
        return true;
    };
    std::error_code ec;
    if (!fs::is_directory(folder, ec)) return true;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
        if (!take(*it)) return false;
    if (ec) return failed(folder, ec.message());
    const fs::path custom = place(folder, "Custom");
    if (fs::is_directory(custom, ec))
        for (fs::recursive_directory_iterator it(custom, ec), end; !ec && it != end; it.increment(ec))
            if (!take(*it)) return false;
    if (ec && ec != std::errc::no_such_file_or_directory) return failed(custom, ec.message());
    sort(files);
    return true;
}

std::vector<Save> list(const std::vector<File>& files) {
    std::vector<Save> out;
    for (const File& f : files)
        if (is_save(f.name))
            out.push_back({f.name.substr(0, f.name.size() - kSaveEnding.size()), f.bytes.size(), f.time});
    return out;
}

std::string pack(const std::vector<File>& files) {
    std::string out, directory;
    for (const File& f : files) {
        const uint32_t at = uint32_t(out.size()), crc = crc32(f.bytes), when = dos_time(f.time),
                       size = uint32_t(f.bytes.size());
        std::string common;
        put16(common, 0x0800);  // the name is UTF-8
        put16(common, 0);       // stored
        put32(common, when);
        put32(common, crc);
        put32(common, size);
        put32(common, size);
        put16(common, uint32_t(f.name.size()));
        put16(common, 0);
        out += "PK\3\4";
        put16(out, 20);
        out += common + f.name + f.bytes;
        directory += "PK\1\2";
        put16(directory, 20);
        put16(directory, 20);
        directory += common;
        put16(directory, 0), put16(directory, 0), put16(directory, 0);
        put32(directory, 0);
        put32(directory, at);
        directory += f.name;
    }
    const uint32_t at = uint32_t(out.size());
    out += directory;
    out += "PK\5\6";
    put32(out, 0);
    put16(out, uint32_t(files.size())), put16(out, uint32_t(files.size()));
    put32(out, uint32_t(directory.size()));
    put32(out, at);
    put16(out, 0);
    return out;
}

std::optional<std::vector<File>> unpack(std::string_view in, std::string* error) {
    const auto fail = [&](const char* why) {
        say(error, why);
        return std::nullopt;
    };
    // The end record, within the last 64 KB (a comment may follow it).
    size_t end = in.size() < 22 ? std::string_view::npos : in.rfind("PK\5\6", in.size() - 22);
    if (end == std::string_view::npos || in.size() - end > 22 + 0xFFFF)
        return fail("it isn't a .zip file, or its end is missing");
    const uint32_t count = get16(in, end + 10);
    size_t at = get32(in, end + 16);
    std::vector<File> files;
    uint64_t total = 0;
    for (uint32_t k = 0; k < count; ++k) {
        if (at > end || end - at < 46 || in.substr(at, 4) != "PK\1\2") return fail("the .zip file is damaged");
        const uint32_t method = get16(in, at + 10), when = get32(in, at + 12), crc = get32(in, at + 16),
                       size = get32(in, at + 24), packed = get32(in, at + 20), name_size = get16(in, at + 28),
                       extra = get16(in, at + 30), comment = get16(in, at + 32), local_at = get32(in, at + 42);
        if (end - at - 46 < name_size) return fail("the .zip file is damaged");
        File f;
        f.name = own_name(in.substr(at + 46, name_size));
        at += size_t(46) + name_size + extra + comment;
        if (f.name.empty()) continue;  // a folder's entry, or not the game's
        if (method != 0)
            return fail(
                "the .zip file is compressed (another program packed it): unpack it, and give the folder instead");
        if (local_at > in.size() || in.size() - local_at < 30 || in.substr(local_at, 4) != "PK\3\4")
            return fail("the .zip file is damaged");
        const size_t body = size_t(local_at) + 30 + get16(in, local_at + 26) + get16(in, local_at + 28);
        if (packed != size || body > in.size() || in.size() - body < size || (total += size) > kMost)
            return fail("the .zip file is damaged");
        f.bytes = in.substr(body, size);
        if (crc32(f.bytes) != crc) return fail("the .zip file is damaged: a file's checksum is wrong");
        f.time = from_dos_time(when);
        files.push_back(std::move(f));
    }
    sort(files);
    if (std::ranges::adjacent_find(files, {}, &File::name) != files.end())
        return fail("the .zip file holds a file twice");
    if (files.empty()) return fail("it holds no saves of this game");
    return files;
}

std::optional<std::vector<File>> open(const fs::path& given, std::string* error) {
    const fs::path source = long_form(given);
    std::error_code ec;
    if (!fs::is_directory(source, ec)) {
        std::string bytes;
        if (!read_file(source, bytes)) {
            say(error, fs::exists(source, ec) ? "it can't be read" : "there's no such file or folder");
            return std::nullopt;
        }
        if (is_save(utf8_path(source.filename()))) {  // one save by itself
            File f;
            f.name = own_name(utf8_path(source.filename()));
            f.bytes = std::move(bytes);
            f.time = unix_time(source);
            if (f.name.empty()) return say(error, "its name can't be a save's"), std::nullopt;
            return std::vector<File>{std::move(f)};
        }
        return unpack(bytes, error);
    }
    for (const fs::path& folder : {source, game_folder(source), source / "My Games" / "Pirates"}) {
        std::vector<File> files;
        if (!collect(folder, files, error)) return std::nullopt;
        if (!list(files).empty()) return files;
    }
    say(error, "it holds no saves of this game (files ending in .pirates_savegame)");
    return std::nullopt;
}

bool restore(const fs::path& given_folder, const std::vector<File>& files, std::string* error) {
    const fs::path folder_of = long_form(given_folder);
    struct Before {
        fs::path path;
        std::optional<std::string> bytes;  // none: it wasn't there
        int64_t time = 0;
    };
    std::vector<Before> done;
    std::vector<fs::path> made;  // folders, the outer ones first
    const auto undo = [&] {
        for (const Before& b : done) {
            std::error_code ec;
            if (!b.bytes)
                fs::remove(b.path, ec);
            else if (atomic_write(b.path, *b.bytes))
                set_unix_time(b.path, b.time);
        }
        // (One with something in it stays.)
        for (auto it = made.rbegin(); it != made.rend(); ++it) {
            std::error_code ec;
            fs::remove(*it, ec);
        }
    };
    for (const File& f : files) {
        Before b;
        b.path = place(folder_of, f.name);
        std::error_code ec;
        const size_t before = made.size();
        for (fs::path folder = b.path.parent_path(); folder.has_relative_path() && !fs::exists(folder, ec);
             folder = folder.parent_path())
            made.push_back(folder);
        std::reverse(made.begin() + std::ptrdiff_t(before), made.end());
        fs::create_directories(b.path.parent_path(), ec);
        if (fs::exists(b.path, ec)) {
            std::string bytes;
            if (!read_file(b.path, bytes)) {
                say(error, f.name + " can't be read, so it isn't replaced");
                undo();
                return false;
            }
            b.time = unix_time(b.path);
            b.bytes = std::move(bytes);
        }
        if (!atomic_write(b.path, f.bytes)) {
            say(error, f.name + " can't be written (a full or read-only disk?)");
            undo();
            return false;
        }
        set_unix_time(b.path, f.time);
        done.push_back(std::move(b));
    }
    return true;
}

fs::path backup_folder(const fs::path& data) { return data / "save-backups"; }

// ---- The history of each save.
fs::path history_of(const fs::path& data, const fs::path& save) {
    const fs::path below = save.lexically_normal().lexically_relative((data / "documents").lexically_normal());
    if (below.empty() || *below.begin() == ".." || *below.begin() == ".") return {};
    return long_form(data) / "save-history" / below;
}
bool keep_history(const fs::path& data, const fs::path& save) {
    std::error_code ec;
    if (!fs::exists(save, ec)) return true;
    const fs::path history = history_of(data, save);
    if (history.empty()) return true;
    if (fs::file_size(save, ec) == 0) return true;  // (nothing to go back to)
    fs::create_directories(history, ec);
    const fs::path next = history / "next.bin";
    if (ec || !atomic_copy(save, next)) return false;
    fs::remove(history / (std::to_string(kHistory) + ".bin"), ec);
    for (int n = kHistory - 1; n >= 1; --n)
        fs::rename(history / (std::to_string(n) + ".bin"), history / (std::to_string(n + 1) + ".bin"), ec);
    fs::rename(next, history / "1.bin", ec);
    return !ec;
}

fs::path being_written(const fs::path& save) {
    fs::path p = save;
    return p += ".saving";
}
bool put_in_place(const fs::path& data, const fs::path& save) {
    const fs::path written = being_written(save);
    if (!keep_history(data, save)) log_error("qilin_run: the save before this one couldn't be kept in save-history\n");
    // (Another program may hold the old one for a moment: a virus scanner, a backup.)
    for (int tries = 0; tries < 20; ++tries) {
        std::error_code ec;
        fs::rename(written, save, ec);
        if (!ec) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (atomic_copy(written, save)) {
        std::error_code ec;
        fs::remove(written, ec);
        return true;
    }
    // Under a name of its own, where the game lists it.
    fs::path beside = save.parent_path() / (save.stem().native() + fs::path(" (new)").native());
    beside += save.extension();
    std::error_code ec;
    fs::rename(written, beside, ec);
    tell("The save " + utf8_path(save.stem()) + " is held by another program" +
         (ec ? ", and the new one couldn't be kept." : ": the new one is " + utf8_path(beside.stem()) + "."));
    return false;
}
size_t remove_unfinished(const fs::path& data) {
    std::vector<fs::path> found;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(long_form(data) / "documents", ec), end; !ec && it != end;
         it.increment(ec)) {
        const std::string name = utf8_path(it->path().filename());
        if (std::error_code entry; !it->is_regular_file(entry)) continue;
        if (unfinished(name) || (name.ends_with(".saving") && is_save(name.substr(0, name.size() - 7))))
            found.push_back(it->path());
    }
    return size_t(std::ranges::count_if(found, [](const fs::path& p) {
        std::error_code gone;
        return fs::remove(p, gone);
    }));
}

// ---- What the player is told while the game runs.
namespace {
std::mutex g_notes_mutex;
std::vector<std::string>& notes() {
    static auto& all = *new std::vector<std::string>;  // (a save may be closed as the process ends)
    return all;
}
}  // namespace
void tell(std::string note) {
    log_error("qilin_run: %s\n", note.c_str());
    const std::lock_guard lock(g_notes_mutex);
    notes().push_back(std::move(note));
}
std::vector<std::string> take_notes() {
    const std::lock_guard lock(g_notes_mutex);
    return std::exchange(notes(), {});
}

// ---- The original game's saves.
std::vector<fs::path> original_folders(const fs::path& documents, const fs::path& game) {
    std::vector<fs::path> out;
    std::vector<std::string> names = {"Sid Meier's Pirates!"};
    if (game.has_filename()) names.push_back(utf8_path(game.filename()));
    for (const std::string& name : names) {
        const fs::path folder = existing_any_case(documents / "My Games" / native_path(name));
        std::vector<File> files;
        if (std::ranges::find(out, folder) == out.end() && collect(folder, files, nullptr) && !list(files).empty())
            out.push_back(folder);
    }
    return out;
}
std::optional<size_t> import_new(const fs::path& from, const fs::path& data, std::string* error) {
    auto files = open(from, error);
    if (!files) return std::nullopt;
    const fs::path to = game_folder(data);
    std::erase_if(*files, [&](const File& f) {
        std::error_code ec;
        return fs::exists(place(long_form(to), f.name), ec);
    });
    if (!restore(to, *files, error)) return std::nullopt;
    return list(*files).size();
}

// Whether back_up made that name itself. "... before the boss.zip" or "... - Copy.zip" is the player's: listed, never deleted.
static bool made_here(const fs::path& file) {
    const std::string name = utf8_path(file.filename());
    const std::string after = name.substr(kPrefix.size() + 15, name.size() - kPrefix.size() - 15 - kZip.size());
    return after.empty() ||
           (after.size() == 3 && after[0] == '_' && after.find_first_not_of("0123456789", 1) == std::string::npos);
}

static int64_t now() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}
static std::string stamp(int64_t time) {  // "20261222-142530", local
    const std::tm t = local(time);
    char text[32];
    return std::strftime(text, sizeof text, "%Y%m%d-%H%M%S", &t) ? text : "";
}
// The stamp a second after that one, "" for one that is no date.
static std::string second_after(const std::string& text) {
    int year = 0, hour = 0, minute = 0, second = 0;
    unsigned month = 0, date = 0;
    if (std::sscanf(text.c_str(), "%4d%2u%2u-%2d%2d%2d", &year, &month, &date, &hour, &minute, &second) != 6) return {};
    const std::chrono::year_month_day whole{std::chrono::year(year), std::chrono::month(month), std::chrono::day(date)};
    if (!whole.ok() || hour > 23 || minute > 59 || second > 59) return {};
    const auto next = std::chrono::sys_days(whole) + std::chrono::seconds(hour * 3600 + minute * 60 + second + 1);
    const std::chrono::year_month_day on{std::chrono::floor<std::chrono::days>(next)};
    const auto left = int((next - std::chrono::sys_days(on)).count());
    if (int(on.year()) > 9999) return {};
    char out[32];
    std::snprintf(out, sizeof out, "%04d%02u%02u-%02d%02d%02d", int(on.year()), unsigned(on.month()),
                  unsigned(on.day()), left / 3600, left / 60 % 60, left % 60);
    return out;
}

std::vector<Backup> backups(const fs::path& folder) {
    std::vector<Backup> out;
    std::error_code ec;
    for (fs::directory_iterator it(long_form(folder), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = utf8_path(it->path().filename());
        // "pirates-saves-20261222-142530.zip", with "_02" after the time for a second one within the second.
        if (!name.starts_with(kPrefix) || !name.ends_with(kZip) || name.size() < kPrefix.size() + 15 + kZip.size())
            continue;
        const std::string t = name.substr(kPrefix.size(), 15);
        if (t[8] != '-' || std::ranges::count_if(t, [](char ch) { return ch >= '0' && ch <= '9'; }) != 14) continue;
        std::string when = t;
        // One named by a clock that ran ahead (or after such a one: back_up) is dated by when it was written.
        if (const auto written = it->last_write_time(ec); !ec && t > stamp(now() + 60))
            when = std::min(t, stamp(std::chrono::floor<std::chrono::seconds>(qilin::unix_time(written)).count()));
        ec.clear();
        out.push_back({folder / it->path().filename(), when.substr(0, 4) + "-" + when.substr(4, 2) + "-" +
                                                           when.substr(6, 2) + " " + when.substr(9, 2) + ":" +
                                                           when.substr(11, 2)});
    }
    std::ranges::sort(
        out, [](const Backup& a, const Backup& b) { return a.file.filename().native() > b.file.filename().native(); });
    return out;
}

bool back_up(const fs::path& folder, const std::vector<File>& files, size_t keep, fs::path* made, std::string* error,
             const fs::path& spare) {
    if (made) made->clear();
    if (list(files).empty()) return true;
    std::vector<Backup> before = backups(folder);
    std::string when = stamp(now());
    const auto has_these = [&](const Backup& b) {
        std::string bytes;
        if (!read_file(long_form(b.file), bytes)) return false;
        const auto its = unpack(bytes, nullptr);
        return its && same(*its, files);
    };
    if (!before.empty() && has_these(before.front())) return true;
    // The names give the order, and are in local time: in the hour that comes twice as summer time ends, or after a
    // clock set back, a new one named by the clock came behind the older ones, was offered as older, and went first.
    // It is named after the newest instead (which stands at its own date: backups).
    if (!before.empty())
        if (const std::string first = utf8_path(before.front().file.filename()).substr(kPrefix.size(), 15);
            first > when)
            if (const std::string next = second_after(first); !next.empty()) when = next;
    std::error_code ec;
    fs::create_directories(long_form(folder), ec);
    const std::string archive = pack(files);
    fs::path file;
    bool ok = false;
    // Within the second of the newest: after it by name too, whichever of the others are gone.
    const std::string stem = std::string(kPrefix) + when,
                      newest = before.empty() ? "" : utf8_path(before.front().file.filename());
    int n = !newest.starts_with(stem)    ? 1
            : newest[stem.size()] == '_' ? std::atoi(newest.c_str() + stem.size() + 1) + 1
                                         : 2;
    for (; n < 100 && !ok; ++n) {
        char again[8] = "";
        if (n > 1) std::snprintf(again, sizeof again, "_%02d", n);
        file = folder / (stem + again + std::string(kZip));
        if (fs::exists(long_form(file), ec)) continue;
        ok = atomic_create(long_form(file), archive);
        if (!ok) break;
    }
    if (!ok) {
        say(error, utf8_path(folder) + " can't be written to");
        return false;
    }
    if (made) *made = file;
    std::erase_if(before, [](const Backup& b) { return !made_here(b.file); });
    // `before` is newest first: `many` of them more than may stay. The last of
    // each day is the first of that day here.
    size_t many = before.size() + 1 > keep ? before.size() + 1 - keep : 0;
    std::vector<bool> gone(before.size());
    const auto drop = [&](size_t k) {
        if (!many || gone[k] || before[k].file == spare) return;
        gone[k] = true, --many;
        fs::remove(long_form(before[k].file), ec);
    };
    for (size_t k = before.size(); k-- > std::max<size_t>(1, keep * 2 / 3);)
        if (before[k].when.substr(0, 10) == before[k - 1].when.substr(0, 10)) drop(k);
    for (size_t k = before.size(); k-- > 0;) drop(k);
    return true;
}

}  // namespace qilin::platform::saves
