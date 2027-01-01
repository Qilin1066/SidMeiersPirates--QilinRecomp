// The player's mods: each a folder of its own in `mods` in the data folder, with whatever files in whatever folders, laid
// over the game's without changing them (host/win32_files.cpp). The game finds its files by their names alone and looks
// into `custom` before its own folders and archives, so a mod's file goes there; one the game has loose in its folder
// takes that one's place. A mod's archive (.fpk) is laid file by file, but for one with a name of the game's own.
//
// What is switched on, and in which order, stands in mods.txt in the data folder, the mod that wins first. The game
// reads its files as it starts: a change is for the next start.
//
// Runtime code: no std::format.
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace qilin::platform::mods {

// A file of a mod as the game sees it.
struct Laid {
    std::string name;  // as the mod spells it
    std::filesystem::path file;
    uint64_t at = 0, size = 0;  // the part of `file` it is (an archive's entry)
    uint64_t time = 0;          // a FILETIME
};
// By its path below the game's folder, lower case: "custom\\sea.dds", "assets\\bink\\intro.bik".
using Layer = std::map<std::string, Laid>;

enum class Kind : uint8_t { Picture, Sound, Model, Text, Film, Pack, Other };
inline constexpr size_t kKinds = 7;

struct Mod {
    std::string name;  // its folder's
    bool on = true;
    std::string title, version, author, about;  // from its mod.ini or mod.txt, where it has one
    std::filesystem::path readme;
    std::array<uint32_t, kKinds> kinds{};
    uint64_t bytes = 0;
    bool texts = false;                // it has a texts.txt (host/game_texts.hpp)
    std::vector<std::string> faults;   // what of it isn't used, and why: sentences for the player
    Layer files;
    std::vector<std::string> packs;    // the names of its texture replacements, as TexturePacks knows them
    // Set by arrange, among those switched on: the mods whose files win over this one's, by how many, and one of them.
    struct Lost {
        std::string to, example;
        uint32_t files = 0;
    };
    std::vector<Lost> lost;
};

std::filesystem::path folder(const std::filesystem::path& data);  // mods

// An archive of the game's kind: what is in it. Nothing, with why, where it is none or damaged.
struct Packed {
    std::string name;
    uint64_t time = 0, size = 0, at = 0;
};
std::optional<std::vector<Packed>> read_archive(const std::filesystem::path& file, std::string* why);

// The mods there are, in their order, each looked through. New ones come first and are on.
struct Found {
    std::vector<Mod> mods;
    bool paused = false;             // left out since a run with them stopped, until the player wants them again
    std::vector<std::string> loose;  // files that lie in `mods` itself, where they do nothing
};
Found look(const std::filesystem::path& data, const std::filesystem::path& game);
// Who wins over whom (Mod::lost), and the files of those that are on, as the game will see them.
Layer arrange(std::vector<Mod>& mods);
bool keep(const std::filesystem::path& data, const Found& all);

// ---- This run's.
// Whether the last run had mods and stopped: it left its mark, and a report since or no picture at all. Before the
// start's own mark is made.
bool stopped_with_mods(const std::filesystem::path& data);
// The mods for this run, before the game's first file. With `stopped` none, and paused from now on. A line for the
// player's banner, "" for nothing to say.
std::string begin(const std::filesystem::path& data, const std::filesystem::path& game, bool stopped);
void end_well();  // the game ended in order: these mods are known to work
const Layer& layer();                                       // this run's files
const std::vector<std::string>& running();                  // this run's mods, by name
const std::vector<std::filesystem::path>& texture_roots();  // folders with texture replacements, the one that wins first
const std::vector<std::filesystem::path>& text_files();     // their texts.txt, the same way
const std::filesystem::path& game_folder();                 // begin's

// ---- Taken in and taken away.
// A folder, a .zip or a single file the player dropped, copied to `mods` as a mod of its own: its name there. Nothing,
// with why, where there is nothing of a mod in it.
std::optional<std::string> take_in(const std::filesystem::path& data, const std::filesystem::path& from, std::string* why);
// Its folder moved to mods-removed, where it can be taken back from.
bool remove(const std::filesystem::path& data, const std::string& name);

}  // namespace qilin::platform::mods
