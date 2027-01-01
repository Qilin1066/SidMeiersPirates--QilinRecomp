// The player's input (platform::GameInput) as the game's window hears of it (win32_window.hpp).
#pragma once

#include <cmath>
#include <span>
#include <string>

#include "../platform/game_input.hpp"
#include "typed_letters.hpp"
#include "win32_window.hpp"

namespace qilin::host::win {

// `keyboard_types`: what the player's keys type comes as Text; else it is made here.
// `width`, `height`: of the game's own picture, as WindowHooks' created and resized last gave it.
inline void post_game_events(std::span<const platform::GameEvent> events, uint32_t width, uint32_t height, bool keyboard_types = true) {
    using Kind = platform::GameEvent::Kind;
    const auto place = [](float part, uint32_t size) {
        const int32_t at = int32_t(std::floor(part * float(size)));
        return at < 0 ? 0 : at >= int32_t(size) ? int32_t(size) - 1 : at;
    };
    for (const platform::GameEvent& e : events) {
        if (e.kind == Kind::Key) {
            const platform::WindowsKey key = platform::windows_key(e.press);
            if (key.virtual_key) post_key(key.virtual_key, key.scan, key.extended, e.down, !e.keyboard || !keyboard_types);
            continue;
        }
        if (e.kind == Kind::Text) {
            std::string utf8;
            if (joins_the_last(e.text)) continue;
            const uint32_t t = nearest_letter(e.text);
            if (t < 0x80) utf8 = {char(t)};
            else if (t < 0x800) utf8 = {char(0xC0 | t >> 6), char(0x80 | (t & 63))};
            else utf8 = {char(0xE0 | t >> 12), char(0x80 | (t >> 6 & 63)), char(0x80 | (t & 63))};
            post_text(utf8.c_str());
            continue;
        }
        post_mouse_move(place(e.x, width), place(e.y, height));
        if (e.kind == Kind::Button)
            post_mouse_button(MouseButton(e.press - platform::kPressMouseLeft), e.down);
        else if (e.kind == Kind::Wheel)
            post_mouse_wheel(int32_t(std::lround(e.wheel * 120)));
    }
}

}  // namespace qilin::host::win
