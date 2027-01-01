#include "game_input.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <ranges>
#include <set>
#include <string_view>
#include <utility>

#include "log.hpp"

namespace qilin::platform {

const std::array<NamedPress, kPressCount - kPressMouseLeft> kMousePresses{{
    {"Mouse left", kPressMouseLeft}, {"Mouse right", kPressMouseRight}, {"Mouse middle", kPressMouseMiddle},
    {"Mouse button 4", kPressMouseX1}, {"Mouse button 5", kPressMouseX2},
    {"Wheel up", kPressWheelUp}, {"Wheel down", kPressWheelDown},
    {"Pointer up", kPressPointerUp}, {"Pointer down", kPressPointerDown},
    {"Pointer left", kPressPointerLeft}, {"Pointer right", kPressPointerRight}}};
static_assert(SDL_SCANCODE_COUNT <= int(kPressMouseLeft));

uint16_t press_named(const std::string& name) {
    const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? char(c + ('a' - 'A')) : c; };
    for (const NamedPress& p : kMousePresses)
        if (std::ranges::equal(std::string_view(p.name), name, {}, lower, lower)) return p.press;
    return uint16_t(SDL_GetScancodeFromName(name.c_str()));
}

WindowsKey windows_key(uint16_t scancode) {
    struct Row {
        SDL_Scancode from;
        WindowsKey key;
    };
    // Set 1's scan codes and the virtual keys of a US keyboard, as winuser.h and the keyboards' scan code table have them.
    static constexpr Row kRows[] = {
        {SDL_SCANCODE_A, {'A', 0x1E}}, {SDL_SCANCODE_B, {'B', 0x30}}, {SDL_SCANCODE_C, {'C', 0x2E}}, {SDL_SCANCODE_D, {'D', 0x20}},
        {SDL_SCANCODE_E, {'E', 0x12}}, {SDL_SCANCODE_F, {'F', 0x21}}, {SDL_SCANCODE_G, {'G', 0x22}}, {SDL_SCANCODE_H, {'H', 0x23}},
        {SDL_SCANCODE_I, {'I', 0x17}}, {SDL_SCANCODE_J, {'J', 0x24}}, {SDL_SCANCODE_K, {'K', 0x25}}, {SDL_SCANCODE_L, {'L', 0x26}},
        {SDL_SCANCODE_M, {'M', 0x32}}, {SDL_SCANCODE_N, {'N', 0x31}}, {SDL_SCANCODE_O, {'O', 0x18}}, {SDL_SCANCODE_P, {'P', 0x19}},
        {SDL_SCANCODE_Q, {'Q', 0x10}}, {SDL_SCANCODE_R, {'R', 0x13}}, {SDL_SCANCODE_S, {'S', 0x1F}}, {SDL_SCANCODE_T, {'T', 0x14}},
        {SDL_SCANCODE_U, {'U', 0x16}}, {SDL_SCANCODE_V, {'V', 0x2F}}, {SDL_SCANCODE_W, {'W', 0x11}}, {SDL_SCANCODE_X, {'X', 0x2D}},
        {SDL_SCANCODE_Y, {'Y', 0x15}}, {SDL_SCANCODE_Z, {'Z', 0x2C}},
        {SDL_SCANCODE_1, {'1', 0x02}}, {SDL_SCANCODE_2, {'2', 0x03}}, {SDL_SCANCODE_3, {'3', 0x04}}, {SDL_SCANCODE_4, {'4', 0x05}},
        {SDL_SCANCODE_5, {'5', 0x06}}, {SDL_SCANCODE_6, {'6', 0x07}}, {SDL_SCANCODE_7, {'7', 0x08}}, {SDL_SCANCODE_8, {'8', 0x09}},
        {SDL_SCANCODE_9, {'9', 0x0A}}, {SDL_SCANCODE_0, {'0', 0x0B}},
        {SDL_SCANCODE_RETURN, {0x0D, 0x1C}}, {SDL_SCANCODE_ESCAPE, {0x1B, 0x01}}, {SDL_SCANCODE_BACKSPACE, {0x08, 0x0E}},
        {SDL_SCANCODE_TAB, {0x09, 0x0F}}, {SDL_SCANCODE_SPACE, {0x20, 0x39}},
        {SDL_SCANCODE_MINUS, {0xBD, 0x0C}}, {SDL_SCANCODE_EQUALS, {0xBB, 0x0D}}, {SDL_SCANCODE_LEFTBRACKET, {0xDB, 0x1A}},
        {SDL_SCANCODE_RIGHTBRACKET, {0xDD, 0x1B}}, {SDL_SCANCODE_BACKSLASH, {0xDC, 0x2B}}, {SDL_SCANCODE_NONUSHASH, {0xDC, 0x2B}},
        {SDL_SCANCODE_SEMICOLON, {0xBA, 0x27}}, {SDL_SCANCODE_APOSTROPHE, {0xDE, 0x28}}, {SDL_SCANCODE_GRAVE, {0xC0, 0x29}},
        {SDL_SCANCODE_COMMA, {0xBC, 0x33}}, {SDL_SCANCODE_PERIOD, {0xBE, 0x34}}, {SDL_SCANCODE_SLASH, {0xBF, 0x35}},
        {SDL_SCANCODE_NONUSBACKSLASH, {0xE2, 0x56}}, {SDL_SCANCODE_CAPSLOCK, {0x14, 0x3A}},
        {SDL_SCANCODE_F1, {0x70, 0x3B}}, {SDL_SCANCODE_F2, {0x71, 0x3C}}, {SDL_SCANCODE_F3, {0x72, 0x3D}}, {SDL_SCANCODE_F4, {0x73, 0x3E}},
        {SDL_SCANCODE_F5, {0x74, 0x3F}}, {SDL_SCANCODE_F6, {0x75, 0x40}}, {SDL_SCANCODE_F7, {0x76, 0x41}}, {SDL_SCANCODE_F8, {0x77, 0x42}},
        {SDL_SCANCODE_F9, {0x78, 0x43}}, {SDL_SCANCODE_F10, {0x79, 0x44}}, {SDL_SCANCODE_F11, {0x7A, 0x57}}, {SDL_SCANCODE_F12, {0x7B, 0x58}},
        {SDL_SCANCODE_PRINTSCREEN, {0x2C, 0x37, true}}, {SDL_SCANCODE_SCROLLLOCK, {0x91, 0x46}}, {SDL_SCANCODE_PAUSE, {0x13, 0x45}},
        {SDL_SCANCODE_INSERT, {0x2D, 0x52, true}}, {SDL_SCANCODE_HOME, {0x24, 0x47, true}}, {SDL_SCANCODE_PAGEUP, {0x21, 0x49, true}},
        {SDL_SCANCODE_DELETE, {0x2E, 0x53, true}}, {SDL_SCANCODE_END, {0x23, 0x4F, true}}, {SDL_SCANCODE_PAGEDOWN, {0x22, 0x51, true}},
        {SDL_SCANCODE_RIGHT, {0x27, 0x4D, true}}, {SDL_SCANCODE_LEFT, {0x25, 0x4B, true}}, {SDL_SCANCODE_DOWN, {0x28, 0x50, true}},
        {SDL_SCANCODE_UP, {0x26, 0x48, true}}, {SDL_SCANCODE_NUMLOCKCLEAR, {0x90, 0x45, true}},
        {SDL_SCANCODE_KP_DIVIDE, {0x6F, 0x35, true}}, {SDL_SCANCODE_KP_MULTIPLY, {0x6A, 0x37}}, {SDL_SCANCODE_KP_MINUS, {0x6D, 0x4A}},
        {SDL_SCANCODE_KP_PLUS, {0x6B, 0x4E}}, {SDL_SCANCODE_KP_ENTER, {0x0D, 0x1C, true}},
        {SDL_SCANCODE_KP_0, {0x60, 0x52}}, {SDL_SCANCODE_KP_1, {0x61, 0x4F}}, {SDL_SCANCODE_KP_2, {0x62, 0x50}}, {SDL_SCANCODE_KP_3, {0x63, 0x51}},
        {SDL_SCANCODE_KP_4, {0x64, 0x4B}}, {SDL_SCANCODE_KP_5, {0x65, 0x4C}}, {SDL_SCANCODE_KP_6, {0x66, 0x4D}}, {SDL_SCANCODE_KP_7, {0x67, 0x47}},
        {SDL_SCANCODE_KP_8, {0x68, 0x48}}, {SDL_SCANCODE_KP_9, {0x69, 0x49}}, {SDL_SCANCODE_KP_PERIOD, {0x6E, 0x53}},
        {SDL_SCANCODE_LCTRL, {0xA2, 0x1D}}, {SDL_SCANCODE_LSHIFT, {0xA0, 0x2A}}, {SDL_SCANCODE_LALT, {0xA4, 0x38}},
        {SDL_SCANCODE_LGUI, {0x5B, 0x5B, true}}, {SDL_SCANCODE_RCTRL, {0xA3, 0x1D, true}}, {SDL_SCANCODE_RSHIFT, {0xA1, 0x36}},
        {SDL_SCANCODE_RALT, {0xA5, 0x38, true}}, {SDL_SCANCODE_RGUI, {0x5C, 0x5C, true}}, {SDL_SCANCODE_APPLICATION, {0x5D, 0x5D, true}}};
    for (const Row& row : kRows)
        if (row.from == SDL_Scancode(scancode)) return row.key;
    return {};
}

