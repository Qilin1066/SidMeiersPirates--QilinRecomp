// The player's data folder before and around the game: this run's alone, its saves looked after, the original game's
// taken in once, the saves' commands of the command line, and the reports of a run that stopped.
#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace qilin::host {

// In the log, and with `box` in a message of the system's.
void tell_player(const std::string& text, bool box);

// The folder for this run alone: two copies of the game would write over each other's saves and settings. Taken, the
// player told, while another has it; Shown: that one was brought to the front. What a stopped run left half
// written goes. Whether anything can be written there is looked at meanwhile.
enum class Claim : unsigned char { Ours, Taken, Shown };
Claim claim_data_folder(const std::filesystem::path& data, bool box);
// Waits for that, and tells the player if nothing can.
void tell_if_unwritable(bool box);

// Saving will soon fail for want of room on the data folder's disk: a line for the menu's banner; "": there is enough.
std::string little_space(const std::filesystem::path& data);

// A file or folder the player dropped on the window: its saves (one by itself, a .zip with some, a folder) put beside the
// ones there are, which stay as they are (another save of a name there is "<name> (2)"). What to tell the player.
std::string take_in_dropped(const std::filesystem::path& data, const std::filesystem::path& from);

// With the folder claimed and before the game runs: an earlier save asked for in the settings menu put back, and the
// saves copied into save-backups if they have changed.
void look_after_saves(const std::filesystem::path& data, bool box);

// The first start of a player who has the original game's saves on this computer: asked once whether to copy them.
// The original's folder is only read. `documents`: where it is looked for, in place of the player's own (the tests).
void offer_original_saves(const std::filesystem::path& data, const std::filesystem::path& game,
                          const std::filesystem::path& documents = {});

// --list-saves, --export-saves FILE.zip, --import-saves [FILE or FOLDER], --restore-saves N: done without the game.
// Import without a value takes the original game's. Returns the exit code.
struct SavesCommand {
    enum class What { None, List, Export, Import, Restore } what = What::None;
    std::string value;
};
int run_saves_command(const SavesCommand& command, const std::filesystem::path& data,
                      const std::filesystem::path& game);

// ---- A run that stops. From now on the report of a crash, and with `box` a message and the report of any other
// stop, are kept in the data folder as crash-report.txt; what the last run left is said (returned: a line for the
// menu's banner, "" if nothing).
std::string watch_for_stops(const std::filesystem::path& data, bool box);

}  // namespace qilin::host
