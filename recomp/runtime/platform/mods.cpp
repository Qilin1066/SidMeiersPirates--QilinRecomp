#include "mods.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <set>
#include <system_error>

#include "file_store.hpp"
#include "file_time.hpp"
#include "log.hpp"
#include "path.hpp"
#include "saves.hpp"
#include "settings.hpp"

namespace qilin::platform::mods {
namespace fs = std::filesystem;
namespace {

constexpr const char* kListFile = "mods.txt";
constexpr const char* kMark = "mods-running.txt";
constexpr const char* kRemoved = "mods-removed";
constexpr size_t kMostFiles = 50000;

uint64_t windows_time(fs::file_time_type t) { return uint64_t(unix_time(t).count() + 11644473600'000'000) * 10; }
std::string lower(std::string_view s) {
    std::string out(s);
    for (char& ch : out)
        if (ch >= 'A' && ch <= 'Z') ch = char(ch - 'A' + 'a');
    return out;
}
std::string ending(std::string_view name) {
    const size_t dot = name.rfind('.');
    return dot == std::string_view::npos ? std::string() : lower(name.substr(dot + 1));
}
std::string stem(std::string_view name) { return std::string(name.substr(0, std::min(name.rfind('.'), name.size()))); }
template <class... T>
bool one_of(std::string_view word, T... of) {
    return ((word == of) || ...);
}
std::string trimmed(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return std::string(s);
}
// What systems put beside the player's files.
bool of_system(const std::string& name) {
    const std::string l = lower(name);
    return l.starts_with(".") || one_of(l, "thumbs.db", "desktop.ini", "__macosx");
}
Kind kind_of(const std::string& end) {
    if (one_of(end, "dds", "tga", "bmp", "pcx", "jpg")) return Kind::Picture;
    if (one_of(end, "wav", "mp3", "flac")) return Kind::Sound;
    if (one_of(end, "nif", "kf", "kfm")) return Kind::Model;
    if (one_of(end, "txt", "ini", "str", "xml", "csv")) return Kind::Text;
    return end == "bik" ? Kind::Film : Kind::Other;
}
// "640x480_0123456789abcdef.png": a texture replacement's name (host/texture_packs.cpp, pack_hash).
bool pack_file(const std::string& name) {
    const std::string l = lower(name);
    if (!l.ends_with(".png") && !l.ends_with(".dds")) return false;
    const size_t x = l.find('x'), line = l.find('_');
    if (x == 0 || x > 5 || line == std::string::npos || line <= x + 1 || line > x + 6 || l.size() - line != 21) return false;
    const auto all = [&](size_t from, size_t to, const char* of) { return l.find_first_not_of(of, from) >= to; };
    return all(0, x, "0123456789") && all(x + 1, line, "0123456789") && all(line + 1, line + 17, "0123456789abcdef");
}

// ---- What the game has: the names in its archives, and its loose files with the folders they lie in.
struct Game {
    std::set<std::string> packed;                 // lower case
    std::set<std::string> archives;
    std::multimap<std::string, std::string> loose;  // name -> path below the game's folder, both lower case
};
std::string below(const fs::path& file, const fs::path& root) {
    std::string path = lower(utf8_path(file.lexically_relative(root)));
    std::ranges::replace(path, '/', '\\');
    return path;
}
const Game& of_game(const fs::path& folder) {
    static auto& known = *new std::map<fs::path, Game>;
    const auto [it, first] = known.try_emplace(folder);
    Game& g = it->second;
    if (!first || folder.empty()) return g;
    std::error_code ec;
    const fs::path assets = existing_any_case(folder / "Assets");
    for (fs::recursive_directory_iterator at(assets, fs::directory_options::skip_permission_denied, ec), end; !ec && at != end; at.increment(ec)) {
        std::error_code entry;
        if (!at->is_regular_file(entry)) continue;
        const std::string name = lower(utf8_path(at->path().filename()));
        if (name.ends_with(".fpk")) {
            g.archives.insert(name);
            if (const auto files = read_archive(at->path(), nullptr))
                for (const Packed& p : *files) g.packed.insert(lower(p.name));
        } else {
            g.loose.emplace(name, "assets\\" + below(at->path(), assets));
        }
    }
    return g;
}
// Where a loose file of the game's with that name lies: where there are several, the one whose folders are the mod's.
std::string loose_place(const Game& g, const std::string& name, const std::string& path) {
    const auto [from, to] = g.loose.equal_range(name);
    std::string best;
    size_t longest = 0;
    for (auto it = from; it != to; ++it) {
        const std::string& there = it->second;
        size_t same = 0;
        while (same < there.size() && same < path.size() && there[there.size() - 1 - same] == path[path.size() - 1 - same]) ++same;
        if (std::distance(from, to) == 1 || same > longest) best = there, longest = same;
    }
    return best;
}

// Why the game couldn't use the file, "" where nothing is seen to be wrong.
std::string fault_of(const fs::path& file, const std::string& end, uint64_t size) {
    if (!size) return "it is empty";
    if (!one_of(end, "dds", "bik", "nif", "wav")) return {};
    char head[128] = {};
    std::FILE* const f = open_file(file, "rb");
    if (!f) return "it can't be read";
    const size_t n = std::fread(head, 1, sizeof head, f);
    std::fclose(f);
    const std::string_view start(head, n);
    if (end == "dds") {
        if (n < sizeof head || !start.starts_with("DDS ")) return "it isn't a DDS picture";
        if (start.substr(84, 4) == "DX10") return "its DDS format is newer than the game: save it as DXT1, DXT3 or DXT5";
    }
    if (end == "bik" && !start.starts_with("BIK")) return "it isn't a Bink film";
    if (end == "nif" && !start.starts_with("NetImmerse") && !start.starts_with("Gamebryo")) return "it isn't a model of the game's engine";
    if (end == "wav" && !start.starts_with("RIFF")) return "it isn't a WAV sound";
    return {};
}

void read_about(const fs::path& file, Mod& mod) {
    std::string text;
    if (!read_file(file, text) || text.size() > 65536) return;
    text = normalized_text(text);
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find('\n', at), text.size());
        const std::string_view line = std::string_view(text).substr(at, end - at);
        at = end + 1;
        const size_t equals = line.find('=');
        if (equals == std::string_view::npos) continue;
        const std::string key = lower(trimmed(line.substr(0, equals)));
        std::string value = trimmed(line.substr(equals + 1));
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"') value = value.substr(1, value.size() - 2);
        if (value.size() > 400) continue;
        if (one_of(key, "name", "title")) mod.title = value;
        else if (key == "version") mod.version = value;
        else if (one_of(key, "author", "authors")) mod.author = value;
        else if (one_of(key, "description", "about")) mod.about = value;
    }
}