float control_push(const PadState& s, Control c) {
    static constexpr uint16_t kBits[] = {kPadStart, kPadBack, kPadUp, kPadDown, kPadLeft, kPadRight};
    if (c <= kCtlRightTrigger) return float(s.analog[c]) / 255.0f;  // (PadAnalog's order)
    if (c <= kCtlRight) return (s.buttons & kBits[c - kCtlStart]) ? 1.0f : 0.0f;
    if (c <= kCtlRightStickRight) {
        const uint32_t d = c - kCtlLeftStickUp;  // up, down, left, right; left stick then right
        const float v = float(s.thumbs[(d / 4) * 2 + ((d % 4) < 2 ? 1 : 0)]) / 32767.0f;
        return std::clamp(d % 4 == 0 || d % 4 == 3 ? v : -v, 0.0f, 1.0f);
    }
    if (c == kCtlLeftThumb) return (s.buttons & kPadLeftThumb) ? 1.0f : 0.0f;
    return c == kCtlRightThumb && (s.buttons & kPadRightThumb) ? 1.0f : 0.0f;
}

void push_control(PadState& s, Control c) {
    static constexpr uint16_t kBits[] = {kPadStart, kPadBack, kPadUp, kPadDown, kPadLeft, kPadRight};
    s.connected = true;
    if (c <= kCtlRightTrigger) {
        s.analog[c] = 255;
    } else if (c <= kCtlRight) {
        s.buttons |= kBits[c - kCtlStart];
    } else if (c <= kCtlRightStickRight) {
        const uint32_t d = c - kCtlLeftStickUp;
        s.thumbs[(d / 4) * 2 + ((d % 4) < 2 ? 1 : 0)] = d % 4 == 0 || d % 4 == 3 ? int16_t(32767) : int16_t(-32767);
    } else {
        s.buttons |= c == kCtlLeftThumb ? kPadLeftThumb : kPadRightThumb;
    }
}

