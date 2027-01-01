// The keyboard on the screen for a name (text_field.hpp).
#include "text_field.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdlib>
#include <utility>

#include "log.hpp"
#include "platform/phone.hpp"
#include "strf.hpp"

namespace qilin::host {
namespace {
#if defined(__ANDROID__) || defined(QILIN_IOS)
constexpr bool kPhone = true;
#else
constexpr bool kPhone = false;
#endif

// Where the name stands, for the keyboard to keep clear of it.
SDL_Rect place_of(const Typing& now) {
    const win::TypingField& f = *now.field;
    return {int(now.x + f.left * now.width), int(now.y + f.top * now.height), std::max(1, int(f.width * now.width)),
            std::max(1, int(f.height * now.height))};
}

void start_text(SDL_Window* window) {
    const SDL_PropertiesID how = SDL_CreateProperties();
    SDL_SetNumberProperty(how, SDL_PROP_TEXTINPUT_TYPE_NUMBER, SDL_TEXTINPUT_TYPE_TEXT_NAME);
    SDL_SetNumberProperty(how, SDL_PROP_TEXTINPUT_CAPITALIZATION_NUMBER, SDL_CAPITALIZE_WORDS);
    SDL_SetBooleanProperty(how, SDL_PROP_TEXTINPUT_AUTOCORRECT_BOOLEAN, false);
    SDL_SetBooleanProperty(how, SDL_PROP_TEXTINPUT_MULTILINE_BOOLEAN, false);
    if (!SDL_StartTextInputWithProperties(window, how))
        log_error("qilin_run: no text input (SDL: %s)\n", SDL_GetError());
    SDL_DestroyProperties(how);
}

// Steam's keyboard, for a game Steam started. (SDL asks for it under X11 alone, and from the game's start on.)
bool from_steam() {
    static const bool is = std::getenv("SteamDeck") || std::getenv("SteamGameId") || std::getenv("SteamAppId");
    return is;
}
void steam_keyboard(const SDL_Rect* place) {
    const std::string link = place ? strf("steam://open/keyboard?XPosition=%d&YPosition=%d&Width=%d&Height=%d&Mode=0",
                                          place->x, place->y, place->w, place->h)
                                   : "steam://close/keyboard";
    if (!SDL_OpenURL(link.c_str())) log_error("qilin_run: no keyboard from Steam (SDL: %s)\n", SDL_GetError());
}
}  // namespace

bool controller_used(const platform::PadState& pad) {
    return pad.buttons != 0 || std::ranges::any_of(pad.analog, [](auto v) { return v > 96; }) ||
           std::ranges::any_of(pad.thumbs, [](auto v) { return v > 16000 || v < -16000; });
}

namespace {
// What the system's keyboard does. Android's app watches it and says so (NameEdit.java); iPadOS tells SDL, and with real
// keys connected shows none. SDL_TextInputActive says nothing of it: text goes on being taken with the keyboard closed.
FieldKeyboard::Seen seen_keyboard([[maybe_unused]] SDL_Window* window, [[maybe_unused]] Uint64 opened) {
    using Seen = FieldKeyboard::Seen;
#if defined(__ANDROID__)
    switch (platform::phone::keyboard()) {
        case platform::phone::Keyboard::Up: return Seen::up;
        case platform::phone::Keyboard::Away: return Seen::away;
        case platform::phone::Keyboard::None: return Seen::none;
        case platform::phone::Keyboard::Unknown: break;
    }
    return Seen::unknown;
#elif defined(QILIN_IOS)
    if (SDL_ScreenKeyboardShown(window)) return Seen::up;
    return SDL_GetTicks() - opened > 1200 && !SDL_HasKeyboard() ? Seen::none : Seen::away;
#else
    return Seen::unknown;
#endif
}

// Java's side of it: the name its keyboard starts from, and its on-screen controls out of the way.
void tell_phone(int typing, const Typing& now) {
    static int told = platform::phone::kNoName;
    static uint32_t changes = 0;
    const uint32_t is = now.field ? now.field->changes : changes;
    if (typing == told && is == changes) return;
    told = typing, changes = is;
    if (now.field) platform::phone::set_name(now.field->name);
    platform::phone::say(platform::phone::Say::Typing, typing);
}
}  // namespace

bool follow_typing(const Typing& now) {
    using Setting = platform::Settings::NameKeyboard;
    static FieldKeyboard keyboard;
    static Uint64 opened = 0;
    SDL_Window* const window = now.window;
    const bool field = now.field && !now.in_menu;
    const bool own = field && own_keys_first(now.setting, now.controller, !kPhone && !now.script && from_steam());
    const FieldKeyboard::Do what = keyboard.look({field && !own, kPhone || now.controller, seen_keyboard(window, opened),
                                                  kPhone && now.tapped, kPhone && now.back});
    if (kPhone) {
        if (what == FieldKeyboard::Do::open) platform::phone::forget_keyboard();
        tell_phone(!field ? platform::phone::kNoName : own ? platform::phone::kNameOwnKeys : platform::phone::kNameKeyboard, now);
    }
    if (what == FieldKeyboard::Do::open) {
        const SDL_Rect place = place_of(now);
        SDL_SetTextInputArea(window, &place, 0);
        if (kPhone) {
            SDL_SetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD, "1");  // (a system with real keys keeps its own away)
            SDL_StopTextInput(window);  // (active still where the player closed the keyboard: it wouldn't come again)
            start_text(window);
            opened = SDL_GetTicks();
        } else if (!now.script && from_steam()) {
            steam_keyboard(&place);
        }
    } else if (what == FieldKeyboard::Do::close) {
        if (kPhone) SDL_StopTextInput(window);
        else if (!now.script && from_steam()) steam_keyboard(nullptr);
    }
    // Typed characters come as the system makes them from its keyboard. The menu's own text fields end that. On a phone
    // it would hold its keyboard over the picture; and on a Steam Deck, which tells SDL to open Steam's for any text.
    // Only while a name is asked for: else the game's letters are made from the keys themselves, and a way of writing that
    // gathers several keys to a sign (Japanese, Chinese) would take them away.
    if (!kPhone && !now.in_menu && !field && SDL_TextInputActive(window)) SDL_StopTextInput(window);
    if (!kPhone && field && !SDL_TextInputActive(window)) {
        SDL_SetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD, "0");
        SDL_StartTextInput(window);
        SDL_ResetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD);
    }
    const bool keys = own || (field && kPhone && now.setting == Setting::Auto && keyboard.missing());
    static bool had = false;
    if (std::exchange(had, keys) != keys)
        log_out(keys ? "qilin_run: the port's own keyboard for the name\n" : "qilin_run: the name's keyboard closed\n");
    return keys;
}

}  // namespace qilin::host
