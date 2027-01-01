#include "game_input.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <ranges>
#include <set>
#include <string_view>
#include <utility>

#include "log.hpp"
#include "scene_actions.hpp"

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
// What the buttons are at sea while Back is held: what a controller has no button for. (Shift goes down before its letter.)
struct Second {
    Control control;
    const char* label;
    uint16_t presses[2];
};
constexpr Second kSecond[] = {
    {kCtlA, "Back to the ship", {SDL_SCANCODE_R}},
    {kCtlX, "Quick save", {SDL_SCANCODE_LSHIFT, SDL_SCANCODE_S}},
    {kCtlY, "Quick load", {SDL_SCANCODE_LSHIFT, SDL_SCANCODE_L}},
    {kCtlB, "Quest log", {SDL_SCANCODE_F11}},
};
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
        {Scene::Screens, kCtlA, "OK"}, {Scene::Screens, kCtlB, "Go back"},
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

bool GameInput::presses_for(Control control, const SceneAction& action) const {
    const auto& presses = presses_of(control);
    return std::ranges::any_of(action.usual, [&](const char* usual) { return usual && std::ranges::find(presses, press_named(usual)) != presses.end(); });
}

const char* GameInput::second(Control control) const {
    const auto* const at = std::ranges::find(kSecond, control, &Second::control);
    return ways_.back_layer && follows_ && at != std::end(kSecond) ? at->label : nullptr;
}

