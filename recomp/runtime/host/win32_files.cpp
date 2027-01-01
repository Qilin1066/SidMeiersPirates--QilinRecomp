// Files. The guest sees one C: drive:
//
//   C:\Pirates\...        the game's folder, which is never written to, under the player's `files` folder: what the
//                         game writes or changes there is the player's own copy, and that one is found first
//   C:\My Documents\...   the player's `documents` folder: the saves
//   C:\Temp\...           the player's `temp` folder
//   the rest              the player's `drive` folder
//
// Names compare without regard to case on every system: each folder's listing is read once and kept, and read again
// after the game changes something in it or searches it. Names outside code page 1252 can't be asked for by this game.
//
// A saved game the game makes anew is written beside its place and takes it when the game closes it, and its state
// before every change is kept (platform/saves.hpp).
#include "win32_files.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

#include "clock.hpp"
#include "file_time.hpp"
#include "load_cost.hpp"
#include "path.hpp"
#include "miles_names.hpp"
#include "read_ahead.hpp"
#include "platform/file_store.hpp"
#include "platform/file_worker.hpp"
#include "platform/mods.hpp"
#include "platform/saves.hpp"
#include "sched.hpp"
#include "short_memory.hpp"
#include "spare_memory.hpp"
#include "strf.hpp"
#include "threads.hpp"
#include "winhost.hpp"

namespace qilin::host::win {
namespace {
namespace fs = std::filesystem;

uint64_t file_time(fs::file_time_type t) { return uint64_t(unix_time(t).count()) * 10 + 116444736000000000ull; }

constexpr std::string_view kGameFolder = "Pirates", kDocuments = "My Documents", kTemp = "Temp";
constexpr uint32_t kAttributeDirectory = 0x10, kAttributeArchive = 0x20;
constexpr uint32_t kInvalid = 0xFFFFFFFFu;
constexpr uint32_t kErrorDiskFull = 112, kErrorInvalidAddress = 487, kErrorFileInvalid = 1006;

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& ch : out) ch = char(lower_ansi(uint8_t(ch)));
    return out;
}

// ------------------------------------------------------------ paths
std::string g_directory = "C:\\Pirates";

struct Parts {
    std::vector<std::string> names;
    bool valid = true;  // false: a drive or a share there isn't
};

bool is_slash(char ch) { return ch == '\\' || ch == '/'; }

Parts split(std::string_view guest) {
    Parts out;
    std::string text;
    if (guest.size() >= 2 && is_slash(guest[0]) && is_slash(guest[1])) return {{}, false};
    if (guest.size() >= 2 && guest[1] == ':') {
        if (lower_ansi(uint8_t(guest[0])) != 'c') return {{}, false};
        guest.remove_prefix(2);
    }
    if (guest.empty() || !is_slash(guest[0])) text = g_directory.substr(2) + "\\";
    text += guest;
    size_t start = 0;
    for (size_t i = 0; i <= text.size(); ++i) {
        if (i < text.size() && !is_slash(text[i])) continue;
        std::string name = text.substr(start, i - start);
        start = i + 1;
        if (name == "..") {
            if (!out.names.empty()) out.names.pop_back();
            continue;
        }
        while (!name.empty() && (name.back() == '.' || name.back() == ' ')) name.pop_back();
        // A colon here would name a stream of a file, or on the host another drive.
        if (name.find(':') != std::string::npos) return {{}, false};
        if (!name.empty()) out.names.push_back(std::move(name));
    }
    return out;
}

// ------------------------------------------------------------ folders
struct Entry {
    std::string name;  // as it is on the disk, in 1252
    fs::path path;
    bool directory = false;
    uint64_t time = 0, size = 0;  // when the folder was read
    uint64_t from = 0;            // where in the file it begins: an entry of a mod's archive
    bool of_mod = false;
};
using Listing = std::map<std::string, Entry>;  // by the name in lower case
std::map<fs::path, std::shared_ptr<const Listing>>& listings() {
    static std::map<fs::path, std::shared_ptr<const Listing>> all;
    return all;
}

// A save kept in memory has been written since (write_kept_saves): the lists of the folders are older than the files.
std::atomic<bool> g_kept_written{false};
// Folders with a save that is still being put in its place on the files' thread (OpenFile::close). Whoever looks into
// one waits for that, so the game never meets the save from before. (The list is the game's threads' alone.)
std::atomic<int> g_saving{0};
std::vector<fs::path> g_saving_folders;
void finish_saving(const fs::path& folder) {
    if (g_saving_folders.empty()) return;
    if (g_saving && std::ranges::find(g_saving_folders, folder) != g_saving_folders.end()) platform::file_writes().wait();
    if (!g_saving) g_saving_folders.clear();
}

// A name the game can read and write: letters its code page doesn't have (a save called in Greek or Polish, made with
// another program) are "_", with "~2" and on where that name is there already. The file keeps its own.
std::string game_name(const fs::path& file, const Listing& there) {
    std::string name = ansi_of_utf8(utf8_path(file.filename()));
    if (name.find('?') == std::string::npos) return name;
    std::ranges::replace(name, '?', '_');
    const size_t dot = std::min(name.rfind('.'), name.size());
    std::string free = name;
    for (int n = 2; there.contains(lower(free)); ++n) free = name.substr(0, dot) + "~" + std::to_string(n) + name.substr(dot);
    return free;
}

std::shared_ptr<const Listing> listing(const fs::path& folder) {
    finish_saving(folder);
    if (g_kept_written.exchange(false)) listings().clear();
    std::shared_ptr<const Listing>& kept = listings()[folder];
    if (kept) return kept;
    const load_cost::Timed timed(load_cost::Part::list);
    auto made = std::make_shared<Listing>();
    std::error_code error;
    for (fs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
        // (What a Mac puts beside each file on a drive of another system: no file of the game's or the player's.)
        if (utf8_path(it->path().filename()).starts_with("._")) continue;
        Entry e{game_name(it->path(), *made), it->path()};
        std::error_code ignored;
        e.directory = it->is_directory(ignored);
        // (On Windows these came with the name, where asking by path opens each file.)
        if (const auto time = it->last_write_time(ignored); !ignored) e.time = file_time(time);
        if (const auto size = e.directory ? 0 : it->file_size(ignored); !ignored) e.size = uint64_t(size);
        std::string key = lower(e.name);
        made->try_emplace(std::move(key), std::move(e));
    }
    // (One cut short, by a drive that didn't answer, is read again the next time.)
    if (error && error != std::errc::no_such_file_or_directory && error != std::errc::not_a_directory &&
        error != std::errc::permission_denied) {
        listings().erase(folder);
        return made;
    }
    kept = std::move(made);
    return kept;
}
void changed(const fs::path& folder) { listings().erase(folder); }

// The names in `names` from `from` on, below `root`, as they are on the disk. Empty if one isn't there.
std::optional<Entry> walk(const fs::path& root, const std::vector<std::string>& names, size_t from) {
    Entry at{"", root, true, 0, 0, 0};
    for (size_t i = from; i < names.size(); ++i) {
        if (!at.directory) return std::nullopt;
        const auto list = listing(at.path);
        const auto it = list->find(lower(names[i]));
        if (it == list->end()) return std::nullopt;
        at = it->second;
    }
    // (Once it was there it is: the game asks for its own folder before each sound it loads, and a path asked for by
    // name takes the system a quarter of a millisecond.)
    static auto& there = *new std::set<fs::path>;
    std::error_code error;
    if (from >= names.size() && !there.contains(root)) {
        if (!fs::is_directory(root, error)) return std::nullopt;
        there.insert(root);
    }
    return at;
}

// Where a guest path is on the host: the player's own place for it, and the game's folder's if it is in that.
struct Place {
    fs::path own_root;
    size_t from = 0;  // the first of the names below own_root
    bool in_game = false;
    std::string key;  // the rest in lower case, for the list of removed files
};
Place place(const Parts& p) {
    const fs::path& user = config().user;
    if (!p.names.empty()) {
        if (same_name(p.names[0], kGameFolder)) {
            Place at{user / "files", 1, true, {}};
            for (size_t i = 1; i < p.names.size(); ++i) at.key += (i > 1 ? "\\" : "") + lower(p.names[i]);
            return at;
        }
        if (same_name(p.names[0], kDocuments)) return {user / "documents", 1, false, {}};
        if (same_name(p.names[0], kTemp)) return {user / "temp", 1, false, {}};
    }
    return {user / "drive", 0, false, {}};
}

