// What the game gets to read (game_input.hpp): the player's own keys and mouse
// as they are, a controller's presses by the settings, a finger's tap, and
// everything let go when it must be. Events made by hand: no window.
#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "game_input.hpp"
#include "settings.hpp"

using namespace qilin::platform;

namespace {

int failures = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                          \
        }                                                                        \
    } while (0)

using Kind = GameEvent::Kind;

SDL_Event key(SDL_Scancode code, bool down, bool repeat = false, SDL_Keymod mod = SDL_KMOD_NONE) {
    SDL_Event e;
    std::memset(&e, 0, sizeof e);
    e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    e.key.scancode = code, e.key.down = down, e.key.repeat = repeat, e.key.mod = mod;
    return e;
}
SDL_Event button(Uint8 which, bool down, float x, float y, SDL_MouseID mouse = 1) {
    SDL_Event e;
    std::memset(&e, 0, sizeof e);
    e.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
    e.button.button = which, e.button.down = down, e.button.x = x, e.button.y = y, e.button.which = mouse;
    return e;
}
bool near(float a, float b) { return std::abs(a - b) < 0.001f; }

}  // namespace

int main() {
    // The names: SDL's keys and the mouse's own, in any case.
    CHECK(press_named("keypad 8") == SDL_SCANCODE_KP_8 && press_named("MOUSE LEFT") == kPressMouseLeft && press_named("Pointer up") == kPressPointerUp);
    CHECK(press_named("") == kPressNone && press_named("Mouse") == kPressNone);
    for (const NamedPress& p : kMousePresses) CHECK(press_named(p.name) == p.press);
    // Windows' keys: the number pad's are its own, and the arrows have the prefix.
    CHECK(windows_key(SDL_SCANCODE_KP_8).virtual_key == 0x68 && windows_key(SDL_SCANCODE_KP_8).scan == 0x48 && !windows_key(SDL_SCANCODE_KP_8).extended);
    CHECK(windows_key(SDL_SCANCODE_UP).virtual_key == 0x26 && windows_key(SDL_SCANCODE_UP).scan == 0x48 && windows_key(SDL_SCANCODE_UP).extended);
    CHECK(windows_key(SDL_SCANCODE_F13).virtual_key == 0 && windows_key(kPressMouseLeft).virtual_key == 0);

    const Settings settings = default_settings();
    // Every default is something the game can be given.
    for (const auto& keys : settings.keys)
        for (const std::string& k : keys) CHECK(press_named(k) != kPressNone);

    GameInput game;
    game.set_keys(settings.keys);
    game.set_picture({100, 0, 800, 600, 1024, 768});

    {  // The player's keys: pressed, repeated, let go, each once.
        game.on_event(key(SDL_SCANCODE_KP_4, true));
        game.on_event(key(SDL_SCANCODE_KP_4, true, true));
        CHECK(game.held(SDL_SCANCODE_KP_4));
        game.on_event(key(SDL_SCANCODE_KP_4, false));
        const auto e = game.take();
        CHECK(e.size() == 3 && e[0].down && !e[0].repeat && e[1].repeat && !e[2].down && e[2].press == SDL_SCANCODE_KP_4);
        CHECK(!game.held(SDL_SCANCODE_KP_4) && game.take().empty());
        // Held since the menu was up, and full screen's keys: none of the game's.
        game.on_event(key(SDL_SCANCODE_ESCAPE, true, true));
        game.on_event(key(SDL_SCANCODE_ESCAPE, false));
        game.on_event(key(SDL_SCANCODE_RETURN, true, false, SDL_KMOD_LALT));
        game.on_event(key(SDL_SCANCODE_F11, true));
        CHECK(game.take().empty());
        // With Shift, F11 is the game's (its Quest Log).
        game.on_event(key(SDL_SCANCODE_F11, true, false, SDL_KMOD_LSHIFT));
        game.on_event(key(SDL_SCANCODE_F11, false, false, SDL_KMOD_LSHIFT));
        CHECK(game.take().size() == 2);
        // Escape itself is the game's.
        game.on_event(key(SDL_SCANCODE_ESCAPE, true));
        game.on_event(key(SDL_SCANCODE_ESCAPE, false));
        CHECK(game.take().size() == 2);
    }
    {  // The mouse, on the picture beside its bars.
        SDL_Event move;
        std::memset(&move, 0, sizeof move);
        move.type = SDL_EVENT_MOUSE_MOTION;
        move.motion.x = 500, move.motion.y = 150, move.motion.xrel = 8, move.motion.yrel = -6;
        game.on_event(move);
        game.on_event(move);
        game.on_event(button(SDL_BUTTON_LEFT, true, 500, 150));
        game.on_event(button(SDL_BUTTON_LEFT, false, 50, 700));
        const auto e = game.take();
        CHECK(e.size() == 4 && e[0].kind == Kind::Pointer && near(e[0].x, 0.5f) && near(e[0].y, 0.25f) && near(e[0].dx, 2 * 10.24f) && near(e[0].dy, -2 * 7.68f));
        CHECK(e[1].kind == Kind::Button && e[1].down && e[1].press == kPressMouseLeft && e[2].kind == Kind::Pointer && e[2].x == 0 && e[2].y == 1 && !e[3].down);
        // A finger comes as the mouse too: left out.
        game.on_event(button(SDL_BUTTON_LEFT, true, 500, 150, SDL_TOUCH_MOUSEID));
        CHECK(game.take().empty());
        SDL_Event turn;
        std::memset(&turn, 0, sizeof turn);
        turn.type = SDL_EVENT_MOUSE_WHEEL, turn.wheel.y = -2;
        game.on_event(turn);
        const auto w = game.take();
        CHECK(w.size() == 1 && w[0].kind == Kind::Wheel && w[0].wheel == -2);
    }
    {  // Every control as a script pushes it, and as it is read.
        for (uint32_t c = 0; c < kControlCount; ++c) {
            PadState s;
            push_control(s, Control(c));
            for (uint32_t other = 0; other < kControlCount; ++other)
                CHECK((control_push(s, Control(other)) > 0.99f) == (other == c));
        }
        game.aim(0.25f, 0.5f);
        const auto e = game.take();
        CHECK(e.size() == 1 && e[0].kind == Kind::Pointer && near(e[0].x, 0.25f) && near(e[0].y, 0.5f));
    }
    {  // A controller: the stick and the D-pad press the same key, which the game sees once.
        PadState pad;
        pad.thumbs[1] = 32767, pad.buttons = kPadUp;
        game.update(pad, 0.016f);
        auto e = game.take();
        CHECK(e.size() == 1 && e[0].kind == Kind::Key && e[0].press == SDL_SCANCODE_KP_8 && e[0].down);
        pad.buttons = 0;
        game.update(pad, 0.016f);
        CHECK(game.take().empty());
        // With the keyboard's own press as well, until both have let go.
        game.on_event(key(SDL_SCANCODE_KP_8, true));
        pad.thumbs[1] = 14000;  // (not below where it lets go)
        game.update(pad, 0.016f);
        pad.thumbs[1] = 0;
        game.update(pad, 0.016f);
        CHECK(game.take().empty() && game.held(SDL_SCANCODE_KP_8));
        game.on_event(key(SDL_SCANCODE_KP_8, false));
        e = game.take();
        CHECK(e.size() == 1 && !e[0].down);
        pad.thumbs[1] = 14000;  // below where it presses
        pad.analog[kPadRightTrigger] = 255;
        game.update(pad, 0.016f);
        e = game.take();
        CHECK(e.size() == 1 && e[0].kind == Kind::Button && e[0].press == kPressMouseLeft && e[0].down);
        // The menu opens, or the focus goes: all let go.
        game.let_go();
        e = game.take();
        CHECK(e.size() == 1 && !e[0].down && !game.held(kPressMouseLeft));
        game.update(PadState{}, 0.016f);
        CHECK(game.take().empty());
    }
    {  // The pointer with a stick: a full push crosses the picture's height in a second, at twice the speed in half.
        PadState pad;
        pad.thumbs[2] = -32767;
        const auto move = [&](uint32_t speed) {
            game.set_pointer_speed(speed);
            SDL_Event middle;
            std::memset(&middle, 0, sizeof middle);
            middle.type = SDL_EVENT_MOUSE_MOTION, middle.motion.x = 500, middle.motion.y = 300;
            game.on_event(middle);
            for (int k = 0; k < 10; ++k) game.update(pad, 0.01f);
            (void)game.take();
            return (0.5f - game.x()) * 1024;
        };
        CHECK(std::abs(move(100) - 76.8f) < 0.5f && std::abs(move(200) - 153.6f) < 0.5f && near(game.y(), 0.5f));
        game.set_pointer_speed(100);
    }
    {  // The wheel held: a notch at once, then one every 150 ms.
        std::vector<std::string> keys[kControlCount];
        keys[kCtlA] = {"Wheel up"};
        game.set_keys(keys);
        PadState pad;
        pad.analog[kPadA] = 255;
        for (int k = 0; k < 40; ++k) game.update(pad, 0.01f);
        const auto e = game.take();
        CHECK(e.size() == 3 && std::ranges::all_of(e, [](const GameEvent& x) { return x.kind == Kind::Wheel && x.wheel == 1; }));
        game.update(PadState{}, 0.01f);
    }
    {  // A finger's tap: there, pressed, and let go a moment after; none on the bars.
        using Touch = PictureTouch::Kind;
        game.touch({Touch::Tap, 300, 300});
        game.update(PadState{}, 0.03f);
        auto e = game.take();
        CHECK(e.size() == 2 && e[0].kind == Kind::Pointer && near(e[0].x, 0.25f) && near(e[0].y, 0.5f) && e[1].down && e[1].press == kPressMouseLeft);
        game.update(PadState{}, 0.06f);
        e = game.take();
        CHECK(e.size() == 1 && !e[0].down);
        game.touch({Touch::Tap, 40, 300});
        game.touch({Touch::Left, 40, 300});
        game.touch({Touch::Move, 300, 300});
        game.touch({Touch::Up, 300, 300});
        CHECK(game.take().empty());
        // A slow frame doesn't swallow one: it is down for an update at least.
        game.touch({Touch::Tap, 300, 300});
        game.update(PadState{}, 0.1f);
        CHECK(game.held(kPressMouseLeft));
        game.update(PadState{}, 0.1f);
        CHECK(!game.held(kPressMouseLeft) && game.take().size() == 3);
        // Held and drawn along, past the picture's edge too; let go where it was.
        game.touch({Touch::Left, 300, 300});
        game.touch({Touch::Move, 500, 300});
        for (int k = 0; k < 20; ++k) game.update(PadState{}, 0.05f);
        game.touch({Touch::Move, 9000, 300});
        CHECK(game.held(kPressMouseLeft) && near(game.x(), 1.0f));
        game.touch({Touch::Up, 9000, 300});
        e = game.take();
        CHECK(!game.held(kPressMouseLeft) && e.size() == 4 && e[1].press == kPressMouseLeft && e[1].down && near(e[1].x, 0.25f) && near(e[2].x, 1.0f) && !e[3].down);
        // Two fingers' right button, as short as they like.
        game.touch({Touch::Right, 300, 300});
        game.touch({Touch::Up, 300, 300});
        CHECK(game.held(kPressMouseRight) && !game.held(kPressMouseLeft));
        game.update(PadState{}, 0.05f);
        game.update(PadState{}, 0.05f);
        CHECK(!game.held(kPressMouseRight));
        // The menu opens under a finger: nothing of it is left.
        game.touch({Touch::Left, 300, 300});
        game.let_go();
        game.touch({Touch::Move, 500, 300});
        (void)game.take();
        game.touch({Touch::Up, 500, 300});
        game.update(PadState{}, 0.1f);
        CHECK(!game.held(kPressMouseLeft) && game.take().empty());
    }
    {  // A test run's script.
        CHECK(game.hold("Return", true) && game.held(SDL_SCANCODE_RETURN) && game.hold("Return", false) && !game.hold("Nothing", true));
        CHECK(game.take().size() == 2);
    }
    if (failures) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("all game input tests passed\n");
    return 0;
}
