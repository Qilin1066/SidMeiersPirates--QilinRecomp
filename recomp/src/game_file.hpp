// The game's files on the player's disk, found whatever their names' case.
// Runtime code too: no std::format.
#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace qilin {

inline constexpr uintmax_t kMaxModuleBytes = 64u << 20;

// The whole of a program or library file (at most 64 MB).
std::expected<std::vector<uint8_t>, std::string> read_module_file(const std::filesystem::path& p);

// The file called `name` in `folder`, whatever its case; an empty path: none.
std::expected<std::filesystem::path, std::string> find_in_folder(const std::filesystem::path& folder, std::string_view name);

// The game's program from what the player or a command line names: the
// executable itself, the folder that holds it, or the one around that (an unpacked installer's, a library's), where no
// other folder in it has one.
std::expected<std::filesystem::path, std::string> find_executable(const std::filesystem::path& given);

}  // namespace qilin
