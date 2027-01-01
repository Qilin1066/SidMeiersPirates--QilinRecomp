// What the player does with the saves as a whole in the settings menu: a name and a note of their own for each, a copy, one
// taken away (and back). The names and notes stand in save-notes.txt in the data folder, beside which mods each save was
// made with (platform/mods.hpp); the game's own files hold none of it. What is taken away goes to save-bin.
//
// Runtime code: no std::format.
#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace qilin::platform::saves {

struct Note {
    std::string title, text;        // the player's own, UTF-8
    std::vector<std::string> mods;  // those on as it was last written
    bool operator==(const Note&) const = default;
};
using Notes = std::map<std::string, Note>;  // by the save's name, without the ending

// Any thread: each reads the file and writes it whole.
Notes notes_of(const std::filesystem::path& data);
bool keep_note(const std::filesystem::path& data, const std::string& save, const std::string& title, const std::string& text);
void made_with(const std::filesystem::path& data, const std::string& save, const std::vector<std::string>& mods);

// A copy beside it, "<name> (2)" and on, with its name and note. Its name; nothing where it can't be made.
std::optional<std::string> copy_save(const std::filesystem::path& data, const std::string& save);

// Taken away: moved to save-bin, out of the game's list. The newest first; "name" as it was.
struct Binned {
    std::filesystem::path file;
    std::string name, when;  // when it was taken away, "2027-01-01 20:15"
};
bool bin_save(const std::filesystem::path& data, const std::string& save);
std::vector<Binned> binned(const std::filesystem::path& data);
// Back in the game's list, under its name or, where that is taken, "<name> (2)". The name.
std::optional<std::string> unbin(const std::filesystem::path& data, const Binned& which);
bool empty_bin(const std::filesystem::path& data);

}  // namespace qilin::platform::saves
