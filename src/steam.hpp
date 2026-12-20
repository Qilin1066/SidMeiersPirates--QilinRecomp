#pragma once

#include <filesystem>
#include <optional>

namespace pirates {

std::optional<std::filesystem::path> find_steam_install();
std::optional<std::filesystem::path> find_steam_install(const std::filesystem::path& location);

}  // namespace pirates
