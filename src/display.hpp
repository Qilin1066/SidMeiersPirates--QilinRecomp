#pragma once

#include <windows.h>

#include <compare>
#include <filesystem>
#include <optional>
#include <vector>

namespace pirates {

struct Resolution {
    unsigned width{};
    unsigned height{};

    auto operator<=>(const Resolution&) const = default;
};

struct DisplayModes {
    Resolution current;
    std::optional<Resolution> native;
    std::vector<Resolution> supported;
};

DisplayModes display_modes(HWND window);

struct GameDisplaySettings {
    std::optional<Resolution> resolution;
    std::optional<bool> fullscreen;
};

std::filesystem::path default_game_config(const std::filesystem::path& game_executable = {});
GameDisplaySettings read_game_display_settings(const std::filesystem::path& path);
void write_game_display_settings(const std::filesystem::path& path,
                                 const GameDisplaySettings& settings);

}
