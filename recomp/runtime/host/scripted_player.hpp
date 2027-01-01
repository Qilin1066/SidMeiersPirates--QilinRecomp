// The input script's player as the system has one (--unseen): keys, the mouse, typed text, the focus and a controller
// arrive as SDL's events for the window, and take the whole way a person's do. The window is never shown, and nothing
// of the desktop is touched: the events are only in this program's own queue, the controller is SDL's virtual one.
//
//   ScriptedPlayer hands(window);
//   hands.key(platform::press_named("Space"), true);
//   if (hands.plug(&why)) hands.hold(platform::kCtlA, true);
//
// On the thread that made the window.
#pragma once

#include <cstdint>
#include <deque>
#include <string>

#include "platform/settings.hpp"

struct SDL_Window;
struct SDL_Joystick;

namespace qilin::host {

class ScriptedPlayer {
public:
    explicit ScriptedPlayer(SDL_Window* window) : window_(window) {}
    ~ScriptedPlayer() { unplug(); }
    ScriptedPlayer(const ScriptedPlayer&) = delete;
    ScriptedPlayer& operator=(const ScriptedPlayer&) = delete;

    // A key, or the mouse's button or wheel, by its press (platform/game_input.hpp). A key that types something on a US
    // keyboard sends that too.
    void key(uint16_t press, bool down);
    void pointer(float x, float y);  // in the window's own units
    void text(const std::string& utf8);
    void focus(bool there);
    void close();
    // A controller plugged in and out, and its controls held or let go. Without one hold() does nothing.
    bool plug(std::string* why);
    void unplug();
    bool plugged() const { return pad_ != nullptr; }
    void hold(platform::Control control, bool down);

private:
    SDL_Window* window_;
    SDL_Joystick* pad_ = nullptr;
    uint32_t pad_id_ = 0;
    uint16_t modifiers_ = 0;
    uint32_t buttons_ = 0;
    float x_ = 0, y_ = 0;
    std::deque<std::string> typed_;  // (an event only points at its text)
};

}  // namespace qilin::host