// The game's files the game has deleted: still in its folder, but gone for the guest. One name a line.
std::set<std::string>& removed() {
    static std::set<std::string> names = [] {
        std::set<std::string> s;
        if (std::FILE* f = open_file(config().user / "removed.txt", "rb")) {
            std::string line;
            for (int ch; (ch = std::fgetc(f)) != EOF;) {
                if (ch == '\n')
                    s.insert(std::exchange(line, {}));
                else if (ch != '\r')
                    line += char(ch);
            }
            std::fclose(f);
        }
        return s;
    }();
    return names;
}
void save_removed() {
    std::string names;
    for (const std::string& name : removed()) names += name + "\n";
    (void)platform::atomic_write(config().user / "removed.txt", names);
}
bool is_removed(const std::string& key) { return !removed().empty() && removed().contains(key); }

// The player's mods, laid between their own files and the game's (platform/mods.hpp).
Entry laid_entry(const platform::mods::Laid& file) { return {file.name, file.file, false, file.time, file.size, file.at, true}; }
std::optional<Entry> mod_file(const std::string& key) {
    const auto& layer = platform::mods::layer();
    const auto it = layer.find(key);
    // (Taken away while the game runs: the game's own is there still.)
    std::error_code ec;
    return it == layer.end() || !fs::exists(it->second.file, ec) ? std::nullopt : std::optional(laid_entry(it->second));
}
// Whether one of their files is in that folder or below it.
bool mods_have(const std::string& folder) {
    const auto& layer = platform::mods::layer();
    const auto it = layer.lower_bound(folder + "\\");
    return it != layer.end() && it->first.starts_with(folder + "\\");
}

std::optional<Entry> find(const Parts& p) {
    if (!p.valid) return std::nullopt;
    const Place at = place(p);
    if (auto own = walk(at.own_root, p.names, at.from)) return own;
    if (at.in_game) {
        if (auto mod = mod_file(at.key)) return mod;
        if (auto game = is_removed(at.key) ? std::nullopt : walk(config().game, p.names, at.from)) return game;
        // (A folder that only a mod has.)
        return !at.key.empty() && mods_have(at.key) ? std::optional(Entry{p.names.back(), platform::mods::folder(config().user), true, 0, 0, 0}) : std::nullopt;
    }
    // The folders every Windows has are there from the start.
    if (at.from >= p.names.size()) return Entry{"", at.own_root, true, 0, 0, 0};
    return std::nullopt;
}

uint32_t missing(const Parts& p) {
    if (!p.valid) return kErrorPathNotFound;
    Parts above = p;
    if (above.names.empty()) return kErrorFileNotFound;
    above.names.pop_back();
    const auto folder = find(above);
    return folder && folder->directory ? kErrorFileNotFound : kErrorPathNotFound;
}

// The player's path for a guest one, its folders made, each name as it already is on the disk.
fs::path own_path(const Parts& p, uint32_t* error) {
    *error = kErrorAccessDenied;
    if (!p.valid || p.names.empty()) return {};
    Parts above = p;
    above.names.pop_back();
    const auto folder = find(above);
    const Place at = place(p);
    if (!folder || !folder->directory) return *error = kErrorPathNotFound, fs::path{};
    if (at.from >= p.names.size()) return {};
    for (const std::string& name : p.names)
        for (const char ch : name)
            if (uint8_t(ch) < 32 || std::strchr("<>\"|?*", ch)) return *error = kErrorInvalidName, fs::path{};
    fs::path to = at.own_root;
    for (size_t i = at.from; i + 1 < p.names.size(); ++i) {
        const auto list = listing(to);
        const auto it = list->find(lower(p.names[i]));
        to = it != list->end() ? it->second.path : to / native_path(utf8_of_ansi(p.names[i]));
    }
    std::error_code failed;
    if (!fs::is_directory(to, failed)) {
        fs::create_directories(to, failed);
        if (failed) return {};
        // Any folder above may have a new one in it.
        for (fs::path up = to; up != up.parent_path(); up = up.parent_path()) {
            changed(up);
            if (up == config().user) break;
        }
    }
    *error = 0;
    const auto list = listing(to);
    const auto it = list->find(lower(p.names.back()));
    return it != list->end() ? it->second.path : to / native_path(utf8_of_ansi(p.names.back()));
}

// One of the player's saved games.
bool is_save(const Parts& p) {
    return p.valid && p.names.size() > 1 && same_name(p.names[0], kDocuments) &&
           platform::saves::is_save(p.names.back());
}
// Before a save changes in place or goes.
void keep_save(const fs::path& path) {
    if (!platform::saves::keep_history(config().user, path))
        warn("the save %s couldn't be kept in save-history", utf8_path(path.filename()).c_str());
}
// The player's own files may be held by another program for a moment (a virus scanner, a program that copies folders
// to other computers): waited for, half a second at most.
std::FILE* open_waiting(const fs::path& path, const char* mode, bool wait) {
    std::FILE* f = open_file(path, mode);
    for (int tries = 0; !f && wait && tries < 10; ++tries) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        f = open_file(path, mode);
    }
    return f;
}

void written(const fs::path& path, const Parts& p) {
    changed(path.parent_path());
    const Place at = place(p);
    if (at.in_game && removed().erase(at.key)) save_removed();
}

// ------------------------------------------------------------ times and sizes
uint64_t file_time_of(const fs::path& path) {
    std::error_code error;
    const auto t = fs::last_write_time(path, error);
    return error ? 0 : file_time(t);
}
uint64_t size_of(const fs::path& path) {
    std::error_code error;
    const auto n = fs::file_size(path, error);
    return error ? 0 : uint64_t(n);
}

// ------------------------------------------------------------ open files
#if defined(_WIN32)
bool seek_host(std::FILE* f, uint64_t to) { return _fseeki64(f, int64_t(to), SEEK_SET) == 0; }
bool sync_host(std::FILE* f) { return _commit(_fileno(f)) == 0; }
bool set_length(std::FILE* f, uint64_t size) { return _chsize_s(_fileno(f), int64_t(size)) == 0; }
#else
bool seek_host(std::FILE* f, uint64_t to) { return fseeko(f, off_t(to), SEEK_SET) == 0; }
bool sync_host(std::FILE* f) { return platform::sync_descriptor(fileno(f)); }
bool set_length(std::FILE* f, uint64_t size) { return ftruncate(fileno(f), off_t(size)) == 0; }
#endif

void keep_in_memory(const fs::path& save, std::shared_ptr<const std::string> bytes);
// `bytes`: the whole save, null where it isn't known.
void save_failed(const fs::path& path, const fs::path& save, const std::shared_ptr<const std::string>& bytes) {
    std::error_code ignored;
    fs::remove(path, ignored);
    if (bytes) return keep_in_memory(save, bytes);
    platform::saves::tell("The save " + utf8_path(save.stem()) +
                          " couldn't be written (a full disk?): it is as it was before.");
}

// ------------------------------------------------------------ saves the disk has no room for
// A save that can't be written is kept in memory and tried again every few seconds, on the files' thread, until there
// is room; the last time as the game ends. The game has been told that it is written.
struct KeptSave {
    fs::path save;
    std::shared_ptr<const std::string> bytes;
};
std::mutex g_kept_mutex;
bool g_kept_tried = false;  // a thread asks for the next try
std::vector<KeptSave>& kept_saves() {
    static auto& all = *new std::vector<KeptSave>;  // (read as the process ends)
    return all;
}
void forget_kept(const fs::path& save) {
    const std::lock_guard lock(g_kept_mutex);
    std::erase_if(kept_saves(), [&](const KeptSave& k) { return k.save == save; });
}
void write_kept_saves() {
    std::vector<KeptSave> now;
    {
        const std::unique_lock lock(g_kept_mutex, std::try_to_lock);  // (at a stop the thread that had it may be gone)
        if (!lock) return;
        now = kept_saves();
    }
    for (const KeptSave& k : now) {
        if (!platform::atomic_write(platform::saves::being_written(k.save), *k.bytes)) continue;
        (void)platform::saves::put_in_place(config().user, k.save);
        g_kept_written = true;
        const std::lock_guard lock(g_kept_mutex);
        std::erase_if(kept_saves(), [&](const KeptSave& other) { return other.bytes == k.bytes; });
        platform::saves::tell("The save " + utf8_path(k.save.stem()) + " is written now.");
    }
}
void keep_in_memory(const fs::path& save, std::shared_ptr<const std::string> bytes) {
    platform::saves::tell("The save " + utf8_path(save.stem()) +
                          " couldn't be written (a full disk?). It is kept and tried again: make room before you close the game.");
    const std::lock_guard lock(g_kept_mutex);
    std::erase_if(kept_saves(), [&](const KeptSave& k) { return k.save == save; });
    kept_saves().push_back({save, std::move(bytes)});
    if (g_kept_tried) return;
    try {
        std::thread([] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::seconds(3));
                {
                    const std::lock_guard look(g_kept_mutex);
                    if (kept_saves().empty()) {
                        g_kept_tried = false;
                        return;
                    }
                }
                platform::file_writes().post([] { return write_kept_saves(), std::string(); });
            }
        }).detach();
        g_kept_tried = true;
    } catch (const std::system_error&) {  // (no thread to be had: tried as the game ends)
    }
}