Mod look_at(const fs::path& root, const Game& game) {
    Mod mod;
    mod.name = utf8_path(root.filename());
    const auto fault = [&](std::string text) {
        if (mod.faults.size() < 20 && std::ranges::find(mod.faults, text) == mod.faults.end()) mod.faults.push_back(std::move(text));
    };
    const auto lay = [&](const std::string& key, Laid file) {
        const std::string name = file.name;
        const auto [it, first] = mod.files.emplace(key, std::move(file));
        if (first) ++mod.kinds[size_t(kind_of(ending(name)))];
        else fault(name + " is in it twice: only the first is used");
    };
    std::vector<fs::path> files;
    std::error_code ec;
    fs::recursive_directory_iterator at(long_folder(root), fs::directory_options::skip_permission_denied, ec);
    for (const fs::recursive_directory_iterator end; !ec && at != end; at.increment(ec)) {
        std::error_code entry;
        if (of_system(utf8_path(at->path().filename()))) {
            if (at->is_directory(entry)) at.disable_recursion_pending();
            continue;
        }
        if (at->is_regular_file(entry)) files.push_back(at->path());
        if (files.size() > kMostFiles) {
            fault("it has more than " + std::to_string(kMostFiles) + " files: the rest isn't used");
            break;
        }
    }
    if (ec) fault("a part of it can't be read (" + ec.message() + ")");
    std::ranges::sort(files);
    std::set<std::string> endings;
    for (const fs::path& file : files) {
        const std::string name = utf8_path(file.filename()), key = lower(name), end = ending(name);
        std::error_code entry;
        const uint64_t size = fs::file_size(file, entry);
        if (!entry) mod.bytes += size;
        if (one_of(key, "mod.ini", "mod.txt", "modinfo.ini")) {
            read_about(file, mod);
            continue;
        }
        if (key == "texts.txt") {
            mod.texts = true;
            continue;
        }
        if (mod.readme.empty() && one_of(end, "txt", "md") && (key.contains("readme") || key.contains("read me") || key.contains("liesmich") || key.contains("lisez"))) {
            mod.readme = file;
            continue;
        }
        if (pack_file(name)) {
            mod.packs.push_back(stem(key));
            ++mod.kinds[size_t(Kind::Pack)];
            continue;
        }
        if (one_of(end, "zip", "7z", "rar")) {
            fault(name + " is still packed: unpack it into the mod's folder");
            continue;
        }
        if (one_of(end, "exe", "dll", "asi", "bat", "cmd", "msi", "reg")) {
            fault(name + " is a program for the original game: it isn't run here");
            continue;
        }
        if (key.ends_with(saves::kSaveEnding)) {
            fault(name + " is a saved game: drop it on the game's window instead");
            continue;
        }
        if (std::ranges::any_of(name, [](char ch) { return uint8_t(ch) >= 0x80 || uint8_t(ch) < 0x20; })) {
            fault(name + " has letters in its name that the game can't look for");
            continue;
        }
        const std::string in_place = loose_place(game, key, below(file, long_folder(root)));
        const bool known = !in_place.empty() || game.packed.contains(key);
        const uint64_t time = [&] {
            const auto t = fs::last_write_time(file, entry);
            return entry ? uint64_t(0) : windows_time(t);
        }();
        if (end == "fpk") {
            std::string why;
            const auto packed = read_archive(file, &why);
            if (!packed) fault(name + " can't be used: " + why);
            else if (game.archives.contains(key)) lay("assets\\" + key, {name, file, 0, size, time});
            else
                for (const Packed& p : *packed)
                    if (!one_of(ending(p.name), "exe", "dll")) lay("custom\\" + lower(p.name), {p.name, file, p.at, p.size, p.time});
            continue;
        }
        // (What only comes with a mod: its words, a picture of it, its sources.)
        const bool use = known || one_of(end, "dds", "tga", "bmp", "pcx", "nif", "kf", "kfm", "wav", "mp3", "flac", "dta", "fnt", "str", "bhi");
        if (!use) {
            if (end == "png" && (game.packed.contains(stem(key) + ".dds") || game.packed.contains(stem(key) + ".tga")))
                fault(name + " isn't used: the game reads this picture as " + (game.packed.contains(stem(key) + ".dds") ? "DDS" : "TGA"));
            else if (one_of(end, "ogg", "m4a", "wma", "opus"))
                fault(name + " isn't used: sounds are WAV, MP3 or FLAC");
            continue;
        }
        if (const std::string why = fault_of(file, end, size); !why.empty()) {
            fault(name + " isn't used: " + why);
            continue;
        }
        lay(in_place.empty() ? "custom\\" + key : in_place, {name, file, 0, size, time});
    }
    if (mod.files.empty() && mod.packs.empty() && !mod.texts && mod.faults.empty()) fault("there is nothing in it that the game uses");
    return mod;
}

