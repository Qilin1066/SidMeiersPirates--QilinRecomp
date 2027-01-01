// The game's window, the player's input, the settings and the F1 menu, joined to the runtime: what the game knows as
// its window, its messages and its pointer (win32_window.hpp) is made here from platform::Window and GameInput, and
// each finished picture of Direct3D's comes through show_frame, the one place where frames are presented.
//
//   start_shell(options, &why);             // after register_all, before the game's entry
//   d3d9_options().configure = configure_presenter; ...   // run.cpp
//   stop_shell();                           // the run is over
//
// Everything runs on the main thread, which is the game's own.
#pragma once

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

#include "gfx/present.hpp"
#include "platform/settings.hpp"
#include "ui/game_hooks.hpp"
#include "win32_window.hpp"

namespace qilin::host {

struct ShellOptions {
    std::filesystem::path data;  // the player's folder: pirates.ini, window.txt
    bool window = true;          // false: nothing on any screen, and no sound (--headless)
    bool hidden = false;         // a window that is never shown, for tests: drawn to and presented all the same
    bool unseen = false;         // with hidden: a player is there all the same, who is the script (scripted_player.hpp)
    bool sound = true;
    std::optional<bool> fullscreen;  // in place of the settings'
    int gpu = -1;                    // a graphics card by its number, in place of the settings'
    std::string script;              // input_script.hpp
    std::filesystem::path shots;     // where the script's pictures go; empty: shots in the data folder
    std::string banner;              // a line for the player once the menu can show it
};
// The settings read (written with the defaults the first time), the window made and the hooks set. False, with why,
// where there is no window to be had or the script can't be read.
bool start_shell(const ShellOptions& options, std::string* why);
platform::Settings& shell_settings();
win::Size desktop_size();  // in pixels: of the screen the window is on, 1920 by 1080 without one

// How wide the window opens at a height: in the picture's shape, since on a wide screen a 4:3 window had the picture
// between broad black bars. Never narrower than 4:3, nor wider than three screens side by side.
inline uint32_t opening_width(float shape, uint32_t lines) {
    return uint32_t(float(lines) * std::clamp(shape, 4.0f / 3.0f, 4.0f));
}

// What the settings do in the game itself (ui/game_hooks.hpp): whoever can do one fills it in before the first frame.
// frame_rate is the shell's own unless it is set.
ui::GameHooks& game_hooks();

// For Direct3D (d3d9_game.hpp's D3D9Options has a place for each).
void configure_presenter(gfx::Config& config);
void presenter_made(gfx::Presenter& presenter);  // the first, and each after a lost device
void presenter_lost(gfx::Presenter& presenter);
bool wait_for_card(double seconds, const std::string& why);
// The frame in the window with the menu over it; the menu's own loop, the game standing still, while it is open; and
// the wait that gives the frame rate.
void show_frame(gfx::Presenter& presenter, const gfx::Frame& frame);
// The same in two parts, for a game that moves by steps: a picture between two of them, and the rest, once a step.
void show_between(gfx::Presenter& presenter, const gfx::Frame& frame);
void step_over(gfx::Presenter& presenter);
void show_direct3d_cursor(std::shared_ptr<const win::CursorImage> image);

// The window gone at once, the motors at rest, the menu's changes and the script's pictures written. Safe to call again.
void stop_shell();

}  // namespace qilin::host
