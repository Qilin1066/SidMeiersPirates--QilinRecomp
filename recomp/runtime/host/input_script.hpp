// A player who is a script: keys, the mouse, a controller and text at given frames or times, for runs nobody
// watches. With virtual time the same script plays the same game every time.
//
//   WHEN:WHAT[+WHAT...][/HOLD], and so on, or @FILE with one of those a line and # comments
//
// WHEN and HOLD are frames the game has shown, or, where the first begins with "ms:", milliseconds of its clock
// (before the first picture only those pass). A later WHEN that begins with + is that long after the one before it.
// WHAT is one of
//
//   Space, Keypad 8, Left Shift, Mouse right, Wheel up ...   a key by SDL's name, or the mouse's (game_input.hpp)
//   click@320x240, move@320x240     the pointer there, in the game's picture, and the left button
//   text=Anne Bonny                 the characters typed
//   pad-a, pad-left_stick_up ...    a controller's control, by the settings file's names
//   window-F1, window-Alt+Return    a key to the window itself, hidden or not: the settings menu's, full screen
//   shot, shot=name                 the picture shown now, as a PNG in the folder of --shots
//   shot=name*40                    the next 40 pictures, name_000 and so on
//   focus-off, focus-on, close      the window loses or gets the focus; its close button
//   size@900x500                    the window's picture that large, in its own units
//   minimize, restore               the window as it is minimised, and back (the focus goes and comes with it)
//   screen=144                      the window on a screen with that refresh rate
//   controller-on, controller-off   a controller plugged in and out (--unseen): pad-... go through it
//   room=1000, room=all             the player's files have that many bytes left on the disk, or all it has
//   poke=7253C0:01                 bytes of the game's memory written, its address and they in hexadecimal
//   peek=7253C0:4                  so many 32-bit words of it in the log, as they are then, with the stack
//   say=words                       a line in the log
//   quit                            the run ends at once, in order
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace qilin::host {

struct ScriptAct {
    enum class Kind : uint8_t { key, aim, text, pad, window_key, shot, focus, close, say, poke, peek, quit,
                                    size, minimize, screen, plug, room } kind = Kind::key;
    std::string name;  // the key's or the control's, the text, the picture's, a poke's bytes
    bool down = true;  // key, pad and window_key: pressed or let go; focus, minimize, plug: on; room: limited
    int32_t x = 0, y = 0;  // the pointer's place, the window's size; x: peek's words, the rate, the room's bytes
    uint32_t address = 0;  // poke and peek
    bool operator==(const ScriptAct&) const = default;
};

class InputScript {
public:
    // Nothing, with why, for one that can't be read whole.
    static std::optional<InputScript> parse(std::string_view text, std::string* why);
    // What is due by now, each once, in order: what is let go before what is pressed at the same moment.
    std::vector<ScriptAct> due(uint64_t frames, uint64_t milliseconds);
    bool finished() const { return next_ == steps_.size(); }

private:
    struct Step {
        uint64_t at;
        ScriptAct act;
    };
    std::vector<Step> steps_;
    size_t next_ = 0;
    bool by_time_ = false;
};

}  // namespace qilin::host