namespace {
// What a control left at its default presses in a scene, where that isn't what it presses everywhere. The number pad's
// corners are the same four buttons as on a controller where the scene uses them; its other keys go where the scene
// leaves a button idle.
struct SceneKeys {
    Scene scene;
    Control control;
    const char* keys[2];
};
constexpr SceneKeys kSceneKeys[] = {
    // Return answers every window, story and menu, the number pad's 5 only the menus. (F, which A also is on land,
    // chose a menu's line that begins with one; so did the right stick's V.)
    {Scene::Screens, kCtlA, {"Return"}},
    {Scene::Screens, kCtlRightThumb, {}},
    // The Piracopedia's: a page's text up and down, the page before and the one after.
    {Scene::Screens, kCtlWhite, {"Wheel up"}},
    {Scene::Screens, kCtlBlack, {"Wheel down"}},
    {Scene::Screens, kCtlX, {"Mouse button 4"}},
    {Scene::Screens, kCtlY, {"Mouse button 5"}},
    // The view nearer and further.
    {Scene::Sailing, kCtlStart, {"Pause"}},
    {Scene::Sailing, kCtlA, {"Keypad 5"}},
    {Scene::Sailing, kCtlLeftThumb, {"Wheel down"}},
    {Scene::Sailing, kCtlRightThumb, {"Wheel up"}},
    {Scene::Battle, kCtlStart, {"Pause"}},
    {Scene::Battle, kCtlA, {"Keypad 5"}},
    {Scene::Battle, kCtlLeftThumb, {"Wheel down"}},
    {Scene::Battle, kCtlRightThumb, {"Wheel up"}},
    // The stick and the D-pad go all eight ways there (eight_ways), so the corners are free: the unit rests, the view,
    // the next unit, the next target. A fires once: the number pad's 5 does the same as F, for the unit after.
    {Scene::Land, kCtlStart, {"Pause"}},
    {Scene::Land, kCtlA, {"F"}},
    {Scene::Land, kCtlX, {"Space"}},
    {Scene::Land, kCtlY, {"V"}},
    {Scene::Land, kCtlWhite, {"N"}},
    {Scene::Land, kCtlBlack, {"Tab"}},
    {Scene::Sneaking, kCtlStart, {"Pause"}},
    {Scene::Sneaking, kCtlA, {"Left Shift"}},
    {Scene::Duel, kCtlStart, {"Pause"}},
    {Scene::Duel, kCtlA, {"Keypad 5"}},
    {Scene::Duel, kCtlY, {"Keypad 4"}},
    {Scene::Duel, kCtlBlack, {"Keypad 6"}},
    {Scene::Dance, kCtlStart, {"Pause"}},
};
// The letters that are the number pad in a duel, a dance and a town to sneak through; the digits are it in every scene
// that is played, as none of them has a digit of its own.
constexpr uint16_t kLetters[] = {SDL_SCANCODE_Q, SDL_SCANCODE_W, SDL_SCANCODE_E, SDL_SCANCODE_A, SDL_SCANCODE_S,
                                 SDL_SCANCODE_D, SDL_SCANCODE_Z, SDL_SCANCODE_X, SDL_SCANCODE_C,
                                 SDL_SCANCODE_1, SDL_SCANCODE_2, SDL_SCANCODE_3, SDL_SCANCODE_4, SDL_SCANCODE_5,
                                 SDL_SCANCODE_6, SDL_SCANCODE_7, SDL_SCANCODE_8, SDL_SCANCODE_9};
constexpr uint16_t kTheirs[] = {SDL_SCANCODE_KP_7, SDL_SCANCODE_KP_8, SDL_SCANCODE_KP_9, SDL_SCANCODE_KP_4, SDL_SCANCODE_KP_5,
                                SDL_SCANCODE_KP_6, SDL_SCANCODE_KP_1, SDL_SCANCODE_KP_2, SDL_SCANCODE_KP_3,
                                SDL_SCANCODE_KP_1, SDL_SCANCODE_KP_2, SDL_SCANCODE_KP_3, SDL_SCANCODE_KP_4, SDL_SCANCODE_KP_5,
                                SDL_SCANCODE_KP_6, SDL_SCANCODE_KP_7, SDL_SCANCODE_KP_8, SDL_SCANCODE_KP_9};
constexpr ptrdiff_t kLettersProper = 9;
bool pointer_press(uint16_t press) { return press >= kPressPointerUp && press <= kPressPointerRight; }
bool steers(uint32_t c) { return (c >= kCtlUp && c <= kCtlRight) || (c >= kCtlLeftStickUp && c <= kCtlLeftStickRight); }
}  // namespace

