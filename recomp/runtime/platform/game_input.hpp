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
//  - what a control presses follows the scene the game is in, where the
//    player has left that control at its default (Scene, set_scene): the
//    game has other keys in a duel than at sea, and more of them than a
//    controller has buttons;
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
#include <map>
#include <string>
#include <vector>

#include "input.hpp"
#include "settings.hpp"

union SDL_Event;

namespace qilin::platform {

struct SceneAction;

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

// What the game is at, by the keys it looks for (win::scene says it). Any: not known, every control presses what the
// settings say; Screens: its menus, maps, windows and stories; then those it is played in.
enum class Scene : uint8_t { Any, Screens, Sailing, Battle, Land, Sneaking, Duel, Dance, Count };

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
    const Place& place() const { return place_; }
    void set_keys(const std::vector<std::string> (&names)[kControlCount]);  // what each control presses
    void set_pointer_speed(uint32_t percent) { speed_ = percent; }
    // Whether the controls left at their defaults follow the scene, and keys stand in for a number pad: the digits
    // wherever the game is played, and the letters Q W E, A S D and Z X C in a duel, a dance and a town to sneak
    // through, where it has no use for them.
    void set_follows_scene(bool controls, bool letters);
    // The player's own keys for what is done in each scene (scene_actions.hpp; Settings::own_keys), as names.
    void set_own_keys(const std::map<std::string, std::vector<std::string>>& keys);
    // How keys, buttons and the pointer are taken, of Settings: each at its default as the game has it.
    struct Ways {
        bool taps_hold = false;        // steering and running go on from one press to the next
        bool again = false;            // a button held strikes and fires again and again
        uint32_t bounce = 0;           // ms: a key or mouse button that comes again sooner isn't a press
        bool follow_pointer = false;   // the left button held: the ship follows the pointer, the sneaking captain walks to it
        bool wheel_chooses = true;     // in menus the wheel goes up and down
        uint32_t trigger_point = 50;   // percent: how far a trigger is a press
        bool back_layer = false;       // Back held gives other buttons a second meaning at sea
        enum class Gyro : uint8_t { Off, Screens, Always } gyro = Gyro::Off;  // a controller turned moves the pointer
        bool tilt = false;             // ... and tilted steers the ship
    };
    void set_ways(const Ways& ways);
    void set_extra_keys(const std::vector<std::string> (&names)[kPadInputCount - kExtraPaddle1]);  // the paddles', the touchpad's, the share button's
    // A name is being typed: the characters come as the keyboard makes them (Text). Else the game's letters are made here
    // from the keys: as they are printed, or by their place on a keyboard of other letters, whatever Caps Lock says.
    void set_typing(bool on) { typing_ = on; }
    // What the pointer is over, as the game has it: the world itself at sea, and a page that the wheel scrolls.
    void set_pointer_over(bool world, bool page) { over_world_ = world, over_page_ = page; }
    void set_stick_helm(bool on) { stick_helm_ = on; }  // the left stick is the helm at sea (helm), not two keys
    // A controller's touchpad pressed is a click (not where the player has made it one of the controls).
    void set_touchpad_clicks(bool on) { touchpad_clicks_ = on; }
    void set_scene(Scene s);
    Scene scene() const { return scene_; }
    // What a control does in that scene, in a word or two of English (of the menu's phrases); nullptr where there is
    // nothing to say, or the player has given it something else to press.
    const char* does(Scene scene, Control control) const;
    bool presses_for(Control control, const SceneAction& action) const;  // it presses one of that action's keys, in the scene now played
    const char* second(Control control) const;  // the same for a button pressed while Back is held, at sea
    // The helm, -1 (hard to port) to 1, in halves as the game takes it: at sea and in a battle a stick pushed half way
    // turns the ship gently, which no key can. Its own steering by keys is left out then.
    float helm() const { return helm_; }
    // The pointer was last moved by a controller, which moves none on the screen; and when it last moved at all, by update's clock.
    bool pointer_by_controller() const { return aimed_; }
    float pointer_rested() const { return pointer_rested_; }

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
    void click(bool down) { set(kRest, kPressMouseLeft, down); }  // the left button, by a pointer that rests

