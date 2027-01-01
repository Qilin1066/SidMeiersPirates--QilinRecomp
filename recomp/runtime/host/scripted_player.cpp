#include "scripted_player.hpp"

#include <SDL3/SDL.h>

#include <cstring>
#include <iterator>

#include "platform/game_input.hpp"

namespace qilin::host {
namespace {
SDL_Event event_of(SDL_EventType type) {
    SDL_Event e;
    std::memset(&e, 0, sizeof e);
    e.type = type;
    return e;
}
uint16_t modifier_of(SDL_Scancode s) {
    switch (s) {
        case SDL_SCANCODE_LSHIFT: return SDL_KMOD_LSHIFT;
        case SDL_SCANCODE_RSHIFT: return SDL_KMOD_RSHIFT;
        case SDL_SCANCODE_LCTRL: return SDL_KMOD_LCTRL;
        case SDL_SCANCODE_RCTRL: return SDL_KMOD_RCTRL;
        case SDL_SCANCODE_LALT: return SDL_KMOD_LALT;
        case SDL_SCANCODE_RALT: return SDL_KMOD_RALT;
        default: return 0;
    }
}
}  // namespace

void ScriptedPlayer::key(uint16_t press, bool down) {
    using namespace platform;
    const SDL_WindowID id = SDL_GetWindowID(window_);
    if (press >= kPressWheelUp) {
        if (!down || press > kPressWheelDown) return;
        SDL_Event e = event_of(SDL_EVENT_MOUSE_WHEEL);
        e.wheel.windowID = id, e.wheel.which = 1;
        e.wheel.y = press == kPressWheelUp ? 1.0f : -1.0f;
        e.wheel.mouse_x = x_, e.wheel.mouse_y = y_;
        SDL_PushEvent(&e);
        return;
    }
    if (press >= kPressMouseLeft) {
        static constexpr Uint8 kButtons[] = {SDL_BUTTON_LEFT, SDL_BUTTON_RIGHT, SDL_BUTTON_MIDDLE, SDL_BUTTON_X1,
                                             SDL_BUTTON_X2};
        const size_t which = size_t(press - kPressMouseLeft);
        if (which >= std::size(kButtons)) return;
        SDL_Event e = event_of(down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP);
        e.button.windowID = id, e.button.which = 1, e.button.button = kButtons[which];
        e.button.down = down, e.button.clicks = 1, e.button.x = x_, e.button.y = y_;
        buttons_ = down ? buttons_ | SDL_BUTTON_MASK(kButtons[which]) : buttons_ & ~SDL_BUTTON_MASK(kButtons[which]);
        SDL_PushEvent(&e);
        return;
    }
    const SDL_Scancode s = SDL_Scancode(press);
    const uint16_t modifier = modifier_of(s);
    modifiers_ = uint16_t(down ? modifiers_ | modifier : modifiers_ & ~modifier);
    SDL_Event e = event_of(down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP);
    e.key.windowID = id, e.key.which = 1, e.key.scancode = s, e.key.down = down, e.key.mod = modifiers_;
    e.key.key = SDL_GetKeyFromScancode(s, SDL_KMOD_NONE, false);
    SDL_PushEvent(&e);
    if (!down || (modifiers_ & (SDL_KMOD_CTRL | SDL_KMOD_ALT))) return;
    const SDL_Keycode typed = SDL_GetKeyFromScancode(s, modifiers_, false);
    if (typed >= 32 && typed < 127) text(std::string(1, char(typed)));
}

void ScriptedPlayer::pointer(float x, float y) {
    SDL_Event e = event_of(SDL_EVENT_MOUSE_MOTION);
    e.motion.windowID = SDL_GetWindowID(window_), e.motion.which = 1, e.motion.state = buttons_;
    e.motion.x = x, e.motion.y = y, e.motion.xrel = x - x_, e.motion.yrel = y - y_;
    x_ = x, y_ = y;
    SDL_PushEvent(&e);
}

void ScriptedPlayer::text(const std::string& utf8) {
    typed_.push_back(utf8);
    if (typed_.size() > 4096) typed_.pop_front();
    SDL_Event e = event_of(SDL_EVENT_TEXT_INPUT);
    e.text.windowID = SDL_GetWindowID(window_), e.text.text = typed_.back().c_str();
    SDL_PushEvent(&e);
}

void ScriptedPlayer::focus(bool there) {
    SDL_Event e = event_of(there ? SDL_EVENT_WINDOW_FOCUS_GAINED : SDL_EVENT_WINDOW_FOCUS_LOST);
    e.window.windowID = SDL_GetWindowID(window_);
    SDL_PushEvent(&e);
}

void ScriptedPlayer::close() {
    SDL_Event e = event_of(SDL_EVENT_WINDOW_CLOSE_REQUESTED);
    e.window.windowID = SDL_GetWindowID(window_);
    SDL_PushEvent(&e);
}

bool ScriptedPlayer::plug(std::string* why) {
    if (pad_) return true;
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.name = "The script's controller";
    pad_id_ = SDL_AttachVirtualJoystick(&desc);
    pad_ = pad_id_ ? SDL_OpenJoystick(pad_id_) : nullptr;
    if (!pad_) return *why = SDL_GetError(), unplug(), false;
    for (const int axis : {SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER})
        SDL_SetJoystickVirtualAxis(pad_, axis, SDL_JOYSTICK_AXIS_MIN);
    return true;
}

void ScriptedPlayer::unplug() {
    if (pad_) SDL_CloseJoystick(pad_);
    if (pad_id_) SDL_DetachVirtualJoystick(pad_id_);
    pad_ = nullptr, pad_id_ = 0;
}

void ScriptedPlayer::hold(platform::Control control, bool down) {
    using namespace platform;
    if (!pad_) return;
    const auto axis = [&](int which, int pushed, int rest) {
        SDL_SetJoystickVirtualAxis(pad_, which, Sint16(down ? pushed : rest));
    };
    const auto button = [&](int which) { SDL_SetJoystickVirtualButton(pad_, which, down); };
    switch (control) {
        case kCtlA: return button(SDL_GAMEPAD_BUTTON_SOUTH);
        case kCtlB: return button(SDL_GAMEPAD_BUTTON_EAST);
        case kCtlX: return button(SDL_GAMEPAD_BUTTON_WEST);
        case kCtlY: return button(SDL_GAMEPAD_BUTTON_NORTH);
        case kCtlBlack: return button(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
        case kCtlWhite: return button(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
        case kCtlLeftTrigger: return axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_JOYSTICK_AXIS_MAX, SDL_JOYSTICK_AXIS_MIN);
        case kCtlRightTrigger:
            return axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, SDL_JOYSTICK_AXIS_MAX, SDL_JOYSTICK_AXIS_MIN);
        case kCtlStart: return button(SDL_GAMEPAD_BUTTON_START);
        case kCtlBack: return button(SDL_GAMEPAD_BUTTON_BACK);
        case kCtlUp: return button(SDL_GAMEPAD_BUTTON_DPAD_UP);
        case kCtlDown: return button(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
        case kCtlLeft: return button(SDL_GAMEPAD_BUTTON_DPAD_LEFT);
        case kCtlRight: return button(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
        case kCtlLeftStickUp: return axis(SDL_GAMEPAD_AXIS_LEFTY, SDL_JOYSTICK_AXIS_MIN, 0);
        case kCtlLeftStickDown: return axis(SDL_GAMEPAD_AXIS_LEFTY, SDL_JOYSTICK_AXIS_MAX, 0);
        case kCtlLeftStickLeft: return axis(SDL_GAMEPAD_AXIS_LEFTX, SDL_JOYSTICK_AXIS_MIN, 0);
        case kCtlLeftStickRight: return axis(SDL_GAMEPAD_AXIS_LEFTX, SDL_JOYSTICK_AXIS_MAX, 0);
        case kCtlRightStickUp: return axis(SDL_GAMEPAD_AXIS_RIGHTY, SDL_JOYSTICK_AXIS_MIN, 0);
        case kCtlRightStickDown: return axis(SDL_GAMEPAD_AXIS_RIGHTY, SDL_JOYSTICK_AXIS_MAX, 0);
        case kCtlRightStickLeft: return axis(SDL_GAMEPAD_AXIS_RIGHTX, SDL_JOYSTICK_AXIS_MIN, 0);
        case kCtlRightStickRight: return axis(SDL_GAMEPAD_AXIS_RIGHTX, SDL_JOYSTICK_AXIS_MAX, 0);
        case kCtlLeftThumb: return button(SDL_GAMEPAD_BUTTON_LEFT_STICK);
        case kCtlRightThumb: return button(SDL_GAMEPAD_BUTTON_RIGHT_STICK);
        default: return;
    }
}

}  // namespace qilin::host