// A virus scanner reads a file that was written while its writer closes it: 50 to 400 ms for each of the two .ini files
// the game writes as it starts, in the middle of a frame; and what is still in the C library's buffer takes as long to
// hand over. Both are done on the files' thread, and whoever opens or looks at the file next waits for it.
std::atomic<int> g_closing{0};
struct Written {
    fs::path path;
    std::shared_ptr<const std::string> bytes;
};
Written g_last_written;  // the last .ini: the game reads it again at once
std::vector<fs::path> g_closing_paths;  // (the game's threads' alone; those of files closed since may be in it)
// `whole`: what is to be in it, where it hasn't been opened yet (f: none).
bool close_later(std::FILE* f, const fs::path& path, std::shared_ptr<const std::string> whole) {
    if (f && std::ferror(f)) return std::fclose(f), false;
    if (!g_closing) g_closing_paths.clear();
    g_closing_paths.push_back(path);
    g_last_written = whole ? Written{path, whole} : Written{};
    ++g_closing;
    platform::file_writes().post([f, path, whole = std::move(whole)]() -> std::string {
        std::FILE* const open = f ? f : open_waiting(path, "wb", true);
        const bool wrote = open && (!whole || platform::write_bytes(open, whole->data(), whole->size()) == whole->size());
        const bool flushed = wrote && std::fflush(open) == 0, good = open && std::fclose(open) == 0 && flushed;
        --g_closing;
        return good ? std::string() : utf8_path(path.filename()) + " couldn't be written";
    });
    return true;
}
// Before a file goes or is replaced, which an open one can't on Windows, and before its time is asked for.
void finish_closing(const fs::path& path) {
    if (g_closing && std::ranges::find(g_closing_paths, path) != g_closing_paths.end()) platform::file_writes().wait();
}

// A save that is whole: written, made durable and put in its place on the files' thread. The drive takes up to half a
// second for that, and the game stood still. (`bytes`: all of it, and the file isn't even opened; null where it was too
// large to keep and is in the file.)
void save_later(std::FILE* f, const fs::path& path, const fs::path& save, std::shared_ptr<const std::string> bytes) {
    if (!g_saving) g_saving_folders.clear();
    g_saving_folders.push_back(save.parent_path());
    ++g_saving;
    platform::file_writes().post([file = f, path, save, bytes = std::move(bytes)]() -> std::string {
        // On the drive before it takes the old one's place: a power cut leaves the one or the other.
        std::FILE* const open = file ? file : open_waiting(path, "wb", true);
        const bool wrote = open && (!bytes || platform::write_bytes(open, bytes->data(), bytes->size()) == bytes->size());
        const bool synced = wrote && std::fflush(open) == 0 && sync_host(open), closed = open && std::fclose(open) == 0;
        if (synced && closed) {
            (void)platform::saves::put_in_place(config().user, save);
            forget_kept(save);  // (an older one)
        } else {
            save_failed(path, save, bytes);
        }
        --g_saving;
        return {};
    });
}

std::atomic<int64_t> g_read_at{0};  // when the game last read from the disk, ms
int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
// Reads go through a buffer of its own: the game's archives are read some bytes at a time, tens of thousands of times,
// with a seek before many of them, and the C library forgets its buffer at each.
class OpenFile {
public:
    std::FILE* f = nullptr;  // (none for one in memory, and for one that is opened when it is whole)
    std::shared_ptr<const ReadAhead::Bytes> memory;  // the whole of a small file of the game's that was read before
    fs::path path;
    fs::path save;  // a saved game being written: where it goes once it is whole (path is beside it)
    uint64_t position = 0, size = 0;
    bool can_read = false, can_write = false, delete_on_close = false;
    bool failed = false;  // something couldn't be written
    bool whole_at_once = false;  // written anew: opened, written and closed on the files' thread once the game is through
    bool of_game = false;  // in the game's own folder, where nothing is ever written, or a mod's
    uint64_t begins = 0;   // where in the file it does (an entry of a mod's archive)

    OpenFile() = default;
    OpenFile(const OpenFile&) = delete;
    OpenFile& operator=(const OpenFile&) = delete;
    ~OpenFile() { close(); }
    // False if something written didn't reach the file.
    bool close() {
        if (!f && !std::exchange(whole_at_once, false)) return !failed;
        if (f && std::ferror(f)) failed = true;  // (an earlier write that didn't reach the disk)
        const auto bytes = f ? nullptr : std::make_shared<const std::string>(std::move(whole_));
        if (!save.empty() && !bytes && std::fflush(f) != 0) failed = true;
        std::FILE* const open = std::exchange(f, nullptr);
        if (!save.empty()) {
            changed(save.parent_path());
            if (!failed) return save_later(open, path, save, bytes), true;
            if (open) std::fclose(open);
            return save_failed(path, save, bytes), bytes != nullptr;
        }
        const bool later = can_write && !failed && !delete_on_close && !platform::saves::is_save(utf8_path(path.filename()));
        if (bytes) changed(path.parent_path());
        if (!(later ? close_later(open, path, bytes) : !open || std::fclose(open) == 0)) failed = true;
        if (delete_on_close) {
            std::error_code ignored;
            fs::remove(path, ignored);
            changed(path.parent_path());
        }
        return !failed;
    }
    bool read(uint8_t* to, uint32_t bytes, uint32_t* done) {
        const bool from_start = position == 0;
        if (!read_on(to, bytes, done)) return false;
        if (from_start && *done && sounds::is_sound(path)) {
            const std::span<const uint8_t> first = memory ? std::span<const uint8_t>(memory->data(), memory->size())
                                                   : buffer_at_ == 0 && !buffer_.empty() ? std::span<const uint8_t>(buffer_.data(), buffer_.size())
                                                                                         : std::span<const uint8_t>(to, *done);
            if (first.size() >= std::min<uint64_t>(size, sounds::kFirst)) sounds::file_read(path, first);
        }
        return true;
    }
    bool read_on(uint8_t* to, uint32_t bytes, uint32_t* done) {
        *done = 0;
        if (writing_) std::fflush(f), writing_ = false;
        bytes = uint32_t(std::min<uint64_t>(bytes, position < size ? size - position : 0));
        if (!f) {
            if (bytes) std::memcpy(to, memory ? memory->data() + position : reinterpret_cast<const uint8_t*>(whole_.data()) + position, bytes);
            position += bytes, *done = bytes;
            return true;
        }
        while (bytes) {
            if (position >= buffer_at_ && position < buffer_at_ + buffer_.size()) {
                const size_t from = size_t(position - buffer_at_), n = std::min<size_t>(bytes, buffer_.size() - from);
                std::memcpy(to, buffer_.data() + from, n);
                to += n, position += n, bytes -= uint32_t(n), *done += uint32_t(n);
                continue;
            }
            const load_cost::Timed timed(load_cost::Part::read);
            bool good = true;
            if (bytes >= kBuffer) {
                const size_t n = from_host(to, bytes, &good);
                position += n, *done += uint32_t(n);
                return good;
            }
            buffer_.resize(size_t(std::min<uint64_t>(kBuffer, size - position)));
            buffer_at_ = position;
            buffer_.resize(from_host(buffer_.data(), buffer_.size(), &good));
            if (buffer_.empty()) return good;
        }
        return true;
    }
    bool write(const uint8_t* from, uint32_t bytes, uint32_t* done) {
        buffer_.clear();
        *done = 0;
        // (A save stays in memory until it is whole: the disk may have no room for it, and the game needn't wait.)
        if (!f && position + bytes <= kLargestKept) {
            if (position + bytes > whole_.size()) whole_.resize(size_t(position + bytes));
            if (bytes) std::memcpy(whole_.data() + position, from, bytes);
            position += bytes, size = std::max(size, position), *done = bytes;
            return true;
        }
        if (!f && !settle()) return false;
        if (position != host_at_ || !writing_) {
            if (!seek_host(f, position)) return failed = true, false;
            writing_ = true;
        }
        const size_t n = platform::write_bytes(f, from, bytes);
        position += n;
        host_at_ = position;
        size = std::max(size, position);
        *done = uint32_t(n);
        if (n != bytes) failed = true;
        return n == bytes;
    }
    bool end_here() {
        buffer_.clear();
        if (!f && position <= kLargestKept) return whole_.resize(size_t(position)), size = position, true;
        if (!settle()) return false;
        std::fflush(f);
        writing_ = false;
        if (!set_length(f, position)) return false;
        size = position;
        return true;
    }