void GameInput::set_follows_scene(bool controls, bool letters) { follows_ = controls, letters_ = letters; }

const char* GameInput::does(Scene scene, Control control) const {
    struct Word {
        Scene scene;
        Control control;
        const char* word;
    };
    static constexpr Word kWords[] = {
        {Scene::Screens, kCtlA, "OK"}, {Scene::Screens, kCtlB, "Back"},
        {Scene::Sailing, kCtlA, "Attack"}, {Scene::Sailing, kCtlX, "Pause"}, {Scene::Sailing, kCtlY, "View"},
        {Scene::Sailing, kCtlWhite, "Status"}, {Scene::Sailing, kCtlBlack, "Map"}, {Scene::Sailing, kCtlBack, "Telescope"},
        {Scene::Sailing, kCtlStart, "Pause"}, {Scene::Sailing, kCtlLeftThumb, "Further off"}, {Scene::Sailing, kCtlRightThumb, "Nearer"},
        {Scene::Battle, kCtlA, "Fire"}, {Scene::Battle, kCtlX, "Chain shot"}, {Scene::Battle, kCtlY, "View"},
        {Scene::Battle, kCtlWhite, "Grape shot"}, {Scene::Battle, kCtlBlack, "Round shot"}, {Scene::Battle, kCtlStart, "Pause"},
        {Scene::Battle, kCtlLeftThumb, "Further off"}, {Scene::Battle, kCtlRightThumb, "Nearer"},
        {Scene::Land, kCtlA, "Fire"}, {Scene::Land, kCtlX, "Rest"}, {Scene::Land, kCtlY, "View"}, {Scene::Land, kCtlWhite, "Next unit"},
        {Scene::Land, kCtlBlack, "Next target"}, {Scene::Land, kCtlStart, "Pause"},
        {Scene::Sneaking, kCtlA, "Run"}, {Scene::Sneaking, kCtlStart, "Pause"},
        {Scene::Duel, kCtlA, "Parry"}, {Scene::Duel, kCtlX, "Chop"}, {Scene::Duel, kCtlY, "Thrust"}, {Scene::Duel, kCtlWhite, "Slash"},
        {Scene::Duel, kCtlBlack, "Taunt"}, {Scene::Duel, kCtlStart, "Pause"},
        {Scene::Dance, kCtlStart, "Pause"},
    };
    if (!follows_ || !usual_[control]) return nullptr;
    const auto* const at = std::ranges::find_if(kWords, [&](const Word& w) { return w.scene == scene && w.control == control; });
    return at == std::end(kWords) ? nullptr : at->word;
}

void GameInput::set_scene(Scene s) {
    if (std::exchange(scene_, s) == s) return;
    helm_ = 0, way_ = way_next_ = kPressNone;
}

const std::vector<uint16_t>& GameInput::presses_of(uint32_t control) const {
    static const std::vector<uint16_t> kClick{kPressMouseLeft}, kNothing;
    if (!follows_ || !usual_[control] || scene_ == Scene::Any) return presses_[control];
    // (The pointer was moved there to click on something.)
    if (scene_ == Scene::Screens && control == kCtlA && aimed_) return kClick;
    const bool helm = stick_helm_ && usual_helm_ && (scene_ == Scene::Sailing || scene_ == Scene::Battle);
    if ((helm && (control == kCtlLeftStickLeft || control == kCtlLeftStickRight)) || (usual_ways_ && scene_ == Scene::Land && steers(control))) return kNothing;
    const auto& own = scene_presses_[size_t(scene_)][control];
    return own.empty() ? presses_[control] : own;
}

