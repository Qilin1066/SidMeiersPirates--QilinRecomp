#pragma once

#include <filesystem>

namespace pirates {

void install_dxvk(const std::filesystem::path& game_directory,
                  const std::filesystem::path& dxvk_dll);
void remove_dxvk(const std::filesystem::path& game_directory,
                 const std::filesystem::path& dxvk_dll);
bool is_dxvk_installed(const std::filesystem::path& game_directory);

} // namespace pirates
