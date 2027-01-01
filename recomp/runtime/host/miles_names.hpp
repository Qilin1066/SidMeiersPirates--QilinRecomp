// Which of the game's files a sound comes from, and what that tells: its kind (mixer::Kind), for the volumes, and what it
// is in a few words, for a player who doesn't hear it. Most sounds reach the library as memory without a name: the first
// bytes of each sound file are remembered as the game reads it. On the game's threads.
#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "miles_mixer.hpp"

namespace qilin::host::win::sounds {

struct About {
    mixer::Kind kind = mixer::Kind::plain;
    const char* words = nullptr;  // in English, of the menu's phrases; null: nothing worth saying
};

inline constexpr size_t kFirst = 512;  // bytes a file is known by
bool is_sound(const std::filesystem::path& file);
void file_read(const std::filesystem::path& file, std::span<const uint8_t> first);  // from its beginning, as far as it was read
About about(std::span<const uint8_t> file);  // one in memory
About about(std::string_view name);          // by its path

bool of_a_port(std::string_view name);        // a piece of music the game plays in its ports

// What is heard now, the oldest first.
struct Caption {
    const char* words = nullptr;
    int side = 0;        // -1 left, 0 the middle, 1 right
    uint32_t count = 1;  // so often in a row
};
void want_captions(bool on);
bool heard(const About& sound, float left, float right);  // it plays, so loud on each side; false: too quiet to hear
std::vector<Caption> captions();

}  // namespace qilin::host::win::sounds