void GameInput::set_keys(const std::vector<std::string> (&names)[kControlCount]) {
    static const Settings defaults = default_settings();
    for (auto& scene : scene_presses_)
        for (auto& list : scene) list.clear();
    for (const SceneKeys& k : kSceneKeys) {
        auto& list = scene_presses_[size_t(k.scene)][k.control];
        for (const char* const name : k.keys)
            if (name) list.push_back(press_named(name));
        if (list.empty()) list.push_back(kPressNone);  // (nothing there, instead of what it is elsewhere)
    }
    for (uint32_t c = 0; c < kControlCount; ++c) {
        usual_[c] = names[c] == defaults.keys[c];
        presses_[c].clear();
        for (const std::string& n : names[c]) {
            if (const uint16_t press = press_named(n)) {
                presses_[c].push_back(press);
                continue;
            }
            // (Said once a name and control: the keys are set again with every change in the menu.)
            static std::set<std::pair<std::string, uint32_t>> said;
            if (said.emplace(n, c).second)
                qilin::log_out("qilin_run: no key is called \"%s\" (for %s): it does nothing\n", n.c_str(), control_label(Control(c)));
        }
    }
    usual_helm_ = usual_[kCtlLeftStickLeft] && usual_[kCtlLeftStickRight];
    usual_ways_ = true;
    for (uint32_t c = 0; c < kControlCount; ++c) usual_ways_ &= usual_[c] || !steers(c);
}

void GameInput::set(Source source, uint16_t press, bool down) {
    if (press == kPressNone || press >= kPressWheelUp) return;
    by_[source][press] = down;
    const bool now = std::ranges::any_of(by_, [&](const auto& s) { return s[press]; });
    if (now == down_[press]) return;
    down_[press] = now;
    GameEvent e;
    e.kind = press >= kPressMouseLeft ? GameEvent::Kind::Button : GameEvent::Kind::Key;
    e.press = press, e.down = now, e.x = x_, e.y = y_;
    e.keyboard = source == kPlayer;  // (a letter that is the number pad's types what that key does, not its own)
    events_.push_back(e);
}

void GameInput::point(float x, float y, float dx, float dy) {
    x_ = std::clamp(x, 0.0f, 1.0f), y_ = std::clamp(y, 0.0f, 1.0f);
    pointer_rested_ = 0;
    // (Several moves with nothing between them are one.)
    if (!events_.empty() && events_.back().kind == GameEvent::Kind::Pointer) {
        GameEvent& last = events_.back();
        last.x = x_, last.y = y_, last.dx += dx, last.dy += dy;
        return;
    }
    GameEvent e;
    e.kind = GameEvent::Kind::Pointer;
    e.x = x_, e.y = y_, e.dx = dx, e.dy = dy;
    events_.push_back(e);
}

void GameInput::wheel(float notches) {
    GameEvent e;
    e.kind = GameEvent::Kind::Wheel;
    e.wheel = notches, e.x = x_, e.y = y_;
    events_.push_back(e);
}

// The game takes a step for every message of the wheel, however small the turn it tells of: a touchpad's and a fine
// wheel's many small parts of a notch ran through the whole zoom at a touch. Several notches at once are as many messages.
void GameInput::turn_wheel(float notches) {
    if ((notches > 0) != (wheel_part_ > 0)) wheel_part_ = 0;
    wheel_part_ += notches;
    const float whole = std::trunc(wheel_part_);
    wheel_part_ -= whole;
    for (int k = std::min(int(std::abs(whole)), 4); k > 0; --k) wheel(whole > 0 ? 1.0f : -1.0f);
}

bool GameInput::letter(uint16_t press, bool down, bool repeat) {
    const auto at = std::ranges::find(kLetters, press);
    if (at == std::end(kLetters)) return false;
    uint16_t& held = lettered_[size_t(at - std::begin(kLetters))];
    if (!down) {
        if (held == kPressNone) return false;
        const uint16_t was = std::exchange(held, kPressNone);
        if (std::ranges::find(lettered_, was) == lettered_.end()) set(kLetter, was, false);
        return true;
    }
    if (repeat) {
        if (held == kPressNone) return false;
        GameEvent again;
        again.press = held, again.down = again.repeat = true, again.keyboard = false, again.x = x_, again.y = y_;
        events_.push_back(again);
        return true;
    }
    if (!letters_ || scene_ == Scene::Any || scene_ == Scene::Screens) return false;
    if (at - std::begin(kLetters) < kLettersProper && scene_ != Scene::Duel && scene_ != Scene::Dance && scene_ != Scene::Sneaking) return false;
    held = kTheirs[at - std::begin(kLetters)];
    if (press == SDL_SCANCODE_S && scene_ != Scene::Duel) held = SDL_SCANCODE_KP_2;  // (nothing is in the middle there: the way down)
    set(kLetter, held, true);
    return true;
}