void GameInput::set_scene(Scene s) {
    if (std::exchange(scene_, s) == s) return;
    let_latches_go();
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

void GameInput::set_ways(const Ways& ways) {
    if (ways_.taps_hold && !ways.taps_hold) let_latches_go();
    ways_ = ways;
}
void GameInput::set_extra_keys(const std::vector<std::string> (&names)[kPadInputCount - kExtraPaddle1]) {
    for (size_t k = 0; k < extra_presses_.size(); ++k) {
        extra_presses_[k].clear();
        for (const std::string& name : names[k])
            if (const uint16_t press = press_named(name)) extra_presses_[k].push_back(press);
    }
}

// ------------------------------------------------------------ the player's own keys
void GameInput::set_own_keys(const std::map<std::string, std::vector<std::string>>& keys) {
    for (auto& scene : own_) scene.clear();
    for (size_t k = 0; k < kSceneActionCount; ++k) {
        const auto at = keys.find(kSceneActions[k].name);
        if (at == keys.end()) continue;
        for (const std::string& name : at->second)
            if (const uint16_t press = press_named(name); press && press < kPressPointerUp)
                own_[size_t(kSceneActions[k].scene)].emplace_back(press, uint16_t(k));
    }
}
void GameInput::act(size_t action, bool down) {
    const auto& presses = kSceneActions[action].presses;
    if (down) {
        for (const uint16_t press : presses) set(kOwn, press, true);
        return;
    }
    // (Another key of the player's may hold the same.)
    for (size_t k = presses.size(); k-- > 0;) {
        const bool still = std::ranges::any_of(own_held_, [&](const auto& held) {
            return std::ranges::any_of(held.second, [&](uint16_t a) { return std::ranges::find(kSceneActions[a].presses, presses[k]) != kSceneActions[a].presses.end(); });
        });
        if (!still) set(kOwn, presses[k], false);
    }
}
bool GameInput::own(uint16_t press, bool down, bool repeat, bool shift) {
    if (!down) {
        const auto held = own_held_.find(press);
        if (held == own_held_.end()) return false;
        const std::vector<uint16_t> actions = held->second;
        own_held_.erase(held);
        for (const uint16_t a : actions) act(a, false);
        return true;
    }
    if (repeat) {
        const auto held = own_held_.find(press);
        if (held == own_held_.end()) return false;
        for (const uint16_t a : held->second) {
            GameEvent again;
            const auto& presses = kSceneActions[a].presses;
            again.press = presses[1] ? presses[1] : presses[0], again.down = again.repeat = true, again.keyboard = false, again.x = x_, again.y = y_;
            events_.push_back(again);
        }
        return true;
    }
    if (typing_ || own_[size_t(scene_)].empty()) return false;
    // (The game's quick save and quick load, where the letter without Shift has been given something else.)
    if (shift && scene_ == Scene::Sailing && (press == SDL_SCANCODE_S || press == SDL_SCANCODE_L)) return false;
    std::vector<uint16_t> actions;
    for (const auto& [key, action] : own_[size_t(scene_)])
        if (key == press) actions.push_back(action);
    if (actions.empty()) return false;
    if (press >= kPressWheelUp) {  // a notch is no key held down
        for (const uint16_t a : actions) tap(a);
        return true;
    }
    own_held_[press] = actions;
    for (const uint16_t a : actions) act(a, true);
    return true;
}
// An action done for a moment: long enough for the game to see the key held, where it looks for that.
void GameInput::tap(uint16_t action) {
    for (const uint16_t press : kSceneActions[action].presses) {
        if (!press) continue;
        const auto at = std::ranges::find(taps_, press, &std::pair<uint16_t, float>::first);
        if (at != taps_.end()) {
            at->second = 0.09f;
            continue;
        }
        set(kTap, press, true);
        taps_.emplace_back(press, 0.09f);
    }
}

// A key that chatters, or a hand that trembles: pressed again sooner than anybody means to. `at`: in milliseconds.
bool GameInput::bounced(uint16_t press, bool down, uint64_t at) {
    if (!ways_.bounce || typing_) return !down && ignored_[press] && (ignored_.reset(press), true);
    if (!down) {
        if (ignored_[press]) return ignored_.reset(press), true;
        let_go_at_[press] = at;
        return false;
    }
    const auto last = let_go_at_.find(press);
    if (last == let_go_at_.end() || at - std::min(last->second, at) >= ways_.bounce) return false;
    ignored_.set(press);
    return true;
}

// What lasts from one press to the next, if the player wants that: the turn of the helm, and the run of a captain who sneaks.
bool GameInput::latches(uint16_t press) const {
    if (!ways_.taps_hold) return false;
    if (scene_ == Scene::Sneaking) return press == SDL_SCANCODE_LSHIFT || press == SDL_SCANCODE_RSHIFT || press == SDL_SCANCODE_KP_8 || press == SDL_SCANCODE_UP;
    return (scene_ == Scene::Sailing || scene_ == Scene::Battle) &&
           (press == SDL_SCANCODE_KP_4 || press == SDL_SCANCODE_KP_6 || press == SDL_SCANCODE_LEFT || press == SDL_SCANCODE_RIGHT);
}
void GameInput::let_latches_go() {
    for (uint16_t press = 1; press < kPressWheelUp; ++press)
        if (by_[kLatch][press]) set(kLatch, press, false);
}

void GameInput::set(Source source, uint16_t press, bool down) {
    if (press == kPressNone || press >= kPressWheelUp) return;
    const bool pressed = down && !by_[source][press];
    by_[source][press] = down;
    const bool by_hand = source != kScript && source != kLatch && source != kWalk && source != kTilt;
    const bool latched = latches(press);
    if (by_hand && latched && pressed) {
        // (The other side ends the turn, as the helm put back.)
        constexpr uint16_t kSides[][2] = {{SDL_SCANCODE_KP_4, SDL_SCANCODE_KP_6}, {SDL_SCANCODE_LEFT, SDL_SCANCODE_RIGHT},
                                              {SDL_SCANCODE_KP_6, SDL_SCANCODE_KP_4}, {SDL_SCANCODE_RIGHT, SDL_SCANCODE_LEFT}};
        for (const auto& [one, other] : kSides)
            if (press == one && by_[kLatch][other]) return set(kLatch, other, false);
        return set(kLatch, press, !by_[kLatch][press]);
    }
    const bool now = latched ? by_[kScript][press] || by_[kLatch][press] || by_[kWalk][press] || by_[kTilt][press]
                             : std::ranges::any_of(by_, [&](const auto& s) { return s[press]; });
    if (now == down_[press]) return;
    down_[press] = now;
    GameEvent e;
    e.kind = press >= kPressMouseLeft ? GameEvent::Kind::Button : GameEvent::Kind::Key;
    e.press = press, e.down = now, e.x = x_, e.y = y_;
    e.keyboard = source == kPlayer;  // (a letter that is the number pad's types what that key does, not its own)
    events_.push_back(e);
    if (press == kPressMouseLeft && now) course_x_ = x_, course_y_ = y_, course_wait_ = 0.2f;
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
    for (int k = std::min(int(std::abs(whole)), 4); k > 0; --k) {
        if (own(whole > 0 ? kPressWheelUp : kPressWheelDown, true, false, false)) continue;
        // A menu's lines have no use for the wheel, which turned the view at sea nearer behind them.
        if (ways_.wheel_chooses && scene_ == Scene::Screens && !typing_ && !over_page_) {
            for (const bool down : {true, false}) {
                GameEvent e;
                e.press = uint16_t(whole > 0 ? SDL_SCANCODE_UP : SDL_SCANCODE_DOWN), e.down = down, e.keyboard = false, e.x = x_, e.y = y_;
                events_.push_back(e);
            }
            continue;
        }
        wheel(whole > 0 ? 1.0f : -1.0f);
    }
}

// The character of a key for the game's commands, which tell capitals from small letters. SDL gives the keys of a keyboard
// of other letters (Russian, Greek) the Latin ones by their place.
void GameInput::type(const SDL_Event& e) {
    if (e.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI)) return;
    const bool shift = (e.key.mod & SDL_KMOD_SHIFT) != 0;
    char32_t c = 0;
    if (e.key.key >= SDLK_A && e.key.key <= SDLK_Z) {
        c = e.key.key - (shift ? 32u : 0u);
    } else {
        const SDL_Keycode made = SDL_GetKeyFromScancode(e.key.scancode, shift ? SDL_KMOD_SHIFT : SDL_KMOD_NONE, false);
        if (e.key.scancode >= SDL_SCANCODE_A && e.key.scancode <= SDL_SCANCODE_Z && made >= 0x250 && !(made & SDLK_SCANCODE_MASK))
            c = char32_t((shift ? 'A' : 'a') + (e.key.scancode - SDL_SCANCODE_A));
        else if (made >= 0x20 && made < 0x7F) c = made;
        else if (e.key.scancode == SDL_SCANCODE_KP_PLUS) c = '+';
        else if (e.key.scancode == SDL_SCANCODE_KP_MINUS) c = '-';
    }
    if (!c) return;
    GameEvent text;
    text.kind = GameEvent::Kind::Text, text.text = c;
    events_.push_back(text);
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
            const bool plain = !(e.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI));
            if (!e.key.repeat && bounced(press, e.type == SDL_EVENT_KEY_DOWN, e.key.timestamp / 1'000'000)) return;
            if (e.key.repeat && ignored_[press]) return;
            if (e.type == SDL_EVENT_KEY_UP || plain)
                if (own(press, e.type == SDL_EVENT_KEY_DOWN, e.key.repeat, (e.key.mod & SDL_KMOD_SHIFT) != 0)) return;
            // (The game's letters are made here or by the system: with its own Caps Lock on too, those of a controller were capitals.)
            if (s == SDL_SCANCODE_CAPSLOCK) return;
            if (letter(press, e.type == SDL_EVENT_KEY_DOWN && !(e.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI)), e.key.repeat)) return;
            if (e.type == SDL_EVENT_KEY_UP) return set(kPlayer, press, false);
            // (With Cmd or the Windows key it is the system's: a Mac's Cmd+Shift+3 and Cmd+H come here too, and the game
            // took them for its own 3 and H.)
            if ((e.key.mod & SDL_KMOD_GUI) && s != SDL_SCANCODE_LGUI && s != SDL_SCANCODE_RGUI) return;
            // (Alt+Enter and F11 are the window's: full screen.)
            if ((s == SDL_SCANCODE_F11 && !(e.key.mod & SDL_KMOD_SHIFT)) || ((s == SDL_SCANCODE_RETURN || s == SDL_SCANCODE_KP_ENTER) && (e.key.mod & SDL_KMOD_ALT))) return;
            if (!e.key.repeat) {
                set(kPlayer, press, true);
                if (!typing_) type(e);
                return;
            }
            if (!by_[kPlayer][press] || latches(press)) return;  // held since the menu was up, or going on by itself: none of the game's
            GameEvent again;
            again.press = press, again.down = again.repeat = true, again.x = x_, again.y = y_;
            events_.push_back(again);
            if (!typing_) type(e);
            return;
        }
        case SDL_EVENT_TEXT_INPUT:
            if (!typing_) return;  // (made from the keys: type)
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
            const uint16_t press = kButtons[e.button.button];
            const bool down = e.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            if (bounced(press, down, e.button.timestamp / 1'000'000) || own(press, down, false, false)) return;
            return set(kPlayer, press, down);
        }
        case SDL_EVENT_GAMEPAD_SENSOR_UPDATE:
            if (e.gsensor.sensor == SDL_SENSOR_GYRO) turned(e.gsensor.data[0], e.gsensor.data[1], e.gsensor.sensor_timestamp);
            else if (e.gsensor.sensor == SDL_SENSOR_ACCEL) tilt_ = -e.gsensor.data[0] / SDL_STANDARD_GRAVITY;
            return;
        // (A phone's own has its axes by the phone held upright, however it is held.)
        case SDL_EVENT_SENSOR_UPDATE: {
            const SDL_DisplayOrientation held = SDL_GetCurrentDisplayOrientation(SDL_GetPrimaryDisplay());
            tilt_ = (held == SDL_ORIENTATION_LANDSCAPE ? e.sensor.data[1] : held == SDL_ORIENTATION_LANDSCAPE_FLIPPED ? -e.sensor.data[1] : -e.sensor.data[0]) / SDL_STANDARD_GRAVITY;
            return;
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
    if (place_.w > 0 && place_.h > 0 && swipe(t, (t.x - place_.x) / place_.w, (t.y - place_.y) / place_.h)) return;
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

// It was no swipe: the button goes down where the finger landed.
void GameInput::press_swiped() {
    swipe_ = Swipe::None;
    point(swipe_x_, swipe_y_, (swipe_x_ - x_) * place_.game_width, (swipe_y_ - y_) * place_.game_height);
    finger_press_ = kPressMouseLeft, finger_left_ = 0.08f, finger_new_ = true, finger_ends_ = false;
    set(kFinger, finger_press_, true);
}
// In menus and on pages a finger drawn up or down is the wheel, and one drawn across a page that the wheel scrolls turns it. True: it was that, and
// not the mouse's button held, which it is where it stays in its place.
bool GameInput::swipe(const PictureTouch& t, float x, float y) {
    using Kind = PictureTouch::Kind;
    if (t.kind == Kind::Left && scene_ == Scene::Screens && !typing_ && x >= 0 && x <= 1 && y >= 0 && y <= 1) {
        swipe_ = Swipe::Waits, swipe_x_ = x, swipe_y_ = y, swipe_wait_ = 0.12f;
        return true;
    }
    if (swipe_ == Swipe::None) return false;
    if (t.kind == Kind::Move) {
        constexpr float kNotch = 0.06f, kPage = 0.15f;
        if (const float notches = std::trunc((y - swipe_y_) / kNotch); notches != 0 && swipe_ != Swipe::Done) {
            swipe_y_ += notches * kNotch, swipe_ = Swipe::Turns;
            turn_wheel(notches);
        } else if (swipe_ == Swipe::Waits && !over_page_ && std::abs(x - swipe_x_) > 0.03f) {  // (a slider drawn along)
            press_swiped();
            return false;
        } else if (swipe_ == Swipe::Waits && std::abs(x - swipe_x_) > kPage) {
            swipe_ = Swipe::Done;
            const uint16_t page = x > swipe_x_ ? kPressMouseX1 : kPressMouseX2;  // (as a page is turned: the one before comes from the left)
            set(kFinger, page, true), set(kFinger, page, false);
        }
        swipe_wait_ = 0;
        return true;
    }
    const bool tapped = std::exchange(swipe_, Swipe::None) == Swipe::Waits && t.kind == Kind::Up;
    // (Drawn a little, and to nothing: it was meant for what it began on.)
    if (tapped) touch({Kind::Tap, place_.x + swipe_x_ * place_.w, place_.y + swipe_y_ * place_.h});
    return t.kind == Kind::Up;
}

// The left button held and drawn on: at sea and in a ship battle the game sets a course for a click on the water, so it is
// given one after the other. Where a captain sneaks it knows no mouse at all: there the keys are pressed that bring him to
// the pointer. He stands in the picture's middle, a little below it, and the view turns with him.
void GameInput::follow_pointer(float seconds) {
    const bool held = ways_.follow_pointer && down_[kPressMouseLeft];
    if (held && (scene_ == Scene::Sailing || scene_ == Scene::Battle)) {
        course_wait_ -= seconds;
        if (course_wait_ > 0 || !over_world_ || std::hypot(x_ - course_x_, y_ - course_y_) < 0.02f) return;
        for (const bool down : {false, true}) {
            GameEvent e;
            e.kind = GameEvent::Kind::Button, e.press = kPressMouseLeft, e.down = down, e.x = x_, e.y = y_;
            events_.push_back(e);
        }
        course_x_ = x_, course_y_ = y_, course_wait_ = 0.15f;
        return;
    }
    bool ahead = false, left = false, right = false;
    if (held && scene_ == Scene::Sneaking) {
        constexpr float kMiddle = 0.5f, kStands = 0.64f;
        const float across = (x_ - kMiddle) * (place_.h > 0 ? place_.w / place_.h : 4.0f / 3.0f), up = (kStands - y_) * 1.4f;  // (seen from above, aslant)
        if (std::hypot(across, up) > 0.06f) {
            const float off = std::atan2(across, up);  // from straight ahead, right positive
            const float enough = by_[kWalk][SDL_SCANCODE_KP_4] || by_[kWalk][SDL_SCANCODE_KP_6] ? 0.12f : 0.3f;
            right = off > enough, left = off < -enough, ahead = std::abs(off) < 1.2f;
        }
    }
    for (const auto& [press, on] : {std::pair{uint16_t(SDL_SCANCODE_KP_8), ahead}, std::pair{uint16_t(SDL_SCANCODE_KP_4), left}, std::pair{uint16_t(SDL_SCANCODE_KP_6), right}})
        if (by_[kWalk][press] != on) set(kWalk, press, on);
}

// A controller turned in the hand, in radians a second: up and down round its own axis from left to right, and round the upright one.
void GameInput::turned(float x, float y, uint64_t at) {
    const uint64_t since = at - std::min(std::exchange(turned_at_, at), at);
    if (ways_.gyro == Ways::Gyro::Off || (ways_.gyro == Ways::Gyro::Screens && scene_ != Scene::Screens && scene_ != Scene::Land)) return;
    const float seconds = float(double(since) / 1e9);
    if (seconds <= 0 || seconds > 0.1f || std::hypot(x, y) < 0.035f) return;  // (one that lies still trembles a little)
    const float way = 1.2f * seconds * float(speed_) / 100.0f;  // of the picture's height
    const float dx = -y * way * place_.game_height, dy = -x * way * place_.game_height;
    aimed_ = true;
    point(x_ + dx / std::max(place_.game_width, 1.0f), y_ + dy / std::max(place_.game_height, 1.0f), dx, dy);
}

// (Let go a little straighter than it began.)
void GameInput::steer_by_tilt() {
    const bool on = ways_.tilt && (scene_ == Scene::Sailing || scene_ == Scene::Battle);
    for (const auto& [press, lean] : {std::pair{uint16_t(SDL_SCANCODE_KP_4), -tilt_}, std::pair{uint16_t(SDL_SCANCODE_KP_6), tilt_}})
        if (const bool over = on && lean > (by_[kTilt][press] ? 0.15f : 0.25f); over != by_[kTilt][press]) set(kTilt, press, over);
}

PadState GameInput::all_ports(const Input& input) {
    PadState all;
    for (uint32_t port = 0; port < Input::kPorts; ++port) {
        const PadState s = input.state(port);
        all.buttons |= s.buttons;
        all.extras |= s.extras;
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
    const auto once_more = [&](uint16_t press) {
        GameEvent e;
        e.press = press, e.down = e.repeat = true, e.keyboard = false, e.x = x_, e.y = y_;
        events_.push_back(e);
    };
    if (std::exchange(again_, held) != held || held == kPressNone) again_wait_ = 0.45f;
    else if ((again_wait_ -= seconds) <= 0) again_wait_ = scene_ == Scene::Land ? 0.3f : 0.12f, once_more(held);
    // A blow or a broadside, if the player wants to hold the button for it: the keyboard's own way for its keys.
    uint16_t strike = kPressNone;
    if (ways_.again)
        for (const SDL_Scancode blow : {SDL_SCANCODE_KP_1, SDL_SCANCODE_KP_4, SDL_SCANCODE_KP_5, SDL_SCANCODE_KP_7, SDL_SCANCODE_SPACE, SDL_SCANCODE_F})
            if (wanted[blow] && ((scene_ == Scene::Duel && blow != SDL_SCANCODE_SPACE && blow != SDL_SCANCODE_F) ||
                                  (scene_ == Scene::Battle && (blow == SDL_SCANCODE_KP_5 || blow == SDL_SCANCODE_SPACE)) ||
                                  (scene_ == Scene::Land && blow == SDL_SCANCODE_F))) strike = uint16_t(blow);
    if (std::exchange(strike_, strike) != strike || strike == kPressNone) strike_wait_ = 0.35f;
    else if ((strike_wait_ -= seconds) <= 0) strike_wait_ = 0.25f, once_more(strike);
}

void GameInput::update(const PadState& pad, float seconds) {
    seconds = std::clamp(seconds, 0.0f, 0.1f);
    if ((pointer_rested_ += seconds) > 0.5f) wheel_part_ = 0;
    if (finger_press_) {
        finger_left_ -= seconds;
        if (!std::exchange(finger_new_, false) && finger_ends_ && finger_left_ <= 0) set(kFinger, std::exchange(finger_press_, kPressNone), false);
    }
    for (auto& [press, left] : taps_)
        if ((left -= seconds) <= 0) set(kTap, press, false);
    std::erase_if(taps_, [](const auto& t) { return t.second <= 0; });
    if (swipe_ == Swipe::Waits && swipe_wait_ > 0 && (swipe_wait_ -= seconds) <= 0) {  // (it rests where it is: the button held)
        press_swiped();
    }
    follow_pointer(seconds);
    steer_by_tilt();
    std::bitset<kPressCount> wanted;
    // Back held at sea: the buttons are others then, and it is itself only when let go again with none of them pressed.
    const bool layer = ways_.back_layer && follows_ && scene_ == Scene::Sailing && usual_[kCtlBack];
    const bool back = layer && control_push(pad, kCtlBack) >= 0.5f;
    if (back) {
        if (!pushed_[kCtlBack]) back_used_ = false, back_held_ = 0;
        back_held_ += seconds;
    } else if (layer && pushed_[kCtlBack] && !std::exchange(back_used_, true) && back_held_ < 0.6f) {
        for (size_t k = 0; k < kSceneActionCount; ++k)
            if (std::string_view(kSceneActions[k].name) == "sail_telescope") tap(uint16_t(k));
    }
    for (size_t k = 0; k < extra_presses_.size(); ++k)
        if ((extra_pushed_[k] = (pad.extras >> k & 1) != 0))
            for (const uint16_t press : extra_presses_[k])
                if (!pointer_press(press)) wanted.set(press);
    float right = 0, down = 0;
    for (uint32_t c = 0; c < kControlCount; ++c) {
        const float push = control_push(pad, Control(c));
        // Pressed past half way, let go below three eighths: one resting at the line doesn't chatter.
        const bool was = pushed_[c];
        const float line = c == kCtlLeftTrigger || c == kCtlRightTrigger ? float(ways_.trigger_point) / 100.0f : 0.5f;
        pushed_[c] = push >= (was ? 0.75f * line : line);
        // (What it presses is settled as it is pushed: a button still held as the next scene begins isn't pressed there.)
        const std::vector<uint16_t>& own = presses_of(c);
        if (pushed_[c] && !was) {
            if (scene_ == Scene::Screens && steers(c)) aimed_ = false;
            holding_[c] = own;
            if (layer && c == kCtlBack) {
                holding_[c].clear();
            } else if (back) {
                if (const auto* const second = std::ranges::find(kSecond, Control(c), &Second::control); second != std::end(kSecond)) {
                    holding_[c].clear();
                    for (const uint16_t press : second->presses)
                        if (press) holding_[c].push_back(press);
                    back_used_ = true;
                }
            }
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
    // (Shift before the letter it makes a capital, and after it.)
    if (wanted[SDL_SCANCODE_LSHIFT] && !by_[kController][SDL_SCANCODE_LSHIFT]) set(kController, SDL_SCANCODE_LSHIFT, true);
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
    own_held_.clear(), taps_.clear(), ignored_.reset(), let_go_at_.clear();
    swipe_ = Swipe::None, back_used_ = true;
    helm_ = 0, way_ = way_next_ = again_ = kPressNone;
    for (uint8_t source : {kPlayer, kController, kFinger, kLetter, kTouchpad, kOwn, kLatch, kWalk, kTilt, kTap, kRest})
        for (uint16_t press = 1; press < kPressWheelUp; ++press)
            if (by_[source][press]) set(Source(source), press, false);
}

std::vector<GameEvent> GameInput::take() { return std::exchange(events_, {}); }

}  // namespace qilin::platform
