// The seam between the game's window, as it knows it through user32, and the host's (platform::Window and Input).
//
// The game's messages are made here from what the platform layer tells: keys, the mouse, the focus. The game's own
// window keeps the size the game gave it; the host's window may be any size, and mouse positions are given in the
// game's. Nothing in user32 opens, moves or focuses a host window by itself: what the game asks for comes through
// WindowHooks, and without any hooks set the game runs with no window at all.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "guest.hpp"
#include "platform/game_input.hpp"

namespace qilin::host::win {

// A mouse pointer's picture. Animated ones (.ani) have more than one frame.
struct CursorImage {
    uint32_t stock = 0;  // a Windows pointer by its number (32512: the arrow, 32514: the hourglass ...), and no picture
    struct Frame {
        uint32_t width = 0, height = 0, hot_x = 0, hot_y = 0;
        std::vector<uint8_t> rgba;
    };
    std::vector<Frame> frames;
    std::vector<uint32_t> order;  // the frames in the order they are shown
    std::vector<uint32_t> ticks;  // how long each of those stays, in sixtieths of a second
};
// From a .cur or .ani file's bytes; null if it is neither.
std::shared_ptr<const CursorImage> read_cursor(const std::vector<uint8_t>& file);

// What the game does to its window. Each may be null. All are called on the main thread.
struct WindowHooks {
    void (*created)(const std::string& title, uint32_t width, uint32_t height) = nullptr;  // its picture's size
    void (*destroyed)() = nullptr;
    void (*ending)() = nullptr;  // PostQuitMessage: the game leaves its loop for good
    void (*resized)(uint32_t width, uint32_t height) = nullptr;
    void (*pump)() = nullptr;  // the host's events, turned into the calls below
    void (*cursor)(std::shared_ptr<const CursorImage> image) = nullptr;  // null: no pointer
    // A message for the player, and the button pressed (Windows' IDOK 1, IDCANCEL 2, IDYES 6, IDNO 7).
    uint32_t (*message_box)(const std::string& title, const std::string& text, uint32_t type) = nullptr;
    bool (*open_page)(const std::string& address) = nullptr;  // a page of the web, in the player's browser
    bool sends_text = false;  // whether post_text is called; else typed characters are made from a US keyboard's keys
};
void set_window_hooks(const WindowHooks& hooks);
const WindowHooks& window_hooks();
struct Size {
    uint32_t width, height;
};
void set_desktop_size(Size size);  // what GetSystemMetrics and the like say of the screen; 1920 by 1080 until then

// From the host, usually inside pump. Any thread.
// types: no keyboard of the player's pressed it (a controller did), so that no post_text follows: what it types is
// made here.
void post_key(uint32_t virtual_key, uint32_t scan_code, bool extended, bool down, bool types = false);
void post_text(const char* utf8);
void post_mouse_move(int32_t x, int32_t y);  // in the game's picture
enum class MouseButton { left, right, middle, x1, x2 };
void post_mouse_button(MouseButton button, bool down);
void post_mouse_wheel(int32_t delta);  // 120 a notch, up positive
void post_active(bool active);         // the window got or lost the focus
void post_close();                     // its close button
bool window_exists();

// The game waiting for a name to be typed: where that stands on its picture, 0 to 1 across and down. Main thread.
struct TypingField {
    float left = 0, top = 0, width = 0, height = 0;
    std::string name;      // what it holds, in UTF-8
    uint32_t changes = 0;  // another number: it became another name by itself
};
std::optional<TypingField> typing_field();

// What the game is at, by the keys it last looked for (platform::Scene). Main thread.
platform::Scene scene();
// Asked as the player types a letter; false: the game doesn't hear of it. Main thread.
void set_letter_hook(bool (*hook)(uint32_t letter));
// Asked as a key goes down, or one of the mouse's two at its side (5 and 6), by Windows' number; true: the game doesn't
// hear of it. Main thread.
void set_key_hook(bool (*hook)(uint32_t key, bool shift));
// A key the game is to hear of after all.
void press_again(uint32_t key);
// A question that comes up in play takes no key or click in its first half second.
void set_calm_questions(bool on);
bool on_map();  // the map looked for a key last
// What the game's pointer is over: open water or land at sea and in a ship battle, where a click only sets the course; and
// a page that the wheel scrolls. Main thread.
struct PointerOver {
    bool world = false, page = false;
};
PointerOver pointer_over();
// The helm, for the game's own steering by a stick: -1 (hard to port) to 1, as its stick would stand. Main thread.
void steer(float helm);
// The speeds the game wants a controller's two motors to turn at, 0 to 65535: the left (slow, heavy) and the right.
// It sets them in its ship battles, for its own broadsides and for what hits its ship.
std::pair<uint16_t, uint16_t> motors();
void shake(uint16_t heavy, uint16_t light, uint32_t ms);  // as much as that at least, for so long

// A joystick for joyGetPosEx: positions 0 to 65535, the hat in hundredths of a degree or -1.
struct JoystickState {
    uint32_t x = 32767, y = 32767, z = 32767, r = 32767, u = 32767, v = 32767;
    uint32_t buttons = 0;
    int32_t hat = -1;
};
void set_joystick_source(bool (*read)(uint32_t id, JoystickState* state));  // false: none there

}  // namespace qilin::host::win