void GameInput::on_event(const SDL_Event& e) {
    const auto across = [&](float x) { return place_.w > 0 ? (x - place_.x) / place_.w : x_; };
    const auto along = [&](float y) { return place_.h > 0 ? (y - place_.y) / place_.h : y_; };
    switch (e.type) {
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP: {
            const SDL_Scancode s = e.key.scancode;
            if (s <= SDL_SCANCODE_UNKNOWN || s >= SDL_SCANCODE_COUNT) return;
            const uint16_t press = uint16_t(s);
            if (letter(press, e.type == SDL_EVENT_KEY_DOWN && !(e.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI)), e.key.repeat)) return;
            if (e.type == SDL_EVENT_KEY_UP) return set(kPlayer, press, false);
            // (With Cmd or the Windows key it is the system's: a Mac's Cmd+Shift+3 and Cmd+H come here too, and the game
            // took them for its own 3 and H.)
            if ((e.key.mod & SDL_KMOD_GUI) && s != SDL_SCANCODE_LGUI && s != SDL_SCANCODE_RGUI) return;
            // (Alt+Enter and F11 are the window's: full screen.)
            if ((s == SDL_SCANCODE_F11 && !(e.key.mod & SDL_KMOD_SHIFT)) || ((s == SDL_SCANCODE_RETURN || s == SDL_SCANCODE_KP_ENTER) && (e.key.mod & SDL_KMOD_ALT))) return;
            if (!e.key.repeat) return set(kPlayer, press, true);
            if (!by_[kPlayer][press]) return;  // held since the menu was up: none of the game's
            GameEvent again;
            again.press = press, again.down = again.repeat = true, again.x = x_, again.y = y_;
            events_.push_back(again);
            return;
        }
        case SDL_EVENT_TEXT_INPUT:
            if (std::ranges::any_of(lettered_, [](uint16_t k) { return k != kPressNone; })) return;  // (typed by a letter that is the number pad's)
            for (const char* p = e.text.text; p;) {
                const Uint32 c = SDL_StepUTF8(&p, nullptr);
                if (!c) break;
                GameEvent text;
                text.kind = GameEvent::Kind::Text, text.text = char32_t(c);
                events_.push_back(text);
            }
            return;
        case SDL_EVENT_MOUSE_MOTION:
            if (e.motion.which == SDL_TOUCH_MOUSEID) return;  // (a finger: touch)
            aimed_ = false;
            return point(across(e.motion.x), along(e.motion.y), place_.w > 0 ? e.motion.xrel / place_.w * place_.game_width : 0,
                         place_.h > 0 ? e.motion.yrel / place_.h * place_.game_height : 0);
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP: {
            if (e.button.which == SDL_TOUCH_MOUSEID) return;
            static constexpr uint16_t kButtons[] = {kPressNone, kPressMouseLeft, kPressMouseMiddle, kPressMouseRight, kPressMouseX1, kPressMouseX2};
            if (e.button.button >= std::size(kButtons)) return;
            aimed_ = false;
            if (const float x = across(e.button.x), y = along(e.button.y); std::clamp(x, 0.0f, 1.0f) != x_ || std::clamp(y, 0.0f, 1.0f) != y_)
                point(x, y, 0, 0);
            return set(kPlayer, kButtons[e.button.button], e.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
        }
        // A controller's touchpad moves the pointer as a laptop's does, and is its left button pressed down.
        case SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN:
        case SDL_EVENT_GAMEPAD_TOUCHPAD_MOTION: {
            if (e.gtouchpad.touchpad != 0 || e.gtouchpad.finger != 0) return;
            const float fx = e.gtouchpad.x - std::exchange(pad_x_, e.gtouchpad.x), fy = e.gtouchpad.y - std::exchange(pad_y_, e.gtouchpad.y);
            if (e.type == SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN || (fx == 0 && fy == 0)) return;
            const float speed = float(speed_) / 100.0f;
            aimed_ = true;
            return point(x_ + fx * speed, y_ + fy * speed * 0.7f, fx * speed * place_.game_width, fy * speed * 0.7f * place_.game_height);
        }
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        case SDL_EVENT_GAMEPAD_BUTTON_UP:
            if (e.gbutton.button != SDL_GAMEPAD_BUTTON_TOUCHPAD || (e.gbutton.down && !touchpad_clicks_)) return;
            return set(kTouchpad, kPressMouseLeft, e.gbutton.down);
        case SDL_EVENT_MOUSE_WHEEL: return turn_wheel(e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -e.wheel.y : e.wheel.y);
        case SDL_EVENT_WINDOW_FOCUS_LOST:
        case SDL_EVENT_WILL_ENTER_BACKGROUND:
        case SDL_EVENT_DID_ENTER_BACKGROUND: return let_go();
        default: return;
    }
}