    // What happened since the last call.
    std::vector<GameEvent> take();
    bool held(uint16_t press) const { return press < kPressCount && down_[press]; }
    float x() const { return x_; }
    float y() const { return y_; }

private:
    enum Source : uint8_t { kPlayer, kController, kScript, kFinger, kLetter, kTouchpad, kOwn, kLatch, kWalk, kTilt, kTap, kRest, kSources };
    void set(Source source, uint16_t press, bool down);
    void point(float x, float y, float dx, float dy);
    void wheel(float notches);
    void turn_wheel(float notches);  // ... a touchpad's parts of one put together
    const std::vector<uint16_t>& presses_of(uint32_t control) const;
    bool letter(uint16_t press, bool down, bool repeat);  // one that is the number pad's in this scene
    uint16_t eight_ways(const PadState& pad, float seconds);
    void hold_helm(const PadState& pad);
    void come_again(const std::bitset<kPressCount>& wanted, float seconds);
    bool own(uint16_t press, bool down, bool repeat, bool shift);  // one the player has given something to do in this scene
    void act(size_t action, bool down);
    bool bounced(uint16_t press, bool down, uint64_t at);
    bool latches(uint16_t press) const;
    void let_latches_go();
    void tap(uint16_t press);
    void type(const SDL_Event& e);
    void follow_pointer(float seconds);
    void turned(float x, float y, uint64_t at);
    void steer_by_tilt();
    bool swipe(const PictureTouch& t, float x, float y);
    void press_swiped();

    Place place_;
    std::array<std::vector<uint16_t>, kControlCount> presses_;
    // The same by scene, for the controls at their defaults: empty where the scene has nothing of its own.
    std::array<std::array<std::vector<uint16_t>, kControlCount>, size_t(Scene::Count)> scene_presses_;
    std::bitset<kControlCount> usual_;  // the controls that press what they do by default
    bool usual_helm_ = false, usual_ways_ = false;  // ... the left stick's two sides; the stick and the D-pad whole
    bool follows_ = true, letters_ = true, stick_helm_ = false;
    Scene scene_ = Scene::Any;
    std::array<std::vector<uint16_t>, kControlCount> holding_;  // what each control pushed now presses, as it was when it was pushed
    float helm_ = 0;
    bool aimed_ = false;
    bool touchpad_clicks_ = true;
    float pad_x_ = 0, pad_y_ = 0;  // where the finger on a controller's touchpad was
    float pointer_rested_ = 0;
    // A held arrow in the menus, which comes again as a held key does.
    float again_wait_ = 0;
    uint16_t again_ = kPressNone;
    // On land a push is one of eight ways: the one settled on, and the one that isn't yet.
    uint16_t way_ = kPressNone, way_next_ = kPressNone;
    float way_wait_ = 0;
    std::array<uint16_t, 18> lettered_{};  // the keys of the number pad held by letters and digits, by key (kLetters' order)
    float wheel_part_ = 0;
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

    Ways ways_;
    bool typing_ = true, over_world_ = false, over_page_ = false;
    // By scene: a key and the action (of kSceneActions) it is for. And which action each key held now does.
    std::array<std::vector<std::pair<uint16_t, uint16_t>>, size_t(Scene::Count)> own_;
    std::map<uint16_t, std::vector<uint16_t>> own_held_;
    std::array<std::vector<uint16_t>, kPadInputCount - kExtraPaddle1> extra_presses_;
    std::bitset<kPadInputCount - kExtraPaddle1> extra_pushed_;
    std::map<uint16_t, uint64_t> let_go_at_;  // bounced: when each key went up, in ms
    std::bitset<kPressCount> ignored_;        // ... and those whose press wasn't one
    std::vector<std::pair<uint16_t, float>> taps_;  // keys pressed for a moment, and how much of it is left
    float strike_wait_ = 0;
    uint16_t strike_ = kPressNone;
    float course_x_ = 0, course_y_ = 0, course_wait_ = 0;  // where the ship was last sent by the pointer
    bool back_used_ = false;
    float back_held_ = 0;
    uint64_t turned_at_ = 0;
    float tilt_ = 0;                          // right positive, 1: on its side
    enum class Swipe : uint8_t { None, Waits, Turns, Done } swipe_ = Swipe::None;
    float swipe_x_ = 0, swipe_y_ = 0, swipe_wait_ = 0;
};

// How far a control is pushed, 0 to 1.
float control_push(const PadState& s, Control c);
// That control pushed all the way, for a script: the others as they are.
void push_control(PadState& s, Control c);

}  // namespace qilin::platform