// ---- mods.txt
struct Kept {
    std::vector<std::pair<std::string, bool>> order;
    std::vector<std::string> good;  // those of the last run that ended well
    bool paused = false;
};
Kept read_list(const fs::path& data) {
    Kept kept;
    std::string text;
    if (!read_file_waiting(data / kListFile, text)) return kept;
    text = normalized_text(text);
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find('\n', at), text.size());
        const std::string line = trimmed(std::string_view(text).substr(at, end - at));
        at = end + 1;
        if (line == "paused") kept.paused = true;
        else if (line.starts_with("good ")) kept.good.push_back(trimmed(std::string_view(line).substr(5)));
        else if (line.starts_with("on ")) kept.order.emplace_back(trimmed(std::string_view(line).substr(3)), true);
        else if (line.starts_with("off ")) kept.order.emplace_back(trimmed(std::string_view(line).substr(4)), false);
    }
    return kept;
}
bool write_list(const fs::path& data, const Kept& kept) {
    std::string text = "; The mods in the folder mods, the one that wins first. Changed in the settings menu (F1).\n";
    if (kept.paused) text += "paused\n";
    for (const auto& [name, on] : kept.order) text += (on ? "on " : "off ") + name + "\n";
    for (const std::string& name : kept.good) text += "good " + name + "\n";
    return atomic_write(data / kListFile, text);
}

