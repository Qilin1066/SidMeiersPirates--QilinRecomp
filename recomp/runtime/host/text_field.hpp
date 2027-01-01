// A keyboard on the screen for a player without keys, while the game waits for a captain's or a ship's name
// (win32_window.hpp's typing_field): a phone's or tablet's own, Steam's for a player whose hands are on a controller, and
// where neither is there the port's (ui/name_keys.hpp). What is typed on any of them arrives as SDL's keys and text, like
// a real keyboard's.
#pragma once

#include <cstdint>
#include <optional>

#include "platform/input.hpp"
#include "win32_window.hpp"

struct SDL_Window;

namespace qilin::host {

// When the system's keyboard opens and closes, asked once a frame.
class FieldKeyboard {
public:
    enum class Do : uint8_t { nothing, open, close };
    enum class Seen : uint8_t {
        unknown,  // the system tells nothing of its keyboard
        up,
        away,
        none,     // away, and none will come: the system has said so, or has had its time
    };
    struct Now {
        bool field = false;   // the game waits for a name, and the system's keyboard is to take it
        bool wanted = false;  // a player who needs it is there: touch, or a controller used last
        Seen seen = Seen::unknown;
        bool tapped = false;  // the picture was touched: a player who closed it asks for it again
        bool back = false;    // the game was in the background, which closes it
    };
    Do look(const Now& now) {
        if (!now.field) {
            const bool was = open_;
            open_ = offered_ = up_ = missing_ = false;
            return was ? Do::close : Do::nothing;
        }
        if (now.back) open_ = offered_ = false;
        if (now.seen == Seen::up) up_ = true, missing_ = false;
        else if (up_ && now.seen != Seen::unknown) up_ = open_ = false;  // the player closed it
        else if (open_ && now.seen == Seen::none) missing_ = true;
        if (now.tapped && missing_) open_ = false;  // (and is given another chance)
        if (open_ || !now.wanted || (offered_ && !now.tapped)) return Do::nothing;
        open_ = offered_ = true, up_ = false;
        return Do::open;
    }
    // It was asked for and didn't come: the player has nothing to type on.
    bool missing() const { return missing_; }

private:
    bool open_ = false, offered_ = false, up_ = false, missing_ = false;
};

// Whether the port's own keyboard is there instead of the system's from the start.
constexpr bool own_keys_first(platform::Settings::NameKeyboard setting, bool controller, bool steam) {
    using Setting = platform::Settings::NameKeyboard;
    return setting == Setting::Always || (setting == Setting::Auto && controller && !steam);
}

// Once a frame, in place of a plain SDL_StartTextInput.
struct Typing {
    SDL_Window* window = nullptr;
    std::optional<win::TypingField> field;  // none under the menu
    bool in_menu = false;
    bool tapped = false, back = false;
    bool controller = false;  // used after the last key or mouse button
    platform::Settings::NameKeyboard setting{};
    bool script = false;      // the player is a script: Steam isn't asked for anything
    // The picture in the window, in SDL's units.
    float x = 0, y = 0, width = 0, height = 0;
};
// True while the port's own keyboard is to be there.
bool follow_typing(const Typing& now);
// Whether the player does something with the controller: no stick's drift.
bool controller_used(const platform::PadState& pad);

}  // namespace qilin::host