    bool flush() { return !f || std::fflush(f) == 0; }
    // What was written is in the file, for another that reads it. One too large to keep goes there as well, and the rest
    // of it straight.
    bool settle() {
        if (f) return std::fflush(f) == 0;
        if (!whole_at_once) return true;
        whole_at_once = false;
        f = open_waiting(path, "w+b", true);
        const std::string all = std::exchange(whole_, {});
        host_at_ = ~0ull;
        if (f && platform::write_bytes(f, all.data(), all.size()) == all.size() && std::fflush(f) == 0) return true;
        return failed = true, false;
    }

private:
    static constexpr size_t kBuffer = 32768;
    static constexpr uint64_t kLargestKept = 64 << 20;  // (a save is a little over a megabyte)
    std::string whole_;  // of one written at once, all of it
    // What the host's file has at `position`. A drive that is away for a moment (a network's, a loose plug, one that
    // wakes up) is waited for, ten seconds at most; the file is opened again each time: its old handle is dead.
    size_t from_host(uint8_t* to, size_t n, bool* good) {
        static std::atomic<bool> gone{false};  // waited for in vain: not again for each of the next reads
        for (int tries = 0;; ++tries) {
            std::clearerr(f);
            size_t got = 0;
            const bool found = seek_host(f, begins + position);
            g_read_at = now_ms();
            if (found) got = std::fread(to, 1, n, f);
            if (found && (got == n || !std::ferror(f))) {
                gone = false;
                if (tries) tell_of_drive();
                return got;
            }
            if (can_write || gone || tries == 40) {
                gone = gone || !can_write;
                *good = false;
                return got;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            if (std::FILE* const again = open_file(path, "rb")) {
                std::setvbuf(again, nullptr, _IONBF, 0);
                std::fclose(std::exchange(f, again));
            }
        }
    }
    static void tell_of_drive() {
        static std::atomic<bool> told{false};
        if (!told.exchange(true))
            platform::saves::tell("The drive with the game's files didn't answer for a moment. Is it loose, or failing?");
    }
    std::vector<uint8_t> buffer_;
    uint64_t buffer_at_ = 0, host_at_ = ~0ull;
    bool writing_ = false;
};

struct Mapping {
    std::shared_ptr<OpenFile> file;
    uint64_t size;
    bool writes;  // PAGE_READWRITE; otherwise read-only or copied on write
};
struct View {
    std::shared_ptr<OpenFile> file;
    uint64_t offset;
    uint32_t size;
    bool writes;
};
using FindData = std::array<uint8_t, 320>;  // WIN32_FIND_DATAA
struct Search {
    std::vector<FindData> found;
    size_t next = 0;
};

std::map<uint32_t, std::shared_ptr<OpenFile>> g_files;
std::map<uint32_t, Mapping> g_mappings;
std::map<uint32_t, View> g_views;
std::map<uint32_t, Search> g_searches;
// The last one looked up: reads come in runs of one file.
uint32_t g_last_handle = 0;
OpenFile* g_last_file = nullptr;

// The game opens the same few archives again for each thing it reads from them, many times a second at sea, and on a
// slow disk or under a virus scanner an open takes longer than a frame has: the last ones of its own folder that were
// closed stay open here, with what they have buffered.
constexpr size_t kIdleFiles = 32;
std::vector<std::shared_ptr<OpenFile>> g_idle_files;

std::shared_ptr<OpenFile> take_idle(const fs::path& path, uint64_t from) {
    const auto it =
        std::find_if(g_idle_files.begin(), g_idle_files.end(), [&](const auto& f) { return f->path == path && f->begins == from; });
    if (it == g_idle_files.end()) return nullptr;
    auto f = std::move(*it);
    g_idle_files.erase(it);
    f->position = 0;
    return f;
}
void keep_idle(std::shared_ptr<OpenFile> f) {
    if (!f->of_game || f->memory || f.use_count() != 1) return;
    if (g_idle_files.size() == kIdleFiles) {
        // The older half is closed on another thread: under a virus scanner a close takes as long as an open.
        const auto half = g_idle_files.begin() + kIdleFiles / 2;
        platform::file_writes().post([old = std::vector(g_idle_files.begin(), half)]() mutable {
            old.clear();
            return std::string();
        });
        g_idle_files.erase(g_idle_files.begin(), half);
    }
    g_idle_files.push_back(std::move(f));
}
// The small files beside one the game opens in its own folder, once a folder (read_ahead.hpp).
constexpr uint64_t kSmallFile = 1536 << 10, kMostAhead = 18 << 20;
// How much of them stays in memory.
uint64_t most_kept() {
    static const uint64_t most = std::min<uint64_t>(computer_memory() / 100, 64 << 20);
    return most;
}
ReadAhead& small_files() {
    static auto& ahead = *new ReadAhead(size_t(most_kept()));  // (never ended: the process doesn't wait for it)
    return ahead;
}
bool g_small_files_begun = false;
// How many bytes are read, no more than `most`.
uint64_t read_folder(const fs::path& folder, uint64_t most = kMostAhead) {
    static auto& seen = *new std::set<fs::path>;
    if (!seen.insert(folder).second) return 0;
    std::vector<fs::path> files;
    uint64_t bytes = 0;
    for (const auto& [name, e] : *listing(folder)) {
        if (e.directory || e.size > kSmallFile) continue;
        if (bytes + e.size > most) break;
        bytes += e.size;
        files.push_back(e.path);
    }
    g_small_files_begun = true;
    small_files().post(std::move(files));
    return bytes;
}
void read_neighbours(const Entry& opened) {
    if (opened.size <= kSmallFile) read_folder(opened.path.parent_path());
}
// The sounds of the sea and of what follows, before the player gets there: as many of them as stay in memory.
void read_sounds() {
    uint64_t room = most_kept();
    for (const char* const folder : {"Interface", "common", "sailing", "Governor", "lbattle", "dance", "sneak", "sbattle"})
        if (const auto there = walk(config().game, {"Assets", "Sounds", folder}, 0); there && there->directory)
            room -= read_folder(there->path, std::min(room, kMostAhead));
}
// What the disk is free for, once the game has opened the first of its archives (read_while_idle). Not on phones, whose
// storage is fast and whose battery isn't to be spent on it, nor where the memory couldn't hold it.
void read_archives(const Entry& opened) {
    static bool first = true;
    if (!clock::is_virtual() && opened.size >= (uint64_t(8) << 20) && std::exchange(first, false)) read_sounds();
#if defined(__ANDROID__) || defined(QILIN_IOS)
    (void)opened;
#else
    static bool begun = false;
    if (begun || clock::is_virtual() || opened.size < (uint64_t(8) << 20)) return;
    begun = true;
    if (computer_memory() < (uint64_t(7) << 30)) return;
    std::vector<fs::path> files;
    for (const auto& [name, e] : *listing(opened.path.parent_path()))
        if (!e.directory && name.ends_with(".fpk")) files.push_back(e.path);
    if (files.empty()) return;
    try {
        std::thread([files = std::move(files), sounds = opened.path.parent_path() / "Sounds"]() mutable {
            name_thread("archives ahead");
            background_thread();
            std::error_code ec;
            for (fs::recursive_directory_iterator it(sounds, ec), end; !ec && it != end; it.increment(ec))
                if (it->path().parent_path().filename() == "music") files.push_back(it->path());
            read_while_idle(files, [] { return std::chrono::milliseconds(now_ms() - g_read_at); });
        }).detach();
    } catch (const std::system_error&) {  // (no thread to be had: read as the game asks)
    }
#endif
}
bool in_folder(const fs::path& path, const fs::path& folder) {
    return std::mismatch(folder.begin(), folder.end(), path.begin(), path.end()).first == folder.end();
}

uint32_t new_handle() {
    // Below the scheduler's (0x10000), multiples of 4; a closed one comes back only after all the others.
    static uint32_t next = 0x100;
    for (uint32_t tries = 0; tries < 0x4000; ++tries) {
        const uint32_t h = next;
        next = next + 4 >= 0x10000 ? 0x100 : next + 4;
        if (!g_files.contains(h) && !g_mappings.contains(h) && !g_searches.contains(h)) return h;
    }
    rt::trap(0, "the game has 16,000 files open");
}

OpenFile* open_file_of(uint32_t handle) {
    if (handle == g_last_handle && g_last_file) return g_last_file;
    const auto it = g_files.find(handle);
    if (it == g_files.end()) return nullptr;
    g_last_handle = handle;
    return g_last_file = it->second.get();
}

uint32_t remove_path(const Parts& p) {
    const auto found = find(p);
    if (!found) return missing(p);
    finish_closing(found->path);
    if (found->directory) return kErrorAccessDenied;
    const Place at = place(p);
    for (const auto& [h, f] : g_files)
        if (f->path == found->path || f->save == found->path) return kErrorSharingViolation;
    if (is_save(p)) keep_save(found->path), forget_kept(found->path);
    if (const auto own = walk(at.own_root, p.names, at.from)) {
        std::error_code error;
        fs::remove(own->path, error);
        if (error) return kErrorAccessDenied;
        changed(own->path.parent_path());
    }
    if (at.in_game && walk(config().game, p.names, at.from)) {
        removed().insert(at.key);
        save_removed();
    }
    return 0;
}

// A file, or the part of a mod's archive that it is, to the player's own.
bool copied(const Entry& from, const fs::path& to) {
    if (!from.of_mod) return platform::atomic_copy(from.path, to);
    std::ifstream in(from.path, std::ios::binary);
    std::string part(size_t(from.size), '\0');
    return in.seekg(std::streamoff(from.from)) && in.read(part.data(), std::streamsize(part.size())) && platform::atomic_write(to, part);
}
uint32_t copy_path(const Parts& from, const Parts& to, bool keep_existing) {
    const auto source = find(from);
    if (!source) return missing(from);
    finish_closing(source->path);
    if (source->directory) return kErrorAccessDenied;
    const auto target = find(to);
    if (target && keep_existing) return kErrorFileExists;
    if (target && target->directory) return kErrorAccessDenied;
    uint32_t error = 0;
    const fs::path path = own_path(to, &error);
    if (error) return error;
    if (path == source->path) return kErrorSharingViolation;
    finish_closing(path);
    for (const auto& [h, f] : g_files)
        if (f->can_write && f->path == source->path) (void)f->settle();
    if (target && is_save(to)) keep_save(path);
    // Whole or not at all: a part of one would hide the game's own file, or be all there is of a save.
    if (!copied(*source, path)) return kErrorDiskFull;
    std::error_code ignored;
    const auto time = fs::last_write_time(source->path, ignored);
    if (!ignored) fs::last_write_time(path, time, ignored);
    written(path, to);
    return 0;
}

// ------------------------------------------------------------ searches
bool matches(std::string_view pattern, std::string_view name) {
    if (pattern.empty()) return name.empty();
    if (pattern[0] == '*') {
        for (size_t i = 0; i <= name.size(); ++i)
            if (matches(pattern.substr(1), name.substr(i))) return true;
        return false;
    }
    if (pattern[0] == '?') return matches(pattern.substr(1), name.substr(name.empty() ? 0 : 1));
    return !name.empty() && pattern[0] == name[0] && matches(pattern.substr(1), name.substr(1));
}
// "*.*" is every name, with a dot or without; "x*." is the names without one.
bool wanted(const std::string& pattern, const std::string& name) {
    if (pattern == "*" || pattern == "*.*") return true;
    const bool dot = name.find('.') != std::string::npos;
    if (pattern.ends_with("*.")) return !dot && matches(pattern.substr(0, pattern.size() - 1), name);
    if (pattern.ends_with(".*") && !dot) return matches(pattern.substr(0, pattern.size() - 2), name);
    return matches(pattern, name);
}

FindData find_data(std::string_view name, bool directory, uint64_t time, uint64_t size) {
    FindData d{};
    const auto put = [&d](size_t to, uint32_t v) { std::memcpy(d.data() + to, &v, 4); };
    put(0, directory ? kAttributeDirectory : kAttributeArchive);
    for (const size_t to : {size_t(4), size_t(12), size_t(20)})
        put(to, uint32_t(time)), put(to + 4, uint32_t(time >> 32));
    put(28, uint32_t(size >> 32));
    put(32, uint32_t(size));
    std::memcpy(d.data() + 44, name.data(), std::min<size_t>(name.size(), 259));
    return d;
}

void find_first(rt::Context& c) {
    const std::string_view asked = text_at(c, arg(c, 0));
    const size_t cut = asked.find_last_of("\\/:");
    const bool bare = cut == std::string_view::npos;
    const std::string pattern = lower(bare ? asked : asked.substr(cut + 1));
    const Parts folder = split(bare ? std::string_view(".") : asked.substr(0, cut + 1));
    const auto there = find(folder);
    if (pattern.empty()) return fail(c, kErrorFileNotFound, 8, kInvalid);
    if (!there || !there->directory) return fail(c, kErrorPathNotFound, 8, kInvalid);

    // Both folders' entries, the player's in place of the game's, in the order NTFS gives them: by name, upper case.
    const Place at = place(folder);
    std::map<std::string, Entry> all;
    const auto add = [&](const std::optional<Entry>& from, bool game) {
        if (!from || !from->directory) return;
        const auto list = listing(from->path);  // (held: one cut short isn't kept)
        for (const auto& [key, e] : *list) {
            if (!wanted(pattern, key)) continue;
            if (game && is_removed(at.key.empty() ? key : at.key + "\\" + key)) continue;
            std::string order = e.name;
            for (char& ch : order) ch = char(upper_ansi(uint8_t(ch)));
            const auto [it, first] = all.try_emplace(std::move(order), e);
            // The player's own may be open and growing: as they are now. The game's folder is never written to.
            if (first && !game) {
                finish_closing(e.path);
                it->second.time = file_time_of(e.path);
                it->second.size = e.directory ? 0 : size_of(e.path);
            }
        }
    };
    if (const auto own = walk(at.own_root, folder.names, at.from)) {
        changed(own->path);  // the player may have put a save there
        add(own, false);
    }
    if (at.in_game && !platform::mods::layer().empty()) {
        const auto& layer = platform::mods::layer();
        const std::string head = at.key.empty() ? std::string() : at.key + "\\";
        for (auto it = layer.lower_bound(head); it != layer.end() && it->first.starts_with(head); ++it) {
            const std::string key = it->first.substr(head.size());
            if (key.contains('\\') || !wanted(pattern, key)) continue;
            Entry e = laid_entry(it->second);
            std::string order = e.name;
            for (char& ch : order) ch = char(upper_ansi(uint8_t(ch)));
            all.try_emplace(std::move(order), std::move(e));
        }
    }
    if (at.in_game && !is_removed(at.key)) add(walk(config().game, folder.names, at.from), true);
    Search s;
    if (!folder.names.empty())
        for (const char* dots : {".", ".."})
            if (wanted(pattern, dots)) s.found.push_back(find_data(dots, true, there->time && at.in_game ? there->time : file_time_of(there->path), 0));
    for (const auto& [order, e] : all) s.found.push_back(find_data(e.name, e.directory, e.time, e.size));
    if (s.found.empty()) return fail(c, kErrorFileNotFound, 8, kInvalid);
    std::memcpy(range(c, arg(c, 1), 320), s.found[0].data(), 320);
    s.next = 1;
    const uint32_t h = new_handle();
    g_searches.emplace(h, std::move(s));
    ret(c, h, 8);
}
void find_next(rt::Context& c) {
    const auto it = g_searches.find(arg(c, 0));
    if (it == g_searches.end()) return fail(c, kErrorInvalidHandle, 8);
    if (it->second.next == it->second.found.size()) return fail(c, kErrorNoMoreFiles, 8);
    std::memcpy(range(c, arg(c, 1), 320), it->second.found[it->second.next++].data(), 320);
    ret(c, 1, 8);
}
void find_close(rt::Context& c) {
    if (!g_searches.erase(arg(c, 0))) return fail(c, kErrorInvalidHandle, 4);
    ret(c, 1, 4);
}

// ------------------------------------------------------------ kernel32
constexpr uint32_t kGenericRead = 0x80000000u, kGenericWrite = 0x40000000u, kGenericAll = 0x10000000u;

// A damaged save isn't there for the game, and the player is told.
bool damaged_save(const std::string& name) {
    const Parts p = split(name);
    if (!is_save(p)) return false;
    const auto there = find(p);
    if (!there || there->directory) return false;
    std::string start(512, '\0');
    std::FILE* const f = open_file(there->path, "rb");
    if (!f) return false;
    start.resize(std::fread(start.data(), 1, start.size(), f));
    std::fclose(f);
    const uint64_t size = size_of(there->path);
    const std::string why = platform::saves::damage(start, size);
    if (why.empty()) return false;
    static auto& told = *new std::map<fs::path, uint64_t>;
    if (const auto [it, first] = told.try_emplace(there->path, size); first || std::exchange(it->second, size) != size)
        platform::saves::tell("The save " + utf8_path(there->path.stem()) + " can't be loaded: " + why +
                              ". An earlier one may be in the settings menu (F1).");
    return true;
}

void (*g_save_hook)(rt::Context&) = nullptr;

void create_file(rt::Context& c, const std::string& name) {
    const uint32_t access = arg(c, 1), how = arg(c, 4), flags = arg(c, 5);
    if (how < 1 || how > 5) return fail(c, kErrorInvalidParameter, 28, kInvalid);
    if (flags & 0x40000000u) stop(c, "CreateFile with FILE_FLAG_OVERLAPPED isn't implemented");
    const bool all = (access & kGenericAll) != 0;
    if (how == 3 && !all && !(access & (kGenericWrite | 2 | 4)) && damaged_save(name))
        return fail(c, kErrorFileNotFound, 28, kInvalid);
    if (g_save_hook && (all || (access & (kGenericWrite | 2 | 4))) && is_save(split(name))) g_save_hook(c);
    uint32_t error = 0;
    bool existed = false;
    const uint32_t h = open_guest_file(name, all || (access & (kGenericRead | 1)),
                                       all || (access & (kGenericWrite | 2 | 4)), Disposition(how), &error, &existed);
    if (!h) return fail(c, error, 28, kInvalid);
    if (flags & 0x04000000u) delete_open_file_on_close(h);  // FILE_FLAG_DELETE_ON_CLOSE
    set_last_error(c, existed && (how == 2 || how == 4) ? kErrorAlreadyExists : 0);
    ret(c, h, 28);
}
void create_file_a(rt::Context& c) { create_file(c, std::string(text_at(c, arg(c, 0)))); }
void create_file_w(rt::Context& c) {
    std::string name;
    for (const char16_t w : guest_wide(c, arg(c, 0))) name += char(ansi_of(w).value_or('?'));
    create_file(c, name);
}

// An OVERLAPPED on a file opened without the flag: its offset is where to read, and it is done on return.
void overlapped_start(const rt::Context& c, OpenFile& f, uint32_t overlapped) {
    if (overlapped) f.position = ld32(c, overlapped + 8) | uint64_t(ld32(c, overlapped + 12)) << 32;
}
void overlapped_end(rt::Context& c, uint32_t overlapped, uint32_t done) {
    if (!overlapped) return;
    st32(c, overlapped, 0);
    st32(c, overlapped + 4, done);
    if (const uint32_t event = ld32(c, overlapped + 16) & ~1u) sched::set_event(event);
}

void read_file(rt::Context& c) {
    OpenFile* f = open_file_of(arg(c, 0));
    const uint32_t to = arg(c, 1), bytes = arg(c, 2), count = arg(c, 3), overlapped = arg(c, 4);
    if (!f) return fail(c, kErrorInvalidHandle, 20);
    if (!f->can_read) return fail(c, kErrorAccessDenied, 20);
    overlapped_start(c, *f, overlapped);
    uint32_t done = 0;
    const bool good = f->read(range(c, to, bytes), bytes, &done);
    if (count) st32(c, count, done);
    if (!good) return fail(c, 23, 20);  // ERROR_CRC
    overlapped_end(c, overlapped, done);
    if (overlapped && !done && bytes) return fail(c, kErrorHandleEof, 20);
    ret(c, 1, 20);
}
constexpr uint32_t kStdIn = 0xEC, kStdOut = 0xF0, kStdErr = 0xF4;  // GetStdHandle's
void write_file(rt::Context& c) {
    const uint32_t h = arg(c, 0), from = arg(c, 1), bytes = arg(c, 2), count = arg(c, 3), overlapped = arg(c, 4);
    if (h == kStdOut || h == kStdErr) {
        std::fwrite(range(c, from, bytes), 1, bytes, h == kStdOut ? stdout : stderr);
        if (count) st32(c, count, bytes);
        return ret(c, 1, 20);
    }
    OpenFile* f = open_file_of(h);
    if (!f) return fail(c, kErrorInvalidHandle, 20);
    if (!f->can_write) return fail(c, kErrorAccessDenied, 20);
    overlapped_start(c, *f, overlapped);
    uint32_t done = 0;
    const bool good = f->write(range(c, from, bytes), bytes, &done);
    if (count) st32(c, count, done);
    overlapped_end(c, overlapped, done);
    if (!good) return fail(c, kErrorDiskFull, 20);
    ret(c, 1, 20);
}
void set_file_pointer(rt::Context& c) {
    OpenFile* f = open_file_of(arg(c, 0));
    const uint32_t low = arg(c, 1), high = arg(c, 2), whence = arg(c, 3);
    if (!f) return fail(c, kErrorInvalidHandle, 16, kInvalid);
    if (whence > 2) return fail(c, kErrorInvalidParameter, 16, kInvalid);
    const int64_t by = high ? int64_t(uint64_t(ld32(c, high)) << 32 | low) : int64_t(int32_t(low));
    const int64_t to = by + int64_t(whence == 0 ? 0 : whence == 1 ? f->position : f->size);
    if (to < 0) return fail(c, 131, 16, kInvalid);  // ERROR_NEGATIVE_SEEK
    f->position = uint64_t(to);
    if (high) st32(c, high, uint32_t(uint64_t(to) >> 32));
    if (uint32_t(to) == kInvalid) set_last_error(c, 0);
    ret(c, uint32_t(to), 16);
}
void set_end_of_file(rt::Context& c) {
    OpenFile* f = open_file_of(arg(c, 0));
    if (!f) return fail(c, kErrorInvalidHandle, 4);
    if (!f->can_write || !f->end_here()) return fail(c, kErrorAccessDenied, 4);
    ret(c, 1, 4);
}
void flush_file_buffers(rt::Context& c) {
    OpenFile* f = open_file_of(arg(c, 0));
    if (!f) return fail(c, kErrorInvalidHandle, 4);
    ret(c, f->flush(), 4);
}
void get_file_size(rt::Context& c) {
    const OpenFile* f = open_file_of(arg(c, 0));
    if (!f) return fail(c, kErrorInvalidHandle, 8, kInvalid);
    if (const uint32_t high = arg(c, 1)) st32(c, high, uint32_t(f->size >> 32));
    if (uint32_t(f->size) == kInvalid) set_last_error(c, 0);
    ret(c, uint32_t(f->size), 8);
}
void get_file_type(rt::Context& c) {
    const uint32_t h = arg(c, 0);
    if (h == kStdIn || h == kStdOut || h == kStdErr) return ret(c, 2, 4);  // FILE_TYPE_CHAR
    if (!open_file_of(h)) return fail(c, kErrorInvalidHandle, 4);
    ret(c, 1, 4);  // FILE_TYPE_DISK
}
void get_std_handle(rt::Context& c) {
    const uint32_t which = arg(c, 0);
    if (which < 0xFFFFFFF4u || which > 0xFFFFFFF6u) return fail(c, kErrorInvalidHandle, 4, kInvalid);
    ret(c, which == 0xFFFFFFF6u ? kStdIn : which == 0xFFFFFFF5u ? kStdOut : kStdErr, 4);
}
void get_file_time(rt::Context& c) {
    OpenFile* f = open_file_of(arg(c, 0));
    if (!f) return fail(c, kErrorInvalidHandle, 16);
    if (f->can_write) (void)f->settle();
    finish_closing(f->path);
    const uint64_t time = file_time_of(f->path);
    for (int i = 1; i <= 3; ++i)
        if (const uint32_t to = arg(c, i)) put64(c, to, time);
    ret(c, 1, 16);
}
void get_file_attributes(rt::Context& c) {
    const Parts p = split(text_at(c, arg(c, 0)));
    const auto found = find(p);
    if (!found) return fail(c, missing(p), 4, kInvalid);
    ret(c, found->directory ? kAttributeDirectory : kAttributeArchive, 4);
}
void delete_file(rt::Context& c) {
    if (const uint32_t error = delete_guest_file(text_at(c, arg(c, 0)))) return fail(c, error, 4);
    ret(c, 1, 4);
}
void copy_file(rt::Context& c) {
    const uint32_t error = copy_path(split(text_at(c, arg(c, 0))), split(text_at(c, arg(c, 1))), arg(c, 2) != 0);
    if (error) return fail(c, error, 12);
    ret(c, 1, 12);
}
// CopyFileExA(from, to, progress, data, cancel, flags): the progress routine hears of the start and of the end.
void copy_file_ex(rt::Context& c) {
    const Parts from = split(text_at(c, arg(c, 0))), to = split(text_at(c, arg(c, 1)));
    const uint32_t routine = arg(c, 2), data = arg(c, 3), cancel = arg(c, 4), flags = arg(c, 5);
    const auto source = find(from);
    if (!source) return fail(c, missing(from), 24);
    const uint64_t size = size_of(source->path);
    const uint32_t lo = uint32_t(size), hi = uint32_t(size >> 32);
    constexpr uint32_t kCancel = 1, kStop = 2, kQuiet = 3, kSwitch = 1;
    uint32_t says = cancel && ld32(c, cancel) ? kCancel : 0;
    if (routine && !says) says = call_guest(c, routine, {lo, hi, 0, 0, lo, hi, 0, 0, 1, kSwitch, 0, 0, data});
    if (says == kCancel || says == kStop) return fail(c, 1235, 24);  // ERROR_REQUEST_ABORTED
    if (const uint32_t error = copy_path(from, to, (flags & 1) != 0)) return fail(c, error, 24);
    if (routine && says != kQuiet) says = call_guest(c, routine, {lo, hi, lo, hi, lo, hi, lo, hi, 1, 0, 0, 0, data});
    if (says == kCancel) {
        remove_path(to);
        return fail(c, 1235, 24);
    }
    ret(c, 1, 24);
}
void create_directory(rt::Context& c) {
    const Parts p = split(text_at(c, arg(c, 0)));
    if (find(p)) return fail(c, kErrorAlreadyExists, 8);
    uint32_t error = 0;
    const fs::path path = own_path(p, &error);
    if (error) return fail(c, error, 8);
    std::error_code failed;
    fs::create_directory(path, failed);
    if (failed) return fail(c, kErrorAccessDenied, 8);
    written(path, p);
    changed(path);
    ret(c, 1, 8);
}
void get_current_directory(rt::Context& c) {
    if (arg(c, 0) <= g_directory.size()) return ret(c, uint32_t(g_directory.size() + 1), 8);
    put_text(c, arg(c, 1), g_directory);
    ret(c, uint32_t(g_directory.size()), 8);
}
void set_current_directory(rt::Context& c) {
    const std::string name(text_at(c, arg(c, 0)));
    const Parts p = split(name);
    const auto found = find(p);
    if (name.empty() || !found) return fail(c, name.empty() ? kErrorPathNotFound : missing(p), 4);
    if (!found->directory) return fail(c, kErrorDirectory, 4);
    g_directory = full_path(name);
    ret(c, 1, 4);
}
void get_full_path_name(rt::Context& c) {
    const std::string name(text_at(c, arg(c, 0)));
    const uint32_t size = arg(c, 1), out = arg(c, 2), part = arg(c, 3);
    if (name.empty()) return fail(c, kErrorInvalidName, 16);
    std::string full = full_path(name);
    if (is_slash(name.back()) && full.back() != '\\') full += '\\';
    if (full.size() >= size) return ret(c, uint32_t(full.size() + 1), 16);
    put_text(c, out, full);
    const size_t cut = full.rfind('\\');
    if (part) st32(c, part, cut + 1 < full.size() ? out + uint32_t(cut + 1) : 0);
    ret(c, uint32_t(full.size()), 16);
}
void get_temp_file_name(rt::Context& c) {
    const std::string folder = full_path(text_at(c, arg(c, 0)));
    const std::string prefix(text_at(c, arg(c, 1)).substr(0, 3));
    const auto there = find(split(folder));
    if (!there || !there->directory) return fail(c, kErrorDirectory, 16);
    const std::string base = folder + (folder.back() == '\\' ? "" : "\\") + prefix;
    uint32_t n = arg(c, 2) & 0xFFFF;
    std::string name = strf("%s%X.tmp", base.c_str(), n);
    if (!n) {
        n = tick_count() & 0xFFFF;
        for (uint32_t tries = 0;; ++tries) {
            if (tries == 0x10000) return fail(c, kErrorFileExists, 16);
            if (!(n = (n + 1) & 0xFFFF)) n = 1;
            name = strf("%s%X.tmp", base.c_str(), n);
            uint32_t error = 0;
            if (const uint32_t h = open_guest_file(name, false, true, Disposition::create_new, &error)) {
                close_open_file(h);
                break;
            }
            if (error != kErrorFileExists) return fail(c, error, 16);
        }
    }
    put_text(c, arg(c, 3), name);
    ret(c, n, 16);
}
void get_temp_path(rt::Context& c) {
    const std::string path = temp_path();
    if (arg(c, 0) <= path.size()) return ret(c, uint32_t(path.size() + 1), 8);
    put_text(c, arg(c, 1), path);
    ret(c, uint32_t(path.size()), 8);
}

// Files mapped into memory. The game maps its eight archives of 100 MB each when it starts, and reads from them all the
// time: these are the host's own mappings. A view of another file, or a small one, or one that may be written, is a
// copy, written back when it is unmapped if it was writable.
void create_file_mapping(rt::Context& c) {
    const uint32_t h = arg(c, 0), protect = arg(c, 2) & 0xFF;
    uint64_t size = arg(c, 4) | uint64_t(arg(c, 3)) << 32;
    const auto it = g_files.find(h);
    if (it == g_files.end()) {
        if (h == kInvalid) stop(c, "CreateFileMapping of the paging file isn't implemented");
        return fail(c, kErrorInvalidHandle, 24);
    }
    if (protect != 2 && protect != 4 && protect != 8) return fail(c, kErrorInvalidParameter, 24);
    OpenFile& f = *it->second;
    if (protect == 4 && !f.can_write) return fail(c, kErrorAccessDenied, 24);
    if (!size) size = f.size;
    if (!size) return fail(c, kErrorFileInvalid, 24);  // an empty file
    if (size > f.size) {
        if (protect != 4) return fail(c, kErrorNotEnoughMemory, 24);
        const uint64_t before = std::exchange(f.position, size);
        const bool good = f.end_here();
        f.position = before;
        if (!good) return fail(c, kErrorDiskFull, 24);
    }
    const uint32_t mapping = new_handle();
    g_mappings[mapping] = {it->second, size, protect == 4};
    set_last_error(c, 0);
    ret(c, mapping, 24);
}
void map_view_of_file(rt::Context& c) {
    const uint64_t offset = arg(c, 3) | uint64_t(arg(c, 2)) << 32;
    uint64_t size = arg(c, 4);
    const auto it = g_mappings.find(arg(c, 0));
    if (it == g_mappings.end()) return fail(c, kErrorInvalidHandle, 20);
    const Mapping& m = it->second;
    const bool writes = (arg(c, 1) & 2) != 0;  // FILE_MAP_WRITE
    if (writes && !m.writes) return fail(c, kErrorAccessDenied, 20);
    if (offset & 0xFFFF) return fail(c, 1132, 20);  // ERROR_MAPPED_ALIGNMENT
    if (offset >= m.size || offset + size > m.size) return fail(c, kErrorAccessDenied, 20);
    if (!size) size = m.size - offset;
    if (m.file->of_game && m.file->f && !(m.file->begins & 0xFFFF) && arg(c, 1) == 4 && size >= 0x100000 && size <= kViewsHi - kViewsLo) {  // FILE_MAP_READ alone
        if (const uint32_t view = map_guest_file(m.file->f, m.file->begins + offset, uint32_t(size))) {
            g_views[view] = {m.file, offset, uint32_t(size), false};
            return ret(c, view, 20);
        }
    }
    const uint32_t at = size > 0x7FFE0000u ? 0 : vm().reserve(0, uint32_t(size), 4, false);
    if (!at) return fail(c, kErrorNotEnoughMemory, 20);
    if (!vm().commit(at, uint32_t(size), 4)) {
        vm().release(at);
        return fail(c, kErrorNotEnoughMemory, 20);
    }
    const uint64_t before = std::exchange(m.file->position, offset);
    uint32_t done = 0;
    const bool good = m.file->read(c.mem + at, uint32_t(size), &done) && done == size;
    m.file->position = before;
    if (!good) {
        vm().release(at);
        return fail(c, kErrorFileInvalid, 20);
    }
    g_views[at] = {m.file, offset, uint32_t(size), writes};
    ret(c, at, 20);
}
bool store_view(const rt::Context& c, uint32_t at, const View& v) {
    if (!v.writes) return true;
    const uint64_t before = std::exchange(v.file->position, v.offset);
    uint32_t done = 0;
    const bool good = v.file->write(c.mem + at, v.size, &done);
    v.file->position = before;
    return good;
}
void unmap_view_of_file(rt::Context& c) {
    const uint32_t at = arg(c, 0);
    const auto it = g_views.find(at);
    if (it == g_views.end()) return fail(c, kErrorInvalidAddress, 4);
    const bool good = store_view(c, at, it->second);
    g_views.erase(it);
    if (!unmap_guest_file(at)) vm().release(at);
    if (!good) return fail(c, kErrorDiskFull, 4);
    ret(c, 1, 4);
}
void flush_view_of_file(rt::Context& c) {
    const auto it = g_views.find(arg(c, 0));
    if (it == g_views.end()) return fail(c, kErrorInvalidAddress, 8);
    ret(c, store_view(c, it->first, it->second), 8);
}

}  // namespace

