#include "pe32_diagnostic_input.hpp"

#include "win32_clock.hpp"

#include <windows.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <bit>
#include <format>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>

namespace pirates {
namespace {

using Json = nlohmann::json;
using Event = DiagnosticInputEvent;
using Kind = Event::Kind;

// The PC executable reads its keyboard and mouse only through user32. Its main loop at 0x42e1d0 runs PeekMessageA,
// TranslateMessage and DispatchMessageA. The filter at 0x42c170 latches WM_KEYDOWN, lets WM_CHAR override it, and
// takes the pointer from the client coordinates of mouse messages. The map camera at 0x42d9a0 and the key bindings
// at 0x42d500 poll GetAsyncKeyState. There is no DirectInput or XInput import, and only joyGetPosEx reads joysticks.
struct Key {
    std::string_view name;
    std::uint8_t code;
    std::uint8_t scan;
    bool extended;
    char normal;
    char shifted;
};
constexpr std::array keys{
    Key{"Escape", VK_ESCAPE, 0x01, false, 0x1b, 0x1b}, Key{"1", '1', 0x02, false, '1', '!'},
    Key{"2", '2', 0x03, false, '2', '@'}, Key{"3", '3', 0x04, false, '3', '#'}, Key{"4", '4', 0x05, false, '4', '$'},
    Key{"5", '5', 0x06, false, '5', '%'}, Key{"6", '6', 0x07, false, '6', '^'}, Key{"7", '7', 0x08, false, '7', '&'},
    Key{"8", '8', 0x09, false, '8', '*'}, Key{"9", '9', 0x0a, false, '9', '('}, Key{"0", '0', 0x0b, false, '0', ')'},
    Key{"Minus", VK_OEM_MINUS, 0x0c, false, '-', '_'}, Key{"Plus", VK_OEM_PLUS, 0x0d, false, '=', '+'},
    Key{"Backspace", VK_BACK, 0x0e, false, '\b', '\b'}, Key{"Tab", VK_TAB, 0x0f, false, '\t', '\t'},
    Key{"Q", 'Q', 0x10, false, 'q', 'Q'}, Key{"W", 'W', 0x11, false, 'w', 'W'}, Key{"E", 'E', 0x12, false, 'e', 'E'},
    Key{"R", 'R', 0x13, false, 'r', 'R'}, Key{"T", 'T', 0x14, false, 't', 'T'}, Key{"Y", 'Y', 0x15, false, 'y', 'Y'},
    Key{"U", 'U', 0x16, false, 'u', 'U'}, Key{"I", 'I', 0x17, false, 'i', 'I'}, Key{"O", 'O', 0x18, false, 'o', 'O'},
    Key{"P", 'P', 0x19, false, 'p', 'P'}, Key{"LeftBracket", VK_OEM_4, 0x1a, false, '[', '{'},
    Key{"RightBracket", VK_OEM_6, 0x1b, false, ']', '}'}, Key{"Enter", VK_RETURN, 0x1c, false, '\r', '\r'},
    Key{"Ctrl", VK_CONTROL, 0x1d, false, 0, 0}, Key{"A", 'A', 0x1e, false, 'a', 'A'},
    Key{"S", 'S', 0x1f, false, 's', 'S'}, Key{"D", 'D', 0x20, false, 'd', 'D'}, Key{"F", 'F', 0x21, false, 'f', 'F'},
    Key{"G", 'G', 0x22, false, 'g', 'G'}, Key{"H", 'H', 0x23, false, 'h', 'H'}, Key{"J", 'J', 0x24, false, 'j', 'J'},
    Key{"K", 'K', 0x25, false, 'k', 'K'}, Key{"L", 'L', 0x26, false, 'l', 'L'},
    Key{"Semicolon", VK_OEM_1, 0x27, false, ';', ':'}, Key{"Quote", VK_OEM_7, 0x28, false, '\'', '"'},
    Key{"Backquote", VK_OEM_3, 0x29, false, '`', '~'}, Key{"Shift", VK_SHIFT, 0x2a, false, 0, 0},
    Key{"Backslash", VK_OEM_5, 0x2b, false, '\\', '|'}, Key{"Z", 'Z', 0x2c, false, 'z', 'Z'},
    Key{"X", 'X', 0x2d, false, 'x', 'X'}, Key{"C", 'C', 0x2e, false, 'c', 'C'}, Key{"V", 'V', 0x2f, false, 'v', 'V'},
    Key{"B", 'B', 0x30, false, 'b', 'B'}, Key{"N", 'N', 0x31, false, 'n', 'N'}, Key{"M", 'M', 0x32, false, 'm', 'M'},
    Key{"Comma", VK_OEM_COMMA, 0x33, false, ',', '<'}, Key{"Period", VK_OEM_PERIOD, 0x34, false, '.', '>'},
    Key{"Slash", VK_OEM_2, 0x35, false, '/', '?'}, Key{"NumpadMultiply", VK_MULTIPLY, 0x37, false, '*', '*'},
    Key{"Alt", VK_MENU, 0x38, false, 0, 0}, Key{"Space", VK_SPACE, 0x39, false, ' ', ' '},
    Key{"CapsLock", VK_CAPITAL, 0x3a, false, 0, 0}, Key{"F1", VK_F1, 0x3b, false, 0, 0},
    Key{"F2", VK_F2, 0x3c, false, 0, 0}, Key{"F3", VK_F3, 0x3d, false, 0, 0}, Key{"F4", VK_F4, 0x3e, false, 0, 0},
    Key{"F5", VK_F5, 0x3f, false, 0, 0}, Key{"F6", VK_F6, 0x40, false, 0, 0}, Key{"F7", VK_F7, 0x41, false, 0, 0},
    Key{"F8", VK_F8, 0x42, false, 0, 0}, Key{"F9", VK_F9, 0x43, false, 0, 0}, Key{"F10", VK_F10, 0x44, false, 0, 0},
    Key{"NumLock", VK_NUMLOCK, 0x45, true, 0, 0}, Key{"ScrollLock", VK_SCROLL, 0x46, false, 0, 0},
    Key{"F11", VK_F11, 0x57, false, 0, 0}, Key{"F12", VK_F12, 0x58, false, 0, 0},
    Key{"Home", VK_HOME, 0x47, true, 0, 0}, Key{"Up", VK_UP, 0x48, true, 0, 0},
    Key{"PageUp", VK_PRIOR, 0x49, true, 0, 0}, Key{"Left", VK_LEFT, 0x4b, true, 0, 0},
    Key{"Right", VK_RIGHT, 0x4d, true, 0, 0}, Key{"End", VK_END, 0x4f, true, 0, 0},
    Key{"Down", VK_DOWN, 0x50, true, 0, 0}, Key{"PageDown", VK_NEXT, 0x51, true, 0, 0},
    Key{"Insert", VK_INSERT, 0x52, true, 0, 0}, Key{"Delete", VK_DELETE, 0x53, true, 0, 0},
    Key{"Numpad7", VK_NUMPAD7, 0x47, false, '7', '7'}, Key{"Numpad8", VK_NUMPAD8, 0x48, false, '8', '8'},
    Key{"Numpad9", VK_NUMPAD9, 0x49, false, '9', '9'}, Key{"NumpadSubtract", VK_SUBTRACT, 0x4a, false, '-', '-'},
    Key{"Numpad4", VK_NUMPAD4, 0x4b, false, '4', '4'}, Key{"Numpad5", VK_NUMPAD5, 0x4c, false, '5', '5'},
    Key{"Numpad6", VK_NUMPAD6, 0x4d, false, '6', '6'}, Key{"NumpadAdd", VK_ADD, 0x4e, false, '+', '+'},
    Key{"Numpad1", VK_NUMPAD1, 0x4f, false, '1', '1'}, Key{"Numpad2", VK_NUMPAD2, 0x50, false, '2', '2'},
    Key{"Numpad3", VK_NUMPAD3, 0x51, false, '3', '3'}, Key{"Numpad0", VK_NUMPAD0, 0x52, false, '0', '0'},
    Key{"NumpadDecimal", VK_DECIMAL, 0x53, false, '.', '.'}, Key{"NumpadDivide", VK_DIVIDE, 0x35, true, '/', '/'},
};

const Key* find_key(std::uint32_t code) noexcept {
    const auto found = std::ranges::find(keys, code, &Key::code);
    return found == keys.end() ? nullptr : &*found;
}

bool letter(const Key& key) noexcept { return key.code >= 'A' && key.code <= 'Z'; }

struct Button {
    std::string_view name;
    std::uint32_t key;
    std::uint32_t flag;
    std::uint32_t down_message;
    std::uint32_t up_message;
};
constexpr std::array buttons{
    Button{"left", VK_LBUTTON, MK_LBUTTON, WM_LBUTTONDOWN, WM_LBUTTONUP},
    Button{"right", VK_RBUTTON, MK_RBUTTON, WM_RBUTTONDOWN, WM_RBUTTONUP},
    Button{"middle", VK_MBUTTON, MK_MBUTTON, WM_MBUTTONDOWN, WM_MBUTTONUP},
};

Event read_event(const Json& source) {
    if (!source.is_object()) { throw std::invalid_argument("expected an object"); }
    std::size_t known = 2; // The due time and the type.
    const auto integer = [&](const char* name, std::int64_t minimum, std::int64_t maximum) {
        const auto value = source.find(name);
        if (value == source.end() || !value->is_number_integer() ||
            (value->is_number_unsigned() && value->get<std::uint64_t>() > std::uint64_t{INT64_MAX}) ||
            value->get<std::int64_t>() < minimum || value->get<std::int64_t>() > maximum) {
            throw std::invalid_argument(std::format("\"{}\" must be an integer from {} to {}", name, minimum, maximum));
        }
        return value->get<std::int64_t>();
    };
    const auto text = [&](const char* name) {
        const auto value = source.find(name);
        if (value == source.end() || !value->is_string()) {
            throw std::invalid_argument(std::format("\"{}\" must be a string", name));
        }
        return value->get<std::string>();
    };
    Event event;
    event.due_frame = source.contains("frame");
    if (event.due_frame == source.contains("ms")) {
        throw std::invalid_argument("expected one of \"ms\" and \"frame\"");
    }
    event.due = static_cast<std::uint64_t>(integer(event.due_frame ? "frame" : "ms", 0, 1'000'000'000));
    constexpr std::array<std::pair<std::string_view, Kind>, 8> types{{
        {"key_down", Kind::key_down}, {"key_up", Kind::key_up}, {"char", Kind::character},
        {"mouse_move", Kind::mouse_move}, {"button_down", Kind::button_down}, {"button_up", Kind::button_up},
        {"wheel", Kind::wheel}, {"quit", Kind::quit}}};
    const auto name = text("type");
    const auto type = std::ranges::find(types, name, &std::pair<std::string_view, Kind>::first);
    if (type == types.end()) { throw std::invalid_argument(std::format("unknown type \"{}\"", name)); }
    event.kind = type->second;
    switch (event.kind) {
    case Kind::key_down: case Kind::key_up: {
        ++known;
        const bool named = source.contains("key") && source["key"].is_string();
        const auto key = named ? std::ranges::find(keys, text("key"), &Key::name) :
                                 std::ranges::find(keys, integer("key", 1, 254), &Key::code);
        if (key == keys.end()) {
            throw std::invalid_argument(std::format("unsupported key {}", source["key"].dump()));
        }
        event.code = key->code;
        break;
    }
    case Kind::character:
        ++known;
        if (source.contains("char") && source["char"].is_string()) {
            const auto value = text("char");
            if (value.size() != 1 || static_cast<unsigned char>(value[0]) >= 0x80) {
                throw std::invalid_argument("\"char\" must be one ASCII character or a code");
            }
            event.code = static_cast<unsigned char>(value[0]);
        } else {
            event.code = static_cast<std::uint32_t>(integer("char", 1, 255));
        }
        break;
    case Kind::mouse_move:
        known += 2;
        event.x = static_cast<std::int32_t>(integer("x", INT16_MIN, INT16_MAX));
        event.y = static_cast<std::int32_t>(integer("y", INT16_MIN, INT16_MAX));
        break;
    case Kind::button_down: case Kind::button_up: {
        ++known;
        const auto button = std::ranges::find(buttons, text("button"), &Button::name);
        if (button == buttons.end()) { throw std::invalid_argument("\"button\" must be left, right or middle"); }
        event.code = button->key;
        break;
    }
    case Kind::wheel:
        ++known;
        event.x = static_cast<std::int32_t>(integer("delta", INT16_MIN, INT16_MAX));
        break;
    case Kind::quit:
        break;
    }
    if (source.size() != known) { throw std::invalid_argument(std::format("unknown field for {}", name)); }
    return event;
}

std::uint32_t pack_point(std::int32_t x, std::int32_t y) noexcept {
    return static_cast<std::uint16_t>(x) | (std::uint32_t{static_cast<std::uint16_t>(y)} << 16);
}

} // namespace

std::vector<DiagnosticInputEvent> read_input_script(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) { throw std::runtime_error("Could not open the input script"); }
    const std::string text{std::istreambuf_iterator<char>(stream), {}};
    if (stream.bad()) { throw std::runtime_error("Could not read the input script"); }

    std::vector<Event> result;
    std::size_t number = 1;
    try {
        const auto first = text.find_first_not_of(" \t\r\n");
        if (first != std::string::npos && text[first] == '[') {
            for (const auto& entry : Json::parse(text)) {
                result.push_back(read_event(entry));
                ++number;
            }
        } else {
            for (std::size_t begin = 0; begin < text.size();) {
                const auto end = std::min(text.find('\n', begin), text.size());
                const auto line = std::string_view(text).substr(begin, end - begin);
                begin = end + 1;
                if (line.find_first_not_of(" \t\r") == std::string_view::npos) { continue; }
                result.push_back(read_event(Json::parse(line)));
                ++number;
            }
        }
    } catch (const std::exception& error) {
        throw std::invalid_argument(std::format("Input script event {}: {}", number, error.what()));
    }
    if (result.empty()) { throw std::invalid_argument("The input script has no events"); }
    return result;
}

DiagnosticInput::DiagnosticInput(std::vector<DiagnosticInputEvent> script, Win32Thunks& thunks, ManualWin32Clock& clock,
                                 const std::uint64_t& frames)
    : script_(std::move(script)), thunks_(thunks), clock_(clock), frames_(frames) {}

std::uint32_t DiagnosticInput::milliseconds() const {
    return static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(clock_.elapsed()).count());
}

bool DiagnosticInput::due(const DiagnosticInputEvent& event) const {
    return event.due_frame ? frames_ >= event.due : clock_.elapsed() >= std::chrono::milliseconds(event.due);
}

void DiagnosticInput::update() {
    while (next_ < script_.size() && due(script_[next_]) && deliver(script_[next_])) { ++next_; }
}

void DiagnosticInput::wait_for_message(std::string_view caller) {
    for (;;) {
        update();
        if (thunks_.thread_message_pending()) { return; }
        if (next_ == script_.size() || script_[next_].due_frame || due(script_[next_])) {
            throw std::runtime_error(std::format("{} would wait forever: the message queue is empty and no timed "
                                                 "input can arrive", caller));
        }
        clock_.advance(std::chrono::milliseconds(script_[next_].due) - clock_.elapsed());
    }
}

// Returns false while the guest has no primary window to receive the event.
bool DiagnosticInput::deliver(const DiagnosticInputEvent& event) {
    switch (event.kind) {
    case Kind::key_down: case Kind::key_up:
        return deliver_key(event);
    case Kind::character:
        if (!thunks_.primary_window()) { return false; }
        thunks_.post_primary_host_window_message({WM_CHAR, event.code, 1, milliseconds()});
        return true;
    case Kind::quit:
        if (!thunks_.primary_window()) { return false; }
        thunks_.post_primary_host_window_message({WM_CLOSE, 0, 0, milliseconds()});
        return true;
    default:
        return deliver_mouse(event);
    }
}

void DiagnosticInput::press(std::uint32_t key, bool is_down) {
    auto& state = async_[key];
    if (is_down) {
        state = 0x8000u | (down(key) ? state & 1u : 1u); // Bit 0 records a press since the last query.
    } else {
        state &= 1u;
    }
}

bool DiagnosticInput::deliver_key(const DiagnosticInputEvent& event) {
    if (!thunks_.primary_window()) { return false; }
    const auto& key = *find_key(event.code);
    const bool pressed = event.kind == Kind::key_down;
    const bool was_down = down(key.code);
    press(key.code, pressed);
    // The script's modifiers are the left ones.
    if (key.code == VK_SHIFT) { press(VK_LSHIFT, pressed); }
    if (key.code == VK_CONTROL) { press(VK_LCONTROL, pressed); }
    if (key.code == VK_MENU) { press(VK_LMENU, pressed); }

    const bool context = key.code == VK_MENU ? pressed : down(VK_MENU);
    // F10 and every key pressed with Alt, but not with Ctrl, are system keys.
    const bool system = key.code == VK_F10 || ((key.code == VK_MENU || down(VK_MENU)) && !down(VK_CONTROL));
    const auto lparam = 1u | (std::uint32_t{key.scan} << 16) | (key.extended ? 1u << 24 : 0u) |
                        (context ? 1u << 29 : 0u) | (was_down ? 1u << 30 : 0u) | (pressed ? 0u : 1u << 31);
    const std::uint32_t message = pressed ? (system ? WM_SYSKEYDOWN : WM_KEYDOWN) : (system ? WM_SYSKEYUP : WM_KEYUP);
    thunks_.post_primary_host_window_message({message, key.code, std::bit_cast<std::int32_t>(lparam), milliseconds()});
    return true;
}

// Presses never become double clicks, whatever their distance in time.
bool DiagnosticInput::deliver_mouse(const DiagnosticInputEvent& event) {
    const auto window = thunks_.primary_window();
    if (!window) { return false; }
    std::uint32_t message = WM_MOUSEMOVE;
    if (event.kind == Kind::mouse_move) {
        x_ = event.x;
        y_ = event.y;
    } else if (event.kind == Kind::wheel) {
        message = WM_MOUSEWHEEL;
    } else {
        const bool pressed = event.kind == Kind::button_down;
        const auto& button = *std::ranges::find(buttons, event.code, &Button::key);
        press(button.key, pressed);
        message = pressed ? button.down_message : button.up_message;
    }
    std::uint32_t flags = (down(VK_SHIFT) ? MK_SHIFT : 0u) | (down(VK_CONTROL) ? MK_CONTROL : 0u);
    for (const auto& button : buttons) { flags |= down(button.key) ? button.flag : 0u; }
    const auto screen_x = window->client_x + x_;
    const auto screen_y = window->client_y + y_;
    const bool wheel = event.kind == Kind::wheel;
    const auto wparam = wheel ? flags | (std::uint32_t{static_cast<std::uint16_t>(event.x)} << 16) : flags;
    const auto lparam = wheel ? pack_point(screen_x, screen_y) : pack_point(x_, y_);
    thunks_.post_primary_host_window_message({message, wparam, std::bit_cast<std::int32_t>(lparam), milliseconds(),
                                              screen_x, screen_y});
    return true;
}

void DiagnosticInput::message_removed(std::uint32_t message, std::uint32_t wparam) noexcept {
    const auto change = [&](std::uint32_t key, bool pressed) {
        auto& state = state_[key & 0xffu];
        if (!pressed) {
            state &= ~0x8000u;
        } else if (!(state & 0x8000u)) {
            state = (state ^ 1u) | 0x8000u;
        }
    };
    if (message == WM_KEYDOWN || message == WM_SYSKEYDOWN || message == WM_KEYUP || message == WM_SYSKEYUP) {
        const bool pressed = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
        change(wparam, pressed);
        if (wparam == VK_SHIFT) { change(VK_LSHIFT, pressed); }
        if (wparam == VK_CONTROL) { change(VK_LCONTROL, pressed); }
        if (wparam == VK_MENU) { change(VK_LMENU, pressed); }
        return;
    }
    for (const auto& button : buttons) {
        if (message == button.down_message || message == button.up_message) {
            change(button.key, message == button.down_message);
        }
    }
}

bool DiagnosticInput::translate(const X86WindowMessage& message) {
    if (message.message == WM_KEYUP || message.message == WM_SYSKEYUP) { return true; }
    if (message.message != WM_KEYDOWN && message.message != WM_SYSKEYDOWN) { return false; }
    const auto* key = find_key(message.wparam);
    if (!key) {
        throw std::runtime_error(std::format("Diagnostic TranslateMessage has no layout entry for virtual key 0x{:02x}",
                                             message.wparam));
    }
    const auto held = [&](std::uint32_t code) { return (state_[code] & 0x8000u) != 0; };
    const bool capital = letter(*key) && (state_[VK_CAPITAL] & 1u);
    auto character = static_cast<unsigned char>(held(VK_SHIFT) != capital ? key->shifted : key->normal);
    if (held(VK_CONTROL)) {
        if (held(VK_MENU)) {
            character = 0;
        } else if (letter(*key)) {
            character = static_cast<unsigned char>(key->code - 'A' + 1);
        } else {
            switch (key->code) {
            case VK_BACK: character = 0x7f; break;
            case VK_RETURN: character = '\n'; break;
            case VK_OEM_4: character = 0x1b; break;
            case VK_OEM_5: character = 0x1c; break;
            case VK_OEM_6: character = 0x1d; break;
            case VK_ESCAPE: case VK_SPACE: break;
            default: character = 0; break;
            }
        }
    }
    if (character) {
        auto translated = message;
        translated.message = message.message == WM_KEYDOWN ? WM_CHAR : WM_SYSCHAR;
        translated.wparam = character;
        thunks_.post_translated_message(translated);
    }
    return true;
}

std::uint32_t DiagnosticInput::async_key_state(std::uint32_t key) {
    update();
    if (key >= async_.size()) { return 0; }
    return std::exchange(async_[key], async_[key] & 0x8000u);
}

std::uint32_t DiagnosticInput::scan_character(std::uint32_t character) noexcept {
    for (const auto& key : keys) {
        if (!key.normal || character != static_cast<unsigned char>(key.normal)) { continue; }
        return key.code;
    }
    for (const auto& key : keys) {
        if (key.shifted && character == static_cast<unsigned char>(key.shifted)) { return key.code | 0x100u; }
    }
    if (character == '\n') { return VK_RETURN | 0x200u; }
    if (character == 0x7f) { return VK_BACK | 0x200u; }
    // The remaining control codes are Ctrl with a letter.
    return character >= 1 && character <= 26 ? (character + 'A' - 1) | 0x200u : UINT32_MAX;
}

std::uint32_t DiagnosticInput::scan_code(std::uint32_t key) noexcept {
    const auto* found = find_key(key);
    return found ? found->scan : 0;
}

std::uint32_t DiagnosticInput::key_from_scan_code(std::uint32_t scan) noexcept {
    const auto found = std::ranges::find(keys, scan, &Key::scan); // The navigation keys precede the numeric keypad.
    return found == keys.end() ? 0 : found->code;
}

std::uint32_t DiagnosticInput::unshifted_character(std::uint32_t key) noexcept {
    const auto* found = find_key(key);
    if (!found) { return 0; }
    return static_cast<unsigned char>(letter(*found) ? found->shifted : found->normal);
}

} // namespace pirates