void GameInput::touch(const PictureTouch& t) {
    using Kind = PictureTouch::Kind;
    if (t.kind == Kind::Up) {
        finger_ends_ = true;
        if (finger_press_ && !finger_new_ && finger_left_ <= 0) set(kFinger, std::exchange(finger_press_, kPressNone), false);
        return;
    }
    if (place_.w <= 0 || place_.h <= 0) return;
    aimed_ = false;
    const float fx = (t.x - place_.x) / place_.w, fy = (t.y - place_.y) / place_.h;
    const float x = std::clamp(fx, 0.0f, 1.0f), y = std::clamp(fy, 0.0f, 1.0f);
    const auto there = [&] { point(x, y, (x - x_) * place_.game_width, (y - y_) * place_.game_height); };
    if (t.kind == Kind::Wheel) {
        if (finger_press_) set(kFinger, std::exchange(finger_press_, kPressNone), false);
        return turn_wheel(t.turn);
    }
    if (t.kind == Kind::Move) {
        if (finger_press_ && !finger_ends_) there();
        return;
    }
    if (finger_press_) set(kFinger, std::exchange(finger_press_, kPressNone), false);
    if (fx != x || fy != y) return;  // (the bars beside the picture)
    there();
    finger_press_ = t.kind == Kind::Right ? kPressMouseRight : kPressMouseLeft;
    set(kFinger, finger_press_, true);
    finger_left_ = 0.08f, finger_new_ = true, finger_ends_ = t.kind == Kind::Tap;
}

PadState GameInput::all_ports(const Input& input) {
    PadState all;
    for (uint32_t port = 0; port < Input::kPorts; ++port) {
        const PadState s = input.state(port);
        all.buttons |= s.buttons;
        for (int i = 0; i < 8; ++i) all.analog[i] = std::max(all.analog[i], s.analog[i]);
        for (int i = 0; i < 4; ++i)
            if (std::abs(int(s.thumbs[i])) > std::abs(int(all.thumbs[i]))) all.thumbs[i] = s.thumbs[i];
    }
    return all;
}
void GameInput::update(const Input& input, float seconds) { update(all_ports(input), seconds); }
void GameInput::aim(float x, float y) { point(x, y, (x - x_) * place_.game_width, (y - y_) * place_.game_height); }

// The helm in halves: pushed a third of the way is gentle, most of the way hard over. (Let go a little below each line.)
void GameInput::hold_helm(const PadState& pad) {
    if (!follows_ || !stick_helm_ || !usual_helm_ || (scene_ != Scene::Sailing && scene_ != Scene::Battle)) {
        helm_ = 0;
        return;
    }
    const float x = float(pad.thumbs[0]) / 32767.0f, y = float(pad.thumbs[1]) / 32767.0f, far_over = std::abs(x);
    // (A stick pushed up or down for the sails is never quite straight.)
    if (far_over * 2 < std::abs(y)) helm_ = 0;
    else if (far_over >= (std::abs(helm_) > 0.75f ? 0.75f : 0.85f)) helm_ = x < 0 ? -1.0f : 1.0f;
    else if (far_over >= (helm_ != 0 ? 0.28f : 0.35f)) helm_ = x < 0 ? -0.5f : 0.5f;
    else helm_ = 0;
}

// The way on land, as one key of the number pad. A way counts once the stick has stayed in it for a moment: on its way
// to a corner it passes a side, and the unit went there too.
uint16_t GameInput::eight_ways(const PadState& pad, float seconds) {
    float x = float((pad.buttons & kPadRight) != 0) - float((pad.buttons & kPadLeft) != 0);
    float y = float((pad.buttons & kPadUp) != 0) - float((pad.buttons & kPadDown) != 0);
    if (x == 0 && y == 0) x = float(pad.thumbs[0]) / 32767.0f, y = float(pad.thumbs[1]) / 32767.0f;
    uint16_t now = kPressNone;
    if (std::hypot(x, y) >= (way_ ? 0.375f : 0.5f)) {
        static constexpr uint16_t kWays[] = {SDL_SCANCODE_KP_6, SDL_SCANCODE_KP_9, SDL_SCANCODE_KP_8, SDL_SCANCODE_KP_7,
                                             SDL_SCANCODE_KP_4, SDL_SCANCODE_KP_1, SDL_SCANCODE_KP_2, SDL_SCANCODE_KP_3};
        now = kWays[(int(std::lround(std::atan2(y, x) * (4.0f / 3.14159265f))) + 8) % 8];
    }
    if (now == kPressNone || now == way_) {
        way_ = way_next_ = now;
    } else if (std::exchange(way_next_, now) != now) {
        way_wait_ = way_ ? 0.12f : 0.05f;
    } else if ((way_wait_ -= seconds) <= 0) {
        way_ = now;
    }
    return way_;
}

