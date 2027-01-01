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

void GameInput::set_keys(const std::vector<std::string> (&names)[kControlCount]) {
    for (uint32_t c = 0; c < kControlCount; ++c) {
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
    e.keyboard = source == kPlayer;
    events_.push_back(e);
}

void GameInput::point(float x, float y, float dx, float dy) {
    x_ = std::clamp(x, 0.0f, 1.0f), y_ = std::clamp(y, 0.0f, 1.0f);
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

void GameInput::on_event(const SDL_Event& e) {
    const auto across = [&](float x) { return place_.w > 0 ? (x - place_.x) / place_.w : x_; };
    const auto along = [&](float y) { return place_.h > 0 ? (y - place_.y) / place_.h : y_; };
    switch (e.type) {
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP: {
            const SDL_Scancode s = e.key.scancode;
            if (s <= SDL_SCANCODE_UNKNOWN || s >= SDL_SCANCODE_COUNT) return;
            const uint16_t press = uint16_t(s);
            if (e.type == SDL_EVENT_KEY_UP) return set(kPlayer, press, false);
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
            return point(across(e.motion.x), along(e.motion.y), place_.w > 0 ? e.motion.xrel / place_.w * place_.game_width : 0,
                         place_.h > 0 ? e.motion.yrel / place_.h * place_.game_height : 0);
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP: {
            if (e.button.which == SDL_TOUCH_MOUSEID) return;
            static constexpr uint16_t kButtons[] = {kPressNone, kPressMouseLeft, kPressMouseMiddle, kPressMouseRight, kPressMouseX1, kPressMouseX2};
            if (e.button.button >= std::size(kButtons)) return;
            if (const float x = across(e.button.x), y = along(e.button.y); std::clamp(x, 0.0f, 1.0f) != x_ || std::clamp(y, 0.0f, 1.0f) != y_)
                point(x, y, 0, 0);
            return set(kPlayer, kButtons[e.button.button], e.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
        }
        case SDL_EVENT_MOUSE_WHEEL: return wheel(e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -e.wheel.y : e.wheel.y);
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
    const float fx = (t.x - place_.x) / place_.w, fy = (t.y - place_.y) / place_.h;
    const float x = std::clamp(fx, 0.0f, 1.0f), y = std::clamp(fy, 0.0f, 1.0f);
    const auto there = [&] { point(x, y, (x - x_) * place_.game_width, (y - y_) * place_.game_height); };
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

void GameInput::update(const PadState& pad, float seconds) {
    seconds = std::clamp(seconds, 0.0f, 0.1f);
    if (finger_press_) {
        finger_left_ -= seconds;
        if (!std::exchange(finger_new_, false) && finger_ends_ && finger_left_ <= 0) set(kFinger, std::exchange(finger_press_, kPressNone), false);
    }
    std::bitset<kPressCount> wanted;
    float right = 0, down = 0;
    for (uint32_t c = 0; c < kControlCount; ++c) {
        const float push = control_push(pad, Control(c));
        // Pressed past half way, let go below three eighths: one resting at the line doesn't chatter.
        pushed_[c] = push >= (pushed_[c] ? 0.375f : 0.5f);
        for (const uint16_t press : presses_[c]) {
            switch (press) {
                case kPressPointerUp: down -= push; break;
                case kPressPointerDown: down += push; break;
                case kPressPointerLeft: right -= push; break;
                case kPressPointerRight: right += push; break;
                default:
                    if (pushed_[c]) wanted.set(press);
            }
        }
    }
    for (uint16_t press = 1; press < kPressWheelUp; ++press)
        if (wanted[press] != by_[kController][press]) set(kController, press, wanted[press]);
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
        const float way = capped * capped / length * seconds * float(speed_) / 100.0f * place_.game_height;
        const float dx = right * way, dy = down * way;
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
    for (uint8_t source : {kPlayer, kController, kFinger})
        for (uint16_t press = 1; press < kPressWheelUp; ++press)
            if (by_[source][press]) set(Source(source), press, false);
}

std::vector<GameEvent> GameInput::take() { return std::exchange(events_, {}); }

}  // namespace qilin::platform