struct Run {
    fs::path data, game;
    Layer layer;
    std::vector<std::string> names;
    std::vector<fs::path> textures, texts;
};
Run& run() {
    static auto& r = *new Run;  // (asked for as the process ends)
    return r;
}

std::string listed(const std::vector<std::string>& names, size_t most = 3) {
    std::string out;
    for (size_t k = 0; k < names.size() && k < most; ++k) out += (k ? ", " : "") + names[k];
    return names.size() > most ? out + "..." : out;
}

fs::path free_name(const fs::path& folder, const std::string& name) {
    std::error_code ec;
    fs::path to = folder / native_path(name);
    for (int n = 2; fs::exists(existing_any_case(to), ec); ++n) to = folder / native_path(name + " (" + std::to_string(n) + ")");
    return to;
}
}  // namespace

fs::path folder(const fs::path& data) { return data / "mods"; }

std::optional<std::vector<Packed>> read_archive(const fs::path& file, std::string* why) {
    const auto fail = [&](const char* text) {
        if (why) *why = text;
        return std::nullopt;
    };
    std::error_code ec;
    const uint64_t whole = fs::file_size(file, ec);
    std::FILE* const f = ec ? nullptr : open_file(file, "rb");
    if (!f) return fail("it can't be read");
    struct Close {
        std::FILE* f;
        ~Close() { std::fclose(f); }
    } const close{f};
    std::setvbuf(f, nullptr, _IOFBF, 1 << 16);
    bool good = true;
    const auto number = [&] {
        uint8_t b[4] = {};
        good = good && std::fread(b, 1, 4, f) == 4;
        return uint32_t(b[0]) | uint32_t(b[1]) << 8 | uint32_t(b[2]) << 16 | uint32_t(b[3]) << 24;
    };
    const uint32_t version = number(), count = number();
    if (!good || version > 2 || count > 200000 || uint64_t(count) * 24 > whole) return fail("it isn't an archive of this game");
    std::vector<Packed> out;
    out.reserve(count);
    for (uint32_t k = 0; k < count; ++k) {
        const uint32_t length = number();
        if (!good || !length || length > 260) return fail("its list of files is damaged");
        Packed p;
        char name[264] = {};
        const size_t with_rest = (size_t(length) + 3) / 4 * 4;
        if (std::fread(name, 1, with_rest, f) != with_rest) return fail("it is cut short");
        for (uint32_t i = 0; i < length; ++i) p.name += char(uint8_t(name[i]) - 1);
        p.time = number();
        p.time |= uint64_t(number()) << 32;
        p.size = number(), p.at = number();
        if (!good || p.at > whole || whole - p.at < p.size) return fail("it is cut short");
        // (A path in it: the game goes by the name alone.)
        if (const size_t cut = p.name.find_last_of("\\/"); cut != std::string::npos) p.name.erase(0, cut + 1);
        if (p.name.empty() || std::ranges::any_of(p.name, [](char ch) { return uint8_t(ch) < 0x20 || uint8_t(ch) >= 0x80; })) return fail("its list of files is damaged");
        out.push_back(std::move(p));
    }
    return out;
}