// An arrow held on a controller comes again in the menus and on land, as one held on a keyboard does.
void GameInput::come_again(const std::bitset<kPressCount>& wanted, float seconds) {
    uint16_t held = kPressNone;
    if (scene_ == Scene::Screens || scene_ == Scene::Land)
        for (const uint16_t press : kTheirs)
            if (press != SDL_SCANCODE_KP_5 && wanted[press]) held = press;
    if (std::exchange(again_, held) != held || held == kPressNone) {
        again_wait_ = 0.45f;
        return;
    }
    if ((again_wait_ -= seconds) > 0) return;
    again_wait_ = scene_ == Scene::Land ? 0.3f : 0.12f;
    GameEvent e;
    e.press = held, e.down = e.repeat = true, e.keyboard = false, e.x = x_, e.y = y_;
    events_.push_back(e);
}

void GameInput::update(const PadState& pad, float seconds) {
    seconds = std::clamp(seconds, 0.0f, 0.1f);
    if ((pointer_rested_ += seconds) > 0.5f) wheel_part_ = 0;
    if (finger_press_) {
        finger_left_ -= seconds;
        if (!std::exchange(finger_new_, false) && finger_ends_ && finger_left_ <= 0) set(kFinger, std::exchange(finger_press_, kPressNone), false);
    }
    std::bitset<kPressCount> wanted;
    float right = 0, down = 0;
    for (uint32_t c = 0; c < kControlCount; ++c) {
        const float push = control_push(pad, Control(c));
        // Pressed past half way, let go below three eighths: one resting at the line doesn't chatter.
        const bool was = pushed_[c];
        pushed_[c] = push >= (was ? 0.375f : 0.5f);
        // (What it presses is settled as it is pushed: a button still held as the next scene begins isn't pressed there.)
        const std::vector<uint16_t>& own = presses_of(c);
        if (pushed_[c] && !was) {
            if (scene_ == Scene::Screens && steers(c)) aimed_ = false;
            holding_[c] = own;
        } else if (!pushed_[c]) {
            holding_[c].clear();
        }
        for (const uint16_t press : holding_[c])
            if (!pointer_press(press)) wanted.set(press);
        for (const uint16_t press : own) {
            switch (press) {
                case kPressPointerUp: down -= push; break;
                case kPressPointerDown: down += push; break;
                case kPressPointerLeft: right -= push; break;
                case kPressPointerRight: right += push; break;
                default: break;
            }
        }
    }
    hold_helm(pad);
    if (follows_ && usual_ways_ && scene_ == Scene::Land) wanted.set(eight_ways(pad, seconds));
    for (uint16_t press = 1; press < kPressWheelUp; ++press)
        if (wanted[press] != by_[kController][press]) set(kController, press, wanted[press]);
    come_again(wanted, seconds);
    for (const uint16_t press : {kPressWheelUp, kPressWheelDown}) {
        float& wait = wheel_wait_[press - kPressWheelUp];
        if (!wanted[press]) {
            wait = 0;
        } else if ((wait -= seconds) <= 0) {
            wheel(press == kPressWheelUp ? 1.0f : -1.0f);
            wait = 0.15f;
        }
    }
    if (right != 0 || down != 0) {
        // A full push crosses the picture's height in a second at 100%; less, finer: the square of the push.
        const float length = std::hypot(right, down), capped = std::min(length, 1.0f);
        // (A worn stick that doesn't come back to its middle moves nothing by itself.)
        constexpr float kRest = 0.12f;
        const float past = std::max(capped - kRest, 0.0f) / (1 - kRest);
        const float way = past * past / length * seconds * float(speed_) / 100.0f * place_.game_height;
        const float dx = right * way, dy = down * way;
        if (past <= 0) return;
        aimed_ = true;
        point(x_ + dx / std::max(place_.game_width, 1.0f), y_ + dy / std::max(place_.game_height, 1.0f), dx, dy);
    }
}

bool GameInput::hold(const std::string& name, bool down) {
    const uint16_t press = press_named(name);
    if (press == kPressNone || press >= kPressPointerUp) return false;
    if (press >= kPressWheelUp) {
        if (down) wheel(press == kPressWheelUp ? 1.0f : -1.0f);
        return true;
    }
    set(kScript, press, down);
    return true;
}

void GameInput::let_go() {
    finger_press_ = kPressNone;
    wheel_wait_ = {};
    lettered_.fill(kPressNone);
    helm_ = 0, way_ = way_next_ = again_ = kPressNone;
    for (uint8_t source : {kPlayer, kController, kFinger, kLetter, kTouchpad})
        for (uint16_t press = 1; press < kPressWheelUp; ++press)
            if (by_[source][press]) set(Source(source), press, false);
}

std::vector<GameEvent> GameInput::take() { return std::exchange(events_, {}); }

}  // namespace qilin::platform
