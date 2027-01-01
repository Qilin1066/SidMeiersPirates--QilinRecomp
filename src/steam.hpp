#pragma once

#include <filesystem>
#include <optional>

namespace pirates {

std::optional<std::filesystem::path> find_steam_install();
std::optional<std::filesystem::path> find_steam_install(const std::filesystem::path& location);
// A GOG copy: its registration, then the GOG installers' default folders.
std::optional<std::filesystem::path> find_gog_install();
// Steam's copy (app 3920), else GOG's.
std::optional<std::filesystem::path> find_installed_game();

}  // namespace pirates