// ------------------------------------------------------------ for the rest of the library
std::string full_path(std::string_view guest) {
    const Parts p = split(guest);
    if (!p.valid) return std::string(guest);
    if (p.names.empty()) return "C:\\";
    std::string out = "C:";
    for (const std::string& name : p.names) out += "\\" + name;
    return out;
}
std::string program_path() { return "C:\\" + std::string(kGameFolder) + "\\" + config().program; }
void set_save_hook(void (*hook)(rt::Context&)) { g_save_hook = hook; }
std::string documents_path() { return "C:\\" + std::string(kDocuments); }
std::string temp_path() { return "C:\\" + std::string(kTemp) + "\\"; }

fs::path host_file(std::string_view guest) {
    const auto found = find(split(guest));
    if (!found || found->directory) return {};
    finish_closing(found->path);
    return found->path;
}
fs::path host_file_for_writing(std::string_view guest, bool keep, uint32_t* error) {
    *error = 0;
    const Parts p = split(guest);
    const auto before = find(p);
    if (before && before->directory) return *error = kErrorAccessDenied, fs::path{};
    const fs::path path = own_path(p, error);
    if (*error) return {};
    finish_closing(path);
    if (keep && before && before->path != path && !copied(*before, path))
        return *error = kErrorDiskFull, fs::path{};
    written(path, p);
    return path;
}
uint32_t delete_guest_file(std::string_view guest) { return remove_path(split(guest)); }

