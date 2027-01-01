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
#include "scene_actions.hpp"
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
        CHECK(w.size() == 2 && w[0].kind == Kind::Wheel && w[0].wheel == -1 && w[1].wheel == -1);  // (the game takes a step a message)
        turn.wheel.y = 0.3f;  // a touchpad's parts
        for (int k = 0; k < 7; ++k) game.on_event(turn);
        CHECK(game.take().size() == 2);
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
    {  // With Cmd or the Windows key a key is the system's; one held since before is let go all the same.
        game.on_event(key(SDL_SCANCODE_H, true));
        SDL_Event e = key(SDL_SCANCODE_S, true), up = key(SDL_SCANCODE_H, false);
        e.key.mod = SDL_KMOD_LGUI | SDL_KMOD_LSHIFT, up.key.mod = SDL_KMOD_LGUI;
        game.on_event(e), game.on_event(up);
        CHECK(!game.held(SDL_SCANCODE_S) && !game.held(SDL_SCANCODE_H) && game.take().size() == 2);
    }
    {  // A test run's script.
        CHECK(game.hold("Return", true) && game.held(SDL_SCANCODE_RETURN) && game.hold("Return", false) && !game.hold("Nothing", true));
        CHECK(game.take().size() == 2);
    }
    {  // The controls follow the scene, those at their defaults.
        GameInput g;
        Settings own = default_settings();
        own.keys[kCtlY] = {"Keypad 9", "M"};
        g.set_keys(own.keys);
        g.set_picture({0, 0, 800, 600, 800, 600});
        const auto pressed = [&](Scene scene, Control c) {
            g.set_scene(scene);
            PadState s;
            push_control(s, c);
            for (int k = 0; k < 12; ++k) g.update(s, 0.016f);
            std::vector<uint16_t> out;
            for (const GameEvent& e : g.take())
                if (e.down && !e.repeat && (e.kind == Kind::Key || e.kind == Kind::Button)) out.push_back(e.press);
            g.update(PadState{}, 0.016f);
            g.take();
            return out;
        };
        using Keys = std::vector<uint16_t>;
        CHECK((pressed(Scene::Any, kCtlA) == Keys{SDL_SCANCODE_F, SDL_SCANCODE_KP_5}));
        CHECK(pressed(Scene::Screens, kCtlA) == Keys{SDL_SCANCODE_RETURN} && pressed(Scene::Land, kCtlA) == Keys{SDL_SCANCODE_F});
        CHECK(pressed(Scene::Duel, kCtlBlack) == Keys{SDL_SCANCODE_KP_6} && pressed(Scene::Battle, kCtlBlack) == Keys{SDL_SCANCODE_KP_3});
        CHECK((pressed(Scene::Duel, kCtlY) == Keys{SDL_SCANCODE_M, SDL_SCANCODE_KP_9}));  // (the player's own)
        CHECK(pressed(Scene::Sailing, kCtlLeftStickLeft) == Keys{SDL_SCANCODE_KP_4});
        g.set_stick_helm(true);
        // The helm is no key at sea; the sails are.
        CHECK(pressed(Scene::Sailing, kCtlLeftStickLeft).empty() && pressed(Scene::Sailing, kCtlLeftStickUp) == Keys{SDL_SCANCODE_KP_8});
        PadState s;
        s.thumbs[0] = 16000;
        g.update(s, 0.016f);
        CHECK(g.helm() == 0.5f && g.take().empty());
        s.thumbs[0] = -32000;
        g.update(s, 0.016f);
        CHECK(g.helm() == -1.0f);
        // On land a corner is one key, and a held one comes again.
        // What a duel's and a dance's hints name: every move there has a button.
        for (const SceneAction& action : kSceneActions) {
            if (action.scene != Scene::Duel && action.scene != Scene::Dance) continue;
            g.set_scene(action.scene);
            const auto with = [&](Control c) { return g.presses_for(c, action); };
            uint32_t buttons = 0;
            for (uint32_t c = 0; c < kControlCount; ++c) buttons += with(Control(c)) ? 1 : 0;
            CHECK(buttons > 0 || std::string_view(action.label) == "Pause");
            if (std::string_view(action.name) == "duel_duck") CHECK(with(kCtlDown) && !with(kCtlUp));
            if (std::string_view(action.name) == "duel_parry") CHECK(with(kCtlA));
        }
        g.set_scene(Scene::Land);
        s.thumbs[0] = 24000, s.thumbs[1] = 24000;
        for (int k = 0; k < 60; ++k) g.update(s, 0.016f);
        const auto way = g.take();
        CHECK(way.size() >= 2 && std::ranges::all_of(way, [](const GameEvent& e) { return e.press == SDL_SCANCODE_KP_9 && e.down; }) && way.back().repeat);
        // A button held as the scene changes keeps what it pressed until it is let go.
        g.update(PadState{}, 0.016f);
        g.take();
        PadState a;
        push_control(a, kCtlA);
        g.update(a, 0.016f);
        g.set_scene(Scene::Screens);
        g.update(a, 0.016f);
        const auto kept = g.take();
        CHECK(kept.size() == 1 && kept[0].press == SDL_SCANCODE_F);
        g.let_go();
        g.update(PadState{}, 0.016f);
        g.take();
        // The pointer moved there, A clicks.
        PadState look;
        look.thumbs[2] = 32767;
        g.update(look, 0.05f);
        CHECK(g.pointer_by_controller() && pressed(Scene::Screens, kCtlA) == Keys{kPressMouseLeft});
        // Letters are the number pad in a duel, and letters elsewhere.
        g.set_scene(Scene::Duel);
        g.on_event(key(SDL_SCANCODE_Q, true));
        g.set_scene(Scene::Sailing);
        g.on_event(key(SDL_SCANCODE_Q, false));
        g.on_event(key(SDL_SCANCODE_Q, true));
        g.on_event(key(SDL_SCANCODE_Q, false));
        const auto l = g.take();
        CHECK(l.size() == 4 && l[0].press == SDL_SCANCODE_KP_7 && l[1].press == SDL_SCANCODE_KP_7 && !l[1].down && l[2].press == SDL_SCANCODE_Q);
        g.on_event(key(SDL_SCANCODE_7, true));
        g.on_event(key(SDL_SCANCODE_7, false));
        g.set_scene(Scene::Screens);
        g.on_event(key(SDL_SCANCODE_7, true));
        g.on_event(key(SDL_SCANCODE_7, false));
        const auto digits = g.take();
        CHECK(digits.size() == 4 && digits[0].press == SDL_SCANCODE_KP_7 && digits[2].press == SDL_SCANCODE_7);
        // A controller's touchpad.
        SDL_Event pad;
        std::memset(&pad, 0, sizeof pad);
        pad.type = SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN, pad.gtouchpad.x = 0.5f, pad.gtouchpad.y = 0.5f;
        const float before = g.x();
        g.on_event(pad);
        pad.type = SDL_EVENT_GAMEPAD_TOUCHPAD_MOTION, pad.gtouchpad.x = 0.4f;
        g.on_event(pad);
        CHECK(near(g.x(), before - 0.1f) && g.pointer_by_controller());
    }
    {  // The game's letters made from the keys: capitals by Shift alone, and nothing of the system's own text.
        GameInput g;
        g.set_picture({0, 0, 800, 600, 800, 600});
        g.set_typing(false);
        g.set_scene(Scene::Sailing);
        const auto press = [&](SDL_Scancode code, SDL_Keymod mod = SDL_KMOD_NONE) {
            SDL_Event e = key(code, true, false, mod);
            e.key.key = SDL_GetKeyFromScancode(code, SDL_KMOD_NONE, false);
            g.on_event(e);
            e = key(code, false, false, mod);
            g.on_event(e);
            return g.take();
        };
        auto e = press(SDL_SCANCODE_S);
        CHECK(e.size() == 3 && e[1].kind == Kind::Text && e[1].text == U's');
        e = press(SDL_SCANCODE_S, SDL_KMOD_CAPS);
        CHECK(e.size() == 3 && e[1].text == U's');
        e = press(SDL_SCANCODE_S, SDL_KMOD_LSHIFT);
        CHECK(e.size() == 3 && e[1].text == U'S');
        CHECK(press(SDL_SCANCODE_CAPSLOCK).empty() && press(SDL_SCANCODE_S, SDL_KMOD_LCTRL).size() == 2);
        SDL_Event text;
        std::memset(&text, 0, sizeof text);
        text.type = SDL_EVENT_TEXT_INPUT, text.text.text = "x";
        g.on_event(text);
        CHECK(g.take().empty());

        // Keys of the player's own, in their scene alone; the letter itself is gone there, but not the quick save.
        g.set_own_keys({{"sail_left", {"A", "Mouse button 4"}}, {"sail_reef", {"S"}}, {"sail_save", {"B"}}, {"sail_map", {"Wheel up"}}});
        e = press(SDL_SCANCODE_A);
        CHECK(e.size() == 2 && e[0].press == SDL_SCANCODE_KP_4 && e[0].down && !e[1].down);
        CHECK(press(SDL_SCANCODE_S, SDL_KMOD_LSHIFT).size() == 3);
        e = press(SDL_SCANCODE_B);
        CHECK(e.size() == 4 && e[0].press == SDL_SCANCODE_LSHIFT && e[1].press == SDL_SCANCODE_S && e[2].press == SDL_SCANCODE_S && !e[3].down);
        // Two keys for one thing: until both are let go.
        g.on_event(key(SDL_SCANCODE_A, true));
        g.on_event(button(SDL_BUTTON_X1, true, 0, 0));
        g.on_event(key(SDL_SCANCODE_A, false));
        CHECK(g.held(SDL_SCANCODE_KP_4));
        g.on_event(button(SDL_BUTTON_X1, false, 0, 0));
        CHECK(!g.held(SDL_SCANCODE_KP_4));
        g.take();
        SDL_Event turn;
        std::memset(&turn, 0, sizeof turn);
        turn.type = SDL_EVENT_MOUSE_WHEEL, turn.wheel.y = 1;
        g.on_event(turn);
        CHECK(g.held(SDL_SCANCODE_KP_3));
        g.update(PadState{}, 0.2f);
        CHECK(!g.held(SDL_SCANCODE_KP_3));
        g.set_scene(Scene::Battle);
        g.take();
        CHECK(press(SDL_SCANCODE_A).size() == 3);
        // While a name is typed it is a letter like the others.
        g.set_scene(Scene::Sailing);
        g.set_typing(true);
        e = press(SDL_SCANCODE_A);
        CHECK(e.size() == 2 && e[0].press == SDL_SCANCODE_A);
    }
    {  // The ways keys are taken.
        GameInput g;
        g.set_picture({0, 0, 800, 600, 800, 600});
        g.set_typing(false);
        g.set_scene(Scene::Sailing);
        GameInput::Ways ways;
        ways.taps_hold = true;
        g.set_ways(ways);
        const auto push = [&](SDL_Scancode code, bool down, uint64_t ms = 0) {
            SDL_Event e = key(code, down);
            e.key.timestamp = ms * 1'000'000;
            g.on_event(e);
        };
        push(SDL_SCANCODE_KP_4, true), push(SDL_SCANCODE_KP_4, false);
        CHECK(g.held(SDL_SCANCODE_KP_4));
        push(SDL_SCANCODE_KP_6, true), push(SDL_SCANCODE_KP_6, false);  // (the other side ends it)
        CHECK(!g.held(SDL_SCANCODE_KP_4) && !g.held(SDL_SCANCODE_KP_6));
        push(SDL_SCANCODE_KP_6, true), push(SDL_SCANCODE_KP_6, false);
        CHECK(g.held(SDL_SCANCODE_KP_6));
        push(SDL_SCANCODE_KP_6, true), push(SDL_SCANCODE_KP_6, false);
        CHECK(!g.held(SDL_SCANCODE_KP_6));
        push(SDL_SCANCODE_KP_6, true), push(SDL_SCANCODE_KP_6, false);
        g.set_scene(Scene::Screens);
        CHECK(!g.held(SDL_SCANCODE_KP_6));
        ways = {};
        ways.bounce = 100;
        g.set_ways(ways);
        g.take();
        push(SDL_SCANCODE_SPACE, true, 1000), push(SDL_SCANCODE_SPACE, false, 1050);
        const size_t once = g.take().size();
        push(SDL_SCANCODE_SPACE, true, 1080), push(SDL_SCANCODE_SPACE, false, 1090);
        CHECK(once == 3 && g.take().empty());
        push(SDL_SCANCODE_SPACE, true, 1200), push(SDL_SCANCODE_SPACE, false, 1250);
        CHECK(g.take().size() == 3);
        // The wheel in a menu chooses, and scrolls a page.
        SDL_Event turn;
        std::memset(&turn, 0, sizeof turn);
        turn.type = SDL_EVENT_MOUSE_WHEEL, turn.wheel.y = -1;
        g.on_event(turn);
        auto e = g.take();
        CHECK(e.size() == 2 && e[0].press == SDL_SCANCODE_DOWN && e[0].down && !e[1].down);
        g.set_pointer_over(false, true);
        g.on_event(turn);
        e = g.take();
        CHECK(e.size() == 1 && e[0].kind == Kind::Wheel);
        // The ship follows the button held, over the water alone.
        ways = {};
        ways.follow_pointer = true;
        g.set_ways(ways);
        g.set_scene(Scene::Sailing);
        g.on_event(button(SDL_BUTTON_LEFT, true, 400, 300));
        g.take();
        SDL_Event move;
        std::memset(&move, 0, sizeof move);
        move.type = SDL_EVENT_MOUSE_MOTION, move.motion.x = 600, move.motion.y = 300;
        g.on_event(move);
        g.update(PadState{}, 0.3f);
        CHECK(g.take().size() == 1);
        g.set_pointer_over(true, false);
        g.update(PadState{}, 0.3f);
        e = g.take();
        CHECK(e.size() == 2 && !e[0].down && e[1].down && near(e[1].x, 0.75f));
        g.on_event(button(SDL_BUTTON_LEFT, false, 600, 300));
        // To sneak: ahead of him he walks, beside him he turns.
        g.set_scene(Scene::Sneaking);
        g.on_event(button(SDL_BUTTON_LEFT, true, 400, 60));
        g.update(PadState{}, 0.016f);
        CHECK(g.held(SDL_SCANCODE_KP_8) && !g.held(SDL_SCANCODE_KP_4) && !g.held(SDL_SCANCODE_KP_6));
        move.motion.x = 780, move.motion.y = 380;
        g.on_event(move);
        g.update(PadState{}, 0.016f);
        CHECK(!g.held(SDL_SCANCODE_KP_8) && g.held(SDL_SCANCODE_KP_6));
        g.on_event(button(SDL_BUTTON_LEFT, false, 780, 380));
        g.update(PadState{}, 0.016f);
        CHECK(!g.held(SDL_SCANCODE_KP_6));
    }
    {  // Back held at sea, a paddle's own key, a trigger's point, and a controller that leans.
        GameInput g;
        g.set_keys(settings.keys);
        g.set_follows_scene(true, false);
        g.set_typing(false);
        g.set_scene(Scene::Sailing);
        GameInput::Ways ways;
        ways.back_layer = true, ways.trigger_point = 80, ways.tilt = true;
        g.set_ways(ways);
        std::vector<std::string> extra[kPadInputCount - kExtraPaddle1];
        extra[0] = {"C"};
        g.set_extra_keys(extra);
        PadState pad;
        pad.buttons = kPadBack;
        g.update(pad, 0.016f);
        CHECK(g.take().empty());
        pad.analog[kPadX] = 255;
        g.update(pad, 0.016f);
        auto e = g.take();
        CHECK(e.size() == 2 && e[0].press == SDL_SCANCODE_LSHIFT && e[1].press == SDL_SCANCODE_S);
        g.update(PadState{}, 0.016f);
        e = g.take();
        CHECK(e.size() == 2 && !e[0].down && !e[1].down);
        pad = {};
        pad.buttons = kPadBack;
        g.update(pad, 0.016f);
        g.update(PadState{}, 0.016f);
        CHECK(g.held(SDL_SCANCODE_TAB));  // (alone it is the telescope still)
        g.update(PadState{}, 0.2f);
        CHECK(!g.held(SDL_SCANCODE_TAB));
        pad = {};
        pad.extras = 1;
        g.update(pad, 0.016f);
        CHECK(g.held(SDL_SCANCODE_C));
        g.update(PadState{}, 0.016f);
        g.take();
        pad = {};
        pad.analog[kPadLeftTrigger] = 180;
        g.update(pad, 0.016f);
        CHECK(g.take().empty());
        pad.analog[kPadLeftTrigger] = 220;
        g.update(pad, 0.016f);
        CHECK(!g.take().empty());
        g.update(PadState{}, 0.016f);
        SDL_Event lean;
        std::memset(&lean, 0, sizeof lean);
        lean.type = SDL_EVENT_GAMEPAD_SENSOR_UPDATE, lean.gsensor.sensor = SDL_SENSOR_ACCEL, lean.gsensor.data[0] = -5;
        g.on_event(lean);
        g.update(PadState{}, 0.016f);
        CHECK(g.held(SDL_SCANCODE_KP_6));
        lean.gsensor.data[0] = 0;
        g.on_event(lean);
        g.update(PadState{}, 0.016f);
        CHECK(!g.held(SDL_SCANCODE_KP_6));
    }
    {  // A finger in a menu: drawn down it turns the wheel, and a tap is a tap.
        GameInput g;
        g.set_picture({0, 0, 800, 600, 800, 600});
        g.set_typing(false);
        g.set_scene(Scene::Screens);
        using Touch = PictureTouch::Kind;
        g.touch({Touch::Left, 400, 300});
        g.touch({Touch::Move, 400, 400});
        g.touch({Touch::Up, 0, 0});
        const auto e = g.take();
        CHECK(e.size() == 4 && e[0].press == SDL_SCANCODE_UP && e[2].press == SDL_SCANCODE_UP);
        g.touch({Touch::Left, 400, 300});
        g.update(PadState{}, 0.1f), g.update(PadState{}, 0.1f);
        CHECK(g.held(kPressMouseLeft));
    }
    if (failures) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("all game input tests passed\n");
    return 0;
}