Found look(const fs::path& data, const fs::path& game) {
    Found found;
    std::vector<fs::path> folders;
    std::error_code ec;
    for (fs::directory_iterator it(folder(data), ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entry;
        const std::string name = utf8_path(it->path().filename());
        if (of_system(name)) continue;
        if (it->is_directory(entry)) folders.push_back(it->path());
        else found.loose.push_back(name);
    }
    if (folders.empty()) return found;
    const Kept kept = read_list(data);
    found.paused = kept.paused;
    std::ranges::sort(folders);
    std::vector<Mod> known(kept.order.size());
    for (const fs::path& each : folders) {
        Mod mod = look_at(each, of_game(game));
        const auto it = std::ranges::find(kept.order, mod.name, &std::pair<std::string, bool>::first);
        if (it == kept.order.end()) found.mods.push_back(std::move(mod));
        else mod.on = it->second, known[size_t(it - kept.order.begin())] = std::move(mod);
    }
    for (Mod& mod : known)
        if (!mod.name.empty()) found.mods.push_back(std::move(mod));
    (void)arrange(found.mods);
    return found;
}

Layer arrange(std::vector<Mod>& mods) {
    Layer all;
    std::map<std::string, const Mod*> owner;
    for (Mod& mod : mods) {
        mod.lost.clear();
        if (!mod.on) continue;
        const auto take = [&](const std::string& key, const std::string& name) {
            const auto [it, first] = owner.try_emplace(key, &mod);
            if (first || it->second == &mod) return first;
            auto lost = std::ranges::find(mod.lost, it->second->name, &Mod::Lost::to);
            if (lost == mod.lost.end()) lost = mod.lost.insert(lost, {it->second->name, name, 0});
            ++lost->files;
            return false;
        };
        for (const auto& [key, file] : mod.files)
            if (take(key, file.name)) all.emplace(key, file);
        for (const std::string& name : mod.packs) (void)take("pack:" + name, name + ".png");
    }
    return all;
}

bool keep(const fs::path& data, const Found& all) {
    Kept kept = read_list(data);
    kept.order.clear();
    kept.paused = all.paused;
    for (const Mod& mod : all.mods) kept.order.emplace_back(mod.name, mod.on);
    return write_list(data, kept);
}

bool stopped_with_mods(const fs::path& data) {
    std::error_code ec;
    const auto began = fs::last_write_time(data / kMark, ec);
    if (ec) return false;
    if (fs::exists(data / "starting.txt", ec)) return true;  // (never a picture: start_up.cpp)
    const auto report = fs::last_write_time(data / "crash-report.txt", ec);
    return !ec && report >= began;
}

std::string begin(const fs::path& data, const fs::path& game, bool stopped) {
    Run& r = run();
    r = {};
    r.data = data, r.game = game;
    std::error_code ec;
    fs::remove(data / kMark, ec);
    Found found = look(data, game);
    std::erase_if(found.mods, [](const Mod& mod) { return !mod.on; });
    if (found.mods.empty()) return {};
    if (stopped && !found.paused) {
        Kept kept = read_list(data);
        kept.paused = true;
        // What the run before this one hadn't is what to look at first.
        std::vector<std::string> fresh;
        for (const Mod& mod : found.mods)
            if (std::ranges::find(kept.good, mod.name) == kept.good.end()) fresh.push_back(mod.name);
        (void)write_list(data, kept);
        const std::string first = "The last run stopped, and it had mods: this one is without them.";
        if (fresh.empty() || (kept.good.empty() && fresh.size() > 1)) return first + " The Mods page switches them on again.";
        return first + " New since it last went well: " + listed(fresh) + ".";
    }
    if (found.paused) {
        log_out("qilin_run: the mods are paused since a run with them stopped\n");
        return {};
    }
    r.layer = arrange(found.mods);
    for (const Mod& mod : found.mods) {
        r.names.push_back(mod.name);
        const fs::path root = folder(data) / native_path(mod.name);
        if (!mod.packs.empty()) r.textures.push_back(root);
        if (mod.texts) {
            std::error_code at;
            for (fs::recursive_directory_iterator it(long_folder(root), at), end; !at && it != end; it.increment(at))
                if (lower(utf8_path(it->path().filename())) == "texts.txt") {
                    r.texts.push_back(it->path());
                    break;
                }
        }
        log_out("qilin_run: mod %s: %zu files, %zu textures\n", mod.name.c_str(), mod.files.size(), mod.packs.size());
        for (const std::string& fault : mod.faults) log_out("qilin_run: mod %s: %s\n", mod.name.c_str(), fault.c_str());
    }
    (void)atomic_write(data / kMark, "This run has mods.\n");
    return {};
}

void end_well() {
    Run& r = run();
    if (r.data.empty() || r.names.empty()) return;
    std::error_code ec;
    fs::remove(r.data / kMark, ec);
    Kept kept = read_list(r.data);
    if (kept.good == r.names) return;
    kept.good = r.names;
    (void)write_list(r.data, kept);
}
const Layer& layer() { return run().layer; }
const std::vector<std::string>& running() { return run().names; }
const std::vector<fs::path>& texture_roots() { return run().textures; }
const std::vector<fs::path>& text_files() { return run().texts; }
const fs::path& game_folder() { return run().game; }

std::optional<std::string> take_in(const fs::path& data, const fs::path& from, std::string* why) {
    const auto fail = [&](std::string text) {
        if (why) *why = std::move(text);
        return std::nullopt;
    };
    const std::string file = utf8_path(from.filename()), end = ending(file);
    std::error_code ec;
    const bool whole = fs::is_directory(from, ec);
    if (!whole && one_of(end, "7z", "rar")) return fail("unpack it first, and drop the folder");
    const auto nothing = [](const Mod& mod) { return mod.files.empty() && mod.packs.empty() && !mod.texts; };
    const auto because = [](const Mod& mod) { return mod.faults.empty() ? std::string("there is nothing in it that the game uses") : mod.faults.front(); };
    if (whole)  // (before anything is copied: it may be any folder)
        if (const Mod seen = look_at(from, of_game(run().game)); nothing(seen)) return fail(because(seen));
    const fs::path work = folder(data) / ".taking";  // (passed over by look: its name begins with a dot)
    fs::remove_all(work, ec);
    fs::create_directories(work, ec);
    if (ec) return fail("the folder mods can't be written to");
    const auto away = [&] {
        std::error_code gone;
        fs::remove_all(work, gone);
    };
    if (whole) {
        fs::copy(from, work, fs::copy_options::recursive, ec);
    } else if (end == "zip") {
        std::string bytes, problem;
        if (!read_file(from, bytes)) return away(), fail("it can't be read");
        const auto files = saves::unzip(bytes, &problem);
        if (!files) return away(), fail(problem);
        for (const saves::File& f : *files) {
            const fs::path to = long_folder(work) / native_path(f.name);
            fs::create_directories(to.parent_path(), ec);
            if (!atomic_write(to, f.bytes)) return away(), fail("it can't be unpacked: is the disk full?");
        }
    } else {
        fs::copy_file(from, work / from.filename(), ec);
    }
    if (ec) return away(), fail("it can't be copied (" + ec.message() + ")");
    const Mod seen = look_at(work, of_game(run().game));
    if (nothing(seen)) return away(), fail(because(seen));
    std::string name = whole ? file : stem(file);
    while (!name.empty() && (name.back() == '.' || name.back() == ' ')) name.pop_back();
    const fs::path to = free_name(folder(data), name.empty() ? "Mod" : name);
    fs::rename(work, to, ec);
    if (ec) return away(), fail("the folder mods can't be written to");
    return utf8_path(to.filename());
}

bool remove(const fs::path& data, const std::string& name) {
    std::error_code ec;
    fs::create_directories(data / kRemoved, ec);
    fs::rename(folder(data) / native_path(name), free_name(data / kRemoved, name), ec);
    return !ec;
}

}  // namespace qilin::platform::mods