uint32_t open_guest_file(std::string_view guest, bool read, bool write, Disposition how, uint32_t* error,
                         bool* existed) {
    *error = 0;
    const Parts p = split(guest);
    const auto found = guest.empty() ? std::nullopt : find(p);
    if (existed) *existed = found.has_value();
    const bool must_exist = how == Disposition::open_existing || how == Disposition::truncate_existing;
    if (found && found->directory)
        *error = kErrorAccessDenied;
    else if (found && how == Disposition::create_new)
        *error = kErrorFileExists;
    else if (!found && (must_exist || guest.empty()))
        *error = guest.empty() ? kErrorPathNotFound : missing(p);
    else if (how == Disposition::truncate_existing && !write)
        *error = kErrorAccessDenied;
    if (*error) return 0;
    const bool empty = how != Disposition::open_existing && (how != Disposition::open_always || !found);
    auto f = std::make_shared<OpenFile>();
    const bool save = is_save(p), wait = !place(p).in_game;
    if (write || empty) {
        f->path = host_file_for_writing(guest, !empty, error);
        if (*error) return 0;
        if (save && empty)
            f->save = std::exchange(f->path, platform::saves::being_written(f->path));
        else if (save)
            keep_save(f->path);
        // A save, and an .ini the game writes again as it starts. (A new one is there from now on, as the game sees.)
        f->whole_at_once = empty && write && (!f->save.empty() || (found && wait && f->path.extension() == ".ini"));
        if (!f->whole_at_once) f->f = open_waiting(f->path, empty ? "w+b" : "r+b", wait);
        if (!f->f && !f->whole_at_once) f->save.clear();
        changed(f->path.parent_path());
    } else {
        if (auto idle = take_idle(found->path, found->from)) {
            idle->can_read = read;
            const uint32_t handle = new_handle();
            g_files[handle] = std::move(idle);
            return handle;
        }
        const load_cost::Timed timed(load_cost::Part::open);
        f->path = found->path;
        const auto mod = place(p).in_game ? mod_file(place(p).key) : std::nullopt;
        const bool laid = mod && mod->path == f->path;
        f->of_game = laid || (in_folder(f->path, config().game) && !in_folder(f->path, config().user));
        f->begins = found->from;
        if (f->of_game) {
            if (f->memory = laid ? nullptr : small_files().kept(f->path, found->size); f->memory) {
                f->can_read = read, f->size = found->size;
                const uint32_t handle = new_handle();
                g_files[handle] = std::move(f);
                return handle;
            }
            if (!laid) read_neighbours(*found), read_archives(*found);
        } else if (g_closing && g_last_written.bytes && g_last_written.path == f->path) {
            f->memory = std::make_shared<const ReadAhead::Bytes>(g_last_written.bytes->begin(), g_last_written.bytes->end());
            f->can_read = read, f->size = f->memory->size();
            const uint32_t handle = new_handle();
            g_files[handle] = std::move(f);
            return handle;
        } else {
            finish_closing(f->path);
        }
        f->f = open_waiting(f->path, "rb", true);
        // (A drive that is away for a moment: from_host's reason.)
        std::error_code away;
        static bool given_up = false;
        for (int tries = 0; !f->f && !wait && !given_up && !fs::exists(f->path, away); ++tries) {
            if (tries == 20) given_up = true;
            f->f = open_waiting(f->path, "rb", true);
        }
        if (!f->f && save)
            platform::saves::tell("The save " + utf8_path(f->path.stem()) +
                                  " can't be read: another program holds it.");
        if (f->f) std::setvbuf(f->f, nullptr, _IONBF, 0);  // OpenFile has its own buffer
    }
    if (!f->f && !f->whole_at_once) return *error = kErrorAccessDenied, 0;
    f->can_read = read;
    f->can_write = write;
    if (!empty)
        for (const auto& [h, other] : g_files)
            if (other->can_write && other->path == f->path) (void)other->settle();
    f->size = empty ? 0 : f->of_game && found ? found->size : size_of(f->path);
    const uint32_t handle = new_handle();
    g_files[handle] = std::move(f);
    return handle;
}
bool is_open_file(uint32_t handle) { return open_file_of(handle) != nullptr; }
bool read_open_file(uint32_t handle, void* to, uint32_t bytes, uint32_t* done) {
    *done = 0;
    OpenFile* f = open_file_of(handle);
    return f && f->can_read && f->read(static_cast<uint8_t*>(to), bytes, done);
}
bool write_open_file(uint32_t handle, const void* from, uint32_t bytes, uint32_t* done) {
    *done = 0;
    OpenFile* f = open_file_of(handle);
    return f && f->can_write && f->write(static_cast<const uint8_t*>(from), bytes, done);
}
bool flush_open_file(uint32_t handle) {
    OpenFile* f = open_file_of(handle);
    return f && (!f->can_write || f->flush());
}
int64_t seek_open_file(uint32_t handle, int64_t by, int whence) {
    OpenFile* f = open_file_of(handle);
    if (!f) return -1;
    const int64_t to = by + int64_t(whence == 0 ? 0 : whence == 1 ? f->position : f->size);
    if (to < 0) return -1;
    f->position = uint64_t(to);
    return to;
}
int64_t open_file_size(uint32_t handle) {
    const OpenFile* f = open_file_of(handle);
    return f ? int64_t(f->size) : -1;
}
// The player's own copy only: a file of the game's is never deleted.
void delete_open_file_on_close(uint32_t handle) {
    OpenFile* f = open_file_of(handle);
    if (!f) return;
    f->delete_on_close = in_folder(f->path, config().user);
}
bool close_open_file(uint32_t handle, bool* written) {
    if (written) *written = true;
    const auto it = g_files.find(handle);
    if (it == g_files.end()) return false;
    if (handle == g_last_handle) g_last_file = nullptr;
    auto file = std::move(it->second);
    g_files.erase(it);
    if (written && file->can_write && file.use_count() == 1) *written = file->close();
    keep_idle(std::move(file));
    return true;
}
bool close_file_handle(uint32_t handle) { return close_open_file(handle) || g_mappings.erase(handle) > 0; }
std::string save_without_room() {
    write_kept_saves();
    const std::lock_guard lock(g_kept_mutex);
    return kept_saves().empty() ? std::string() : utf8_path(kept_saves().front().save.stem());
}
void finish_files() {
    // No map is changed: this also runs at a stop, whatever the game was in the middle of. A save it hadn't closed
    // stays beside its place and goes at the next start.
    for (const auto& [h, f] : g_files)
        if (f->can_write && f->save.empty()) (void)f->settle();
    // (Without the files' thread's lock, which a stopped thread may have; that thread itself may be the one that stopped.)
    for (int tries = 0; tries < 500 && !platform::file_writes().looks_idle(); ++tries)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    write_kept_saves();
}

