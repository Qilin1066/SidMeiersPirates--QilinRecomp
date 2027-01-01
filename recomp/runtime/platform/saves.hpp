// The player's saved games: what the game keeps in "My Games/Pirates" in the data folder's `documents`, one file a
// save (*.pirates_savegame), and the player's own flags and faces in Custom.
//
// Three things keep a save from being lost:
//  - a save is written beside its place and takes it once the game has closed it whole (put_in_place);
//  - the last five states of each save stay in save-history (keep_history; the settings menu puts one back,
//    earlier_saves.hpp);
//  - all of them are copied into one .zip at each start where they have changed (back_up), and on request.
//
// Runtime code: no std::format.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace qilin::platform::saves {

inline constexpr std::string_view kSaveEnding = ".pirates_savegame";
bool is_save(std::string_view file_name);
// What is wrong with a saved game of `size` bytes that begins with `start` (its first 512, or all): "" where nothing is.
// The game reads whatever is there: a file cut short loads with the rest of the world as it was before, and one of
// something else stops it.
std::string damage(std::string_view start, uint64_t size);
// What the game itself wrote at a save's beginning (its first 512 bytes), for its list, in UTF-8. Empty: nothing readable.
struct Title {
    std::string captain, place, date;  // "Anne Bonny", "in St. Kitts", "1 January, 1660"
};
Title title(std::string_view start);
// The saves in a game folder for the player to look at: the last played first.
struct Listed {
    std::string name;
    Title title;
    int64_t time = 0;
    std::string when;    // that, "2026-12-22 14:25" in the player's time
    std::string damage;  // "": whole
};
std::vector<Listed> listed(const std::filesystem::path& folder);
std::filesystem::path game_folder(const std::filesystem::path& data);  // documents/My Games/Pirates

struct File {
    std::string name;  // below the game's folder: "Port Royal.pirates_savegame", "Custom/...", UTF-8
    std::string bytes;
    int64_t time = 0;  // last written, seconds since 1970
};
struct Save {
    std::string name;  // without the ending
    uint64_t bytes = 0;
    int64_t time = 0;
};

// The saves and Custom's files in a game folder, sorted by name. False, with why, if one is there but can't be read:
// a copy without it would pass for whole. No such folder: none.
bool collect(const std::filesystem::path& folder, std::vector<File>& files, std::string* error);
std::vector<Save> list(const std::vector<File>& files);

// The files as a .zip and back. Only names of the game's own are taken, whatever else and
// whatever folder above them the archive holds; nothing for one that holds none, is damaged (every file's checksum
// is tested) or has a password.
std::string pack(const std::vector<File>& files);
std::optional<std::vector<File>> unpack(std::string_view archive, std::string* error);
// Any .zip whole: every file by its path there, those with a name no system takes left out.
std::optional<std::vector<File>> unzip(std::string_view archive, std::string* error);
// The saves in a file pack made, a save by itself, a folder of saves, or another data folder.
std::optional<std::vector<File>> open(const std::filesystem::path& source, std::string* error);

// The files put in place in `folder`, over the ones of the same names; others stay as they are. All or none: if one
// can't be written, those already written go back to what they were.
bool restore(const std::filesystem::path& folder, const std::vector<File>& files, std::string* error);

// ---- The history: save-history/<the save's place under documents>/1.bin (the newest) to 8.bin, of the last hours, days and weeks.
// Empty for a file that isn't under `data`'s documents.
std::filesystem::path history_of(const std::filesystem::path& data, const std::filesystem::path& save);
// The save as it is now kept there, before it is changed or deleted. True where there is nothing to keep.
bool keep_history(const std::filesystem::path& data, const std::filesystem::path& save);

// ---- A save being written.
std::filesystem::path being_written(const std::filesystem::path& save);  // the file beside it
// That file is whole and closed: the save's from now on, the one before in the history. Where another program holds
// the old one, the new one goes under a name of its own, and the player is told.
bool put_in_place(const std::filesystem::path& data, const std::filesystem::path& save);
// Saves that are damaged (a power cut, a disk's fault), each put back as the newest sound copy in the history or the
// backups has it; what was there stays beside it, as "<name>.damaged". Before the game runs; the player is told.
void mend(const std::filesystem::path& data);
// What a stopped run left half written. Only with the data folder's lock held. How many.
size_t remove_unfinished(const std::filesystem::path& data);

// ---- Words for the player while the game runs (the menu's banner), said in the log at once. Any thread.
void tell(std::string note);
std::vector<std::string> take_notes();

// ---- The backups: "pirates-saves-<date>-<time>.zip" in save-backups.
std::filesystem::path backup_folder(const std::filesystem::path& data);
struct Backup {
    std::filesystem::path file;
    std::string when;  // "2026-12-22 14:25"
};
std::vector<Backup> backups(const std::filesystem::path& folder);  // newest first
// A backup of `files` unless there are no saves in them or the newest one holds the same (then *made is empty and it
// is true). Past `keep` some go, never `spare`: of the days before the newest two thirds of `keep`, all but each
// day's last, then the oldest.
bool back_up(const std::filesystem::path& folder, const std::vector<File>& files, size_t keep,
             std::filesystem::path* made, std::string* error, const std::filesystem::path& spare = {});
inline constexpr size_t kKeepBackups = 30;

// The game's settings, its keys and the Hall of Champions are written in place, and a crash or a power cut then leaves
// an empty file: one damaged so is put back from the copy of the last start, and a sound one is copied. Before the game runs.
void look_after_game_files(const std::filesystem::path& data);

// ---- The original game's saves, which are only read.
// The folders under `documents`/My Games that hold some: the GOG and CD releases' ("Sid Meier's Pirates!"), and the
// one named after the installed game's folder (the game names it so).
std::vector<std::filesystem::path> original_folders(const std::filesystem::path& documents,
                                                    const std::filesystem::path& game);
// The documents folders a game run with Wine has on this Mac or Linux computer, where the original's saves are: of the
// prefix `game` is installed in, and of those under `home` that Wine itself, Proton, Heroic, Lutris and CrossOver make.
std::vector<std::filesystem::path> wine_documents(const std::filesystem::path& home, const std::filesystem::path& game);
// The saves and Custom's files there copied into `data`, but for those whose names are taken. How many saves.
std::optional<size_t> import_new(const std::filesystem::path& from, const std::filesystem::path& data,
                                 std::string* error);
// The same where a name is taken by another save: that one comes in as "<name> (2)" and on.
std::optional<size_t> import_beside(std::vector<File> files, const std::filesystem::path& data, std::string* error);

}  // namespace qilin::platform::saves
