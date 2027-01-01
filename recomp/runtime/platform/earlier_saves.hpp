// The game's saves as they were earlier, from the history the runtime keeps of each (save-history/<the save's place
// under documents>/1.bin to 5.bin, saves.hpp: its contents before each of its last five changes, dated with the
// moment of the change). The settings menu lists the moments; the one the player picks is put back as the game next
// starts.
//
// Runtime code: no std::format.
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace qilin::platform {

struct EarlierSave {
    std::string file;    // the save's own, under documents: "My Games/Pirates/<name>.pirates_savegame"
    std::string name;    // as the player gave it in the game
    int64_t before = 0;  // seconds since 1970: the save as it was until then
    std::string when;    // that, "2026-12-22 14:25" in the player's time
    std::string where = {};  // the place and the date in the game then, "in St. Kitts, 1 January, 1660"; empty: not known
    bool operator==(const EarlierSave& o) const { return file == o.file && before == o.before; }
};
// Newest first within each save.
std::vector<EarlierSave> earlier_saves(const std::filesystem::path& data);

// That save's path under documents, and its bytes as they were. Nothing where the copy can't be read or isn't kept
// any more, with why.
std::optional<std::pair<std::filesystem::path, std::string>> earlier_file(const std::filesystem::path& data,
                                                                          const EarlierSave& at, std::string* why);
// At the start, the data folder this run's alone: what was asked for is done, the save as it is now kept first. True: one was put back.
bool put_earlier_back(const std::filesystem::path& data);

// What the next start puts back: one line in restore-save.txt of the data folder.
bool ask_restore(const std::filesystem::path& data, const EarlierSave& at);
void cancel_restore(const std::filesystem::path& data);
std::optional<EarlierSave> restore_asked(const std::filesystem::path& data);

}  // namespace qilin::platform
