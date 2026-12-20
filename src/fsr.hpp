#pragma once

#include <filesystem>

namespace pirates {

// Opens Magpie with its own saved settings. Magpie controls scaling for each window.
void launch_magpie(const std::filesystem::path& magpie_exe);

}  // namespace pirates
