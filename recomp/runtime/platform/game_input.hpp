// What the game gets to read of the keyboard, the mouse and the controllers.
// Sid Meier's Pirates! is a game for a keyboard (its number pad above all)
// and a mouse, and knows no controller. So:
//
//  - the player's own keys, mouse and wheel go to the game as they are, as
//    the window hands them on once the settings menu has passed them by;
//    (the runner's own, F1, F3, F9, F11 and F12, reach the game with Shift:
//    Shift+F11 is its Quest Log);
//  - a controller (and the one drawn on the screen) presses keys, mouse
//    buttons and wheel notches and moves the pointer, as the settings have it
//    for each of its controls (Settings::keys);
//  - a finger on the picture is the mouse there (PictureTouch).
//
// The host takes what happened as a list of events, in order, for the game's
// window messages and DirectInput, and asks what is held for GetKeyState and
// the like. Where a key is held by two (the keyboard and a controller), the
// game sees one press, until both have let go.
//
// From one thread, the one that pumps the window. No window needed.
#pragma once

#include <array>
#include <bitset>
#include <cstdint>
#include <string>
#include <vector>

#include "input.hpp"
#include "settings.hpp"

union SDL_Event;

namespace qilin::platform {

// What a control presses: a key by SDL's scancode, or one of these.
enum Press : uint16_t {
    kPressNone = 0,
    kPressMouseLeft = 512, kPressMouseRight, kPressMouseMiddle, kPressMouseX1, kPressMouseX2,
    kPressWheelUp, kPressWheelDown,
    kPressPointerUp, kPressPointerDown, kPressPointerLeft, kPressPointerRight,
    kPressCount
};
// By the settings' name ("Keypad 8", "Mouse left", "Pointer up"), in any case; kPressNone: nothing is called that.
uint16_t press_named(const std::string& name);
// Those that are no key, in the order the menu lists them: {name, Press}.
struct NamedPress {
    const char* name;
    uint16_t press;
};
extern const std::array<NamedPress, kPressCount - kPressMouseLeft> kMousePresses;

// A key as Windows has it: its virtual key (0: none), its scan code, and whether that has the E0 prefix.
struct WindowsKey {
    uint8_t virtual_key = 0, scan = 0;
    bool extended = false;
};
WindowsKey windows_key(uint16_t scancode);

struct GameEvent {
    enum class Kind : uint8_t {
        Key,      // press: the scancode; down, repeat
        Button,   // press: kPressMouseLeft to kPressMouseX2; down; x, y
        Wheel,    // wheel: notches, positive away from the player; x, y
        Pointer,  // x, y, and dx, dy: how far the mouse went
        Text,     // text: a character the player's keyboard makes
    } kind = Kind::Key;
    bool down = false, repeat = false;
    bool keyboard = true;  // Key: the player's own pressed it, which types its text as well (Text); else a controller
    uint16_t press = 0;
    float x = 0, y = 0;    // the pointer on the game's picture, 0 to 1 across and down
    float dx = 0, dy = 0;  // in the picture's pixels at 1x (set_picture)
    float wheel = 0;
    char32_t text = 0;
};

class GameInput {
public:
    // The window's place for the picture, in the units of SDL's mouse events (Presenter::shown over the window's
    // density), and the size the game believes it has.
    struct Place {
        float x = 0, y = 0, w = 0, h = 0;
        float game_width = 640, game_height = 480;
    };
    void set_picture(const Place& p) { place_ = p; }
    void set_keys(const std::vector<std::string> (&names)[kControlCount]);  // what each control presses
    void set_pointer_speed(uint32_t percent) { speed_ = percent; }

    // An event the settings menu didn't take.
    void on_event(const SDL_Event& e);
    // A finger on the picture. One that lands on the bars beside it is nobody's; one drawn there from it stays at its edge.
    void touch(const PictureTouch& t);
    // Once a frame: the controllers as they are now (all ports as one), `seconds` after the last.
    void update(const PadState& pad, float seconds);
    static PadState all_ports(const Input& input);
    void update(const Input& input, float seconds);
    // A key held or let go by a test run's script. False if nothing is called that.
    bool hold(const std::string& name, bool down);
    // The pointer put at a place on the picture, 0 to 1 across and down; a script's, too.
    void aim(float x, float y);
    // Everything let go, which the game is told: the menu opens, or the window loses the focus.
    void let_go();

    // What happened since the last call.
    std::vector<GameEvent> take();
    bool held(uint16_t press) const { return press < kPressCount && down_[press]; }
    float x() const { return x_; }
    float y() const { return y_; }

private:
    enum Source : uint8_t { kPlayer, kController, kScript, kFinger, kSources };
    void set(Source source, uint16_t press, bool down);
    void point(float x, float y, float dx, float dy);
    void wheel(float notches);

    Place place_;
    std::array<std::vector<uint16_t>, kControlCount> presses_;
    uint32_t speed_ = 100;
    std::array<std::bitset<kPressCount>, kSources> by_;
    std::bitset<kPressCount> down_;
    std::bitset<kControlCount> pushed_;
    std::array<float, 2> wheel_wait_{};  // the time to a held wheel control's next notch: up, down
    // A finger's button stays down for several of a game's looks, however short the touch (and for one update at least).
    uint16_t finger_press_ = kPressNone;
    float finger_left_ = 0;
    bool finger_new_ = false, finger_ends_ = false;
    float x_ = 0.5f, y_ = 0.5f;
    std::vector<GameEvent> events_;
};

// How far a control is pushed, 0 to 1.
float control_push(const PadState& s, Control c);
// That control pushed all the way, for a script: the others as they are.
void push_control(PadState& s, Control c);

}  // namespace qilin::platform