void register_files() {
    std::error_code ignored;
    for (const char* folder : {"files", "documents", "temp", "drive"})
        fs::create_directories(config().user / folder, ignored);
    static constexpr Import kernel[] = {
        {"CreateFileA", create_file_a},
        {"CreateFileW", create_file_w},
        {"ReadFile", read_file},
        {"WriteFile", write_file},
        {"SetFilePointer", set_file_pointer},
        {"SetEndOfFile", set_end_of_file},
        {"FlushFileBuffers", flush_file_buffers},
        {"GetFileSize", get_file_size},
        {"GetFileType", get_file_type},
        {"GetStdHandle", get_std_handle},
        {"GetFileTime", get_file_time},
        {"GetFileAttributesA", get_file_attributes},
        {"DeleteFileA", delete_file},
        {"CopyFileA", copy_file},
        {"CopyFileExA", copy_file_ex},
        {"CreateDirectoryA", create_directory},
        {"GetCurrentDirectoryA", get_current_directory},
        {"SetCurrentDirectoryA", set_current_directory},
        {"GetFullPathNameA", get_full_path_name},
        {"GetTempFileNameA", get_temp_file_name},
        {"GetTempPathA", get_temp_path},
        {"FindFirstFileA", find_first},
        {"FindNextFileA", find_next},
        {"FindClose", find_close},
        {"CreateFileMappingA", create_file_mapping},
        {"MapViewOfFile", map_view_of_file},
        {"UnmapViewOfFile", unmap_view_of_file},
        {"FlushViewOfFile", flush_view_of_file},
    };
    register_imports("kernel32.dll", kernel);
}

}  // namespace qilin::host::win

void qilin::host::let_small_files_go() {
    if (win::g_small_files_begun) win::small_files().let_go();
}
