// qilin_menu_preview: the window, the renderer's present pass and the
// settings menu, with a test card where the game's picture will be. It is
// how the menu and the picture settings (scaling, smoothing, FSR, SMAA, the
// CRT look, vsync, full screen, the keys) are tried before the game runs,
// and it reads and writes the real settings file.
//
//   qilin_menu_preview [--data-dir DIR] [--frames N] [--open-menu] [--hidden] [--gpu N]
//                      [--size WxH] [--page 0-2] [--scroll 0-1] [--screen-scale S]
//                      [--press KEY,KEY,...] [--shot FILE.png] [--phone] [--touch FRAME:FINGER:X:Y,...] [--connected]
//                      [--welcome]
//
// --frames N stops after N frames (for checks without a person);
// --open-menu opens the menu at start, as F1 would; --hidden never shows the
// window (ctest's run: drawn and presented all the same, nothing on screen,
// the focus left where it is). For pictures of the pages without a screen:
// --size is the window's, --page and --scroll what is open and how far down,
// --screen-scale a dense screen's (1.5: Windows' 150%), --press keys pressed
// one after another (SDL's names, "Alt+Return"; leave: another window takes the focus), --shot the last frame saved, menu and all.
// --phone: as on a phone or tablet, the controls on the screen come up when
// it is touched. --touch: fingers, as real events: from that frame (the menu
// is there from the first) finger 1, 2, ... is at X, Y (0 to 1 across the
// window), or FRAME:FINGER:up, or :cancel (the system took it), or FRAME:0:leave
// (the app goes to the background). What the controller reads, and what the
// game would get, is then printed whenever it changes.
// --part N: of the Captain page, 0 and more.
// --connected: stand-ins for the game's side of the settings (game_hooks.hpp),
// so the pages are as they will be; without it, what waits for the game is
// greyed out.
// --welcome: the first start's page, in a folder without settings.
#include <SDL3/SDL.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <cmath>
#include <string>
#include <tuple>
#include <thread>
#include <vector>

#include "command_line.hpp"
#include "file_worker.hpp"
#include "game_hooks.hpp"
#include "game_input.hpp"
#include "gfx.hpp"
#include "input.hpp"
#include "menu.hpp"
#include "path.hpp"
#include "settings.hpp"
#include "test_card.hpp"
#include "window.hpp"
#include "log.hpp"

using namespace qilin;

namespace {

// What a change in the menu does here: the picture, and the controllers.
void apply(gfx::Presenter& r, platform::Input& input, platform::GameInput& game, const platform::Settings& s, const ui::GameHooks& hooks,
           const platform::Window& window) {
    uint32_t w = 0, h = 0;
    window.pixel_size(&w, &h);
    ui::apply_settings(s, hooks, r, window.screen_aspect(), h, window.refresh_rate());
    game.set_keys(s.keys);
    game.set_pointer_speed(s.pointer_speed);
    game.set_follows_scene(s.scene_buttons, s.letter_keypad);
    game.set_stick_helm(s.stick_helm);
    input.set_pad(s.pad);
    input.set_rumble(s.rumble);
    input.set_rumble_strength(s.rumble_strength);
    input.set_stick_deadzone(s.stick_deadzone);
    input.set_stick_sensitivity(s.stick_sensitivity);
}
}  // namespace

int main(int argc, char** argv) {
    // On Windows the arguments as UTF-16 made UTF-8 (a data folder outside
    // the code page), as qilin_run reads them.
    const qilin::CommandLine command_line(argc, argv);
    argc = command_line.count();
    argv = command_line.values();
    std::filesystem::path folder = platform::default_data_folder();
    long frames = -1;
    bool open_menu = false, hidden = false, phone = false, connected = false, welcome = false;
    struct Touch {
        uint64_t frame = 0;
        int finger = 0;
        float x = 0, y = 0;
        std::string what;  // empty: at x, y
    };
    std::vector<Touch> touches;
    int gpu = -1, page = -1, part = 0, width = 0, height = 0;
    float scroll = -1, screen_scale = 0;
    std::string shot;
    std::vector<std::string> presses;
    for (int k = 1; k < argc; ++k) {
        const std::string a = argv[k];
        if (a == "--data-dir" && k + 1 < argc) folder = qilin::native_path(argv[++k]);
        else if (a == "--frames" && k + 1 < argc) frames = std::atol(argv[++k]);
        else if (a == "--gpu" && k + 1 < argc) gpu = std::atoi(argv[++k]);
        else if (a == "--page" && k + 1 < argc) page = std::atoi(argv[++k]);
        else if (a == "--part" && k + 1 < argc) part = std::atoi(argv[++k]);
        else if (a == "--scroll" && k + 1 < argc) scroll = float(std::atof(argv[++k]));
        else if (a == "--screen-scale" && k + 1 < argc) screen_scale = float(std::atof(argv[++k]));
        else if (a == "--shot" && k + 1 < argc) shot = argv[++k];
        else if (a == "--size" && k + 1 < argc) {
            const std::string size = argv[++k];
            const size_t x = size.find('x');
            width = std::atoi(size.c_str()), height = x == std::string::npos ? 0 : std::atoi(size.c_str() + x + 1);
        } else if (a == "--press" && k + 1 < argc) {
            const std::string list = argv[++k];
            for (size_t at = 0; at <= list.size();) {
                const size_t end = std::min(list.find(',', at), list.size());
                presses.push_back(list.substr(at, end - at));
                at = end + 1;
            }
        } else if (a == "--touch" && k + 1 < argc) {
            const std::string list = argv[++k];
            for (size_t at = 0; at <= list.size();) {
                const size_t end = std::min(list.find(',', at), list.size());
                const std::string one = list.substr(at, end - at);
                Touch t;
                char what[8] = {};
                unsigned frame = 0;
                if (std::sscanf(one.c_str(), "%u:%d:%f:%f", &frame, &t.finger, &t.x, &t.y) != 4) {
                    if (std::sscanf(one.c_str(), "%u:%d:%7[a-z]", &frame, &t.finger, what) != 3) {
                        qilin::log_error("qilin_menu_preview: --touch can't read \"%s\"\n", one.c_str());
                        return 2;
                    }
                    t.what = what;
                }
                t.frame = frame;
                touches.push_back(std::move(t));
                at = end + 1;
            }
        } else if (a == "--phone") phone = true;
        else if (a == "--open-menu") open_menu = true;
        else if (a == "--hidden") hidden = true;
        else if (a == "--connected") connected = true;
        else if (a == "--welcome") welcome = true;
        else {
            qilin::log_error("usage: qilin_menu_preview [--data-dir DIR] [--frames N] [--open-menu] [--hidden] [--gpu N]\n"
                                 "  [--size WxH] [--page 0-2] [--scroll 0-1] [--screen-scale S] [--press KEY,KEY,...] [--shot FILE.png]\n"
                                 "  [--phone] [--touch FRAME:FINGER:X:Y,...] [--connected] [--welcome]\n");
            return 2;
        }
    }
    static platform::Settings settings = platform::load_settings(folder);
    qilin::log_out("qilin_menu_preview: settings in %s\n", qilin::utf8_path(platform::settings_file(folder)).c_str());

    std::string why;
    std::unique_ptr<platform::Window> window = platform::Window::create(
        "Sid Meier's Pirates!", 640, 480, settings.fullscreen, &why, hidden,
        folder / "window.txt");
    if (!window) {
        qilin::log_error("qilin_menu_preview: no window: %s\n", why.c_str());
        return 77;  // nothing to show it on: skipped, not failed
    }
    if (width > 0 && height > 0) {
        SDL_SetWindowSize(window->sdl(), width, height);
        SDL_SyncWindow(window->sdl());
    }
    platform::Input input;
    if (input.start()) input.add_mappings(folder / "gamecontrollerdb.txt");

    gfx::Config gc;
    gc.gpu = gpu;
    platform::Window* w = window.get();
    gc.surface.instance_extensions = w->vulkan_instance_extensions();
    gc.surface.loader = w->vulkan_loader();
    gc.surface.create = [w](void* instance, std::string* error) { return w->create_surface(instance, error); };
    gc.surface.size = [w](uint32_t* pw, uint32_t* ph) {
        if (w->minimized()) *pw = *ph = 0;
        else w->pixel_size(pw, ph);
    };
    std::unique_ptr<gfx::Renderer> renderer = gfx::Renderer::create(gc, &why);
    if (!renderer) {
        qilin::log_error("qilin_menu_preview: can't start the renderer: %s\n", why.c_str());
        return frames >= 0 ? 77 : 3;  // a check on a machine without Vulkan: skipped, not failed
    }
    qilin::log_out("qilin_menu_preview: %s\n", renderer->device_name().c_str());
    ui::GameHooks hooks;
    hooks.welcome = welcome;
    if (connected) {
        hooks.aspect = [](float) {};
        hooks.resolution = [](uint32_t, uint32_t) {};
        hooks.hud = [](platform::Settings::Hud) {};
        hooks.beside_pages = [](platform::Settings::BesidePages) {};
        hooks.open_view = [](uint32_t) {};
        hooks.hud_size = [](uint32_t) {};
        hooks.hud_placement = [](bool, uint32_t, uint32_t) {};
        hooks.frame_rate = [](float) {};
        hooks.anisotropy = [](uint32_t) {};
        hooks.scene = [](platform::Settings::Fsr3) {};
        hooks.textures = [](bool, bool) {};
        hooks.texture_filter = [](bool, float, platform::Settings::TextureEnlarging) {};
        hooks.scene_effects = [](float, float) {};
        hooks.fine_colours = [](bool) {};
        hooks.films = [](platform::Settings::Films) {};
        hooks.hide_2d = [](bool) {};
        hooks.reload_textures = hooks.capture = [] {};
        hooks.languages = {1, 2, 3, 4, 5};
        hooks.photo = [](uint32_t) {}, hooks.photo_ready = [] { return true; };
        hooks.photo_draw = [](gfx::Presenter& p, const ui::PhotoSight&, bool) { return p.present_again(), true; };
        // A career of 24 years to look at on the Captain page.
        hooks.career = [] {
            static const ui::Career one = [] {
                ui::Career c;
                c.captain = "Anne Bonny", c.first_year = 1660, c.file = "Anne Bonny 1660", c.kinds = 0x5A5A5, c.seconds = 200000;
                for (int32_t k = 0; k < 290; ++k) {
                    c.sail({k * ui::kGameMonth, 220 + int32_t(180 * std::sin(k * 0.11)), 120 + int32_t(90 * std::cos(k * 0.17))});
                    ui::Counted n{};
                    for (size_t m = 0; m < n.size(); ++m) n[m] = k * int32_t(m % 5 + 1) / 4;
                    n[0] = 400 * k, n[size_t(ui::Measure::Leagues)] = c.leagues;
                    c.count(k * ui::kGameMonth, n), (void)ui::reach_goals(c, k * ui::kGameMonth, n);
                }
                c.events = {{90000, 47, 400, 110, "Sacked Montserrat"}, {500000, 44, 90, 60, "Found a treasure"}};
                return c;
            }();
            return &one;
        };
        hooks.book = []() -> const ui::CaptainsBook& {
            static const ui::CaptainsBook book = [] {
                ui::CaptainsBook b;
                b.under_way = true, b.captain = "Anne Bonny", b.date = "January 1684", b.first_year = 1660, b.wealth = 115000;
                for (const auto& [name, x, y] : {std::tuple("Montserrat", 410, 112), std::tuple("Port Royal", 210, 90), std::tuple("Havana", 90, 30), std::tuple("Cartagena", 190, 200)}) {
                    ui::CaptainsBook::Port p;
                    p.name = name, p.x = x, p.y = y, p.visited = p.known = true, p.way.leagues = 20;
                    b.ports.push_back(p);
                }
                for (size_t k = 0; k < b.kind_names.size(); ++k) b.kind_names[k] = "Ship kind " + std::to_string(k + 1);
                return b;
            }();
            return book;
        };
    }
    platform::GameInput game;
    apply(*renderer, input, game, settings, hooks, *window);
    gfx::TestCard card(*renderer);

    std::unique_ptr<ui::Menu> menu;
    // A key's press or release, in this window's queue alone.
    const auto key_event = [&](std::string name, bool down) {
        const bool alt = name.starts_with("Alt+");
        if (alt) name.erase(0, 4);
        SDL_Event e;
        std::memset(&e, 0, sizeof e);
        if (name == "leave") {  // (the window's focus: lost, then back)
            e.type = down ? SDL_EVENT_WINDOW_FOCUS_LOST : SDL_EVENT_WINDOW_FOCUS_GAINED;
            e.window.windowID = SDL_GetWindowID(window->sdl());
            SDL_PushEvent(&e);
            return;
        }
        e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
        e.key.scancode = SDL_GetScancodeFromName(name.c_str());
        e.key.key = SDL_GetKeyFromScancode(e.key.scancode, SDL_KMOD_NONE, false);
        e.key.down = down;
        e.key.mod = alt ? SDL_KMOD_LALT : SDL_KMOD_NONE;
        e.key.windowID = SDL_GetWindowID(window->sdl());
        SDL_PushEvent(&e);
    };
    std::vector<int> fingers_down;
    const auto touch_event = [&](const Touch& t) {
        SDL_Event e;
        std::memset(&e, 0, sizeof e);
        if (t.what == "leave") {  // (as SDL tells it: to the watchers, never through the queue)
            e.type = SDL_EVENT_DID_ENTER_BACKGROUND;
            SDL_PushEvent(&e);
            return;
        }
        const auto there = std::ranges::find(fingers_down, t.finger);
        const bool was = there != fingers_down.end();
        if (!t.what.empty()) {
            e.type = t.what == "cancel" ? SDL_EVENT_FINGER_CANCELED : SDL_EVENT_FINGER_UP;
            if (was) fingers_down.erase(there);
        } else {
            e.type = was ? SDL_EVENT_FINGER_MOTION : SDL_EVENT_FINGER_DOWN;
            if (!was) fingers_down.push_back(t.finger);
        }
        static float at_x[16] = {}, at_y[16] = {};
        const size_t n = size_t(t.finger) % 16;
        if (t.what.empty()) at_x[n] = t.x, at_y[n] = t.y;
        e.tfinger.touchID = 77;
        e.tfinger.fingerID = SDL_FingerID(t.finger);
        e.tfinger.x = at_x[n], e.tfinger.y = at_y[n];
        e.tfinger.pressure = 1;
        e.tfinger.windowID = SDL_GetWindowID(window->sdl());
        SDL_PushEvent(&e);
    };
    platform::PadState read{};
    read.connected = true;
    auto last = std::chrono::steady_clock::now();
    bool went_elsewhere = false;
    for (uint64_t frame = 0; frames < 0 || frame < uint64_t(frames); ++frame) {
        if (menu) window->pump(&input, [&](const SDL_Event& e) {
            // (--touch's leave as pushed, which no system does: only what the window makes of it, untimed, counts.)
            const bool taken = e.type == SDL_EVENT_DID_ENTER_BACKGROUND && e.common.timestamp ? false : menu->handle(e);
            if (!taken) game.on_event(e);
            return taken;
        });
        else window->pump(&input);
        if (window->quit_requested() || (menu && menu->quit_requested())) {
            // The window closed with the menu up: its changes saved, as the game does (d3d.cpp), not lost.
            if (menu && menu->open()) menu->close_and_save();
            break;
        }
        {  // What the game would read.
            int window_w = 0, window_h = 0;
            SDL_GetWindowSize(window->sdl(), &window_w, &window_h);
            const auto at = renderer->shown(uint32_t(window_w), uint32_t(window_h));
            game.set_picture({float(at.x), float(at.y), float(at.width), float(at.height), float(hooks.width), float(hooks.height)});
            if (!menu || !menu->open()) game.update(input, 1.0f / 60);
            for (const platform::GameEvent& e : game.take()) {
                if (touches.empty()) continue;
                static const char* const kKinds[] = {"key", "button", "wheel", "pointer", "text"};
                qilin::log_out("game at frame %llu: %s %u %s at %.3f %.3f\n", static_cast<unsigned long long>(frame), kKinds[size_t(e.kind)], unsigned(e.press),
                               e.down ? "down" : "up", double(e.x), double(e.y));
            }
        }
        // (From the tenth frame, one every six: pressed for three.)
        if (const uint64_t at = frame - 10; menu && frame >= 10 && at / 6 < presses.size() && at % 3 == 0)
            key_event(presses[size_t(at / 6)], at % 6 == 0);
        if (menu && !touches.empty()) {
            for (const Touch& t : touches)
                if (t.frame == frame) touch_event(t);
            // (What the frame before's fingers made.)
            if (const platform::PadState now = input.state(0); now != read) {
                read = now;
                qilin::log_out("pad at frame %llu: connected %d buttons %02x analog", static_cast<unsigned long long>(frame), int(now.connected), unsigned(now.buttons));
                for (const uint8_t v : now.analog) qilin::log_out(" %u", unsigned(v));
                qilin::log_out(" sticks %d %d %d %d\n", now.thumbs[0], now.thumbs[1], now.thumbs[2], now.thumbs[3]);
            }
        }
        // As the game (d3d.cpp, graphics_anew), but at once.
        if (renderer->lost()) {
            qilin::log_out("qilin_menu_preview: lost: %s\n", renderer->lost_why().c_str());
            if (menu) menu->let_go();
            card.let_go();
            const bool elsewhere = renderer->lost_elsewhere();
            went_elsewhere |= elsewhere;
            for (int tries = 1; !renderer->renew(elsewhere || tries > 3, &why); ++tries) {
                if (tries == 20) {
                    qilin::log_error("qilin_menu_preview: no graphics device again: %s\n", why.c_str());
                    return 6;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            apply(*renderer, input, game, settings, hooks, *window);
            qilin::log_out("qilin_menu_preview: drawing goes on with %s%s\n", renderer->device_name().c_str(),
                           elsewhere ? " (the window's new screen)" : "");
        }
        if (menu && menu->let_go_of()) (void)menu->take_up();
        if (menu) menu->tick();
        renderer->present(card.draw(frame));
        if (!shot.empty() && frames > 0 && frame + 1 == uint64_t(frames)) {
            uint32_t pw = 0, ph = 0;
            window->pixel_size(&pw, &ph);
            if (!gfx::write_png(shot, renderer->read_presented(pw, ph, true))) {
                qilin::log_error("qilin_menu_preview: can't write %s\n", shot.c_str());
                return 5;
            }
        }
        const auto now = std::chrono::steady_clock::now();
        if (menu && settings.performance_overlay)
            menu->frame_shown(std::chrono::duration<double, std::milli>(now - last).count(), {"the menu's preview: a test card, no game"});
        last = now;
        // The menu, once the window has shown a frame (it draws with the window's images).
        if (!menu) {
            auto m = std::make_unique<ui::Menu>(*window, *renderer, settings, folder,
                                                [&](const platform::Settings& s) { apply(*renderer, input, game, s, hooks, *window); },
                                                hooks, &input, &game);
            if (!m->ok()) {
                qilin::log_error("qilin_menu_preview: the menu can't draw on this window\n");
                return 4;
            }
            menu = std::move(m);
            menu->preview_view(page, scroll, screen_scale, part);
            if (phone) menu->phone();
            if (open_menu) key_event("F1", true);
        }
        if (!settings.vsync) std::this_thread::sleep_for(std::chrono::milliseconds(4));  // unpaced otherwise: this is a preview
    }
    renderer->finish();
    // What the tests ask for in the environment has happened, or they would pass without it.
    const auto asked = [](const char* name) { const char* const e = std::getenv(name); return e && std::atoi(e) > 0; };
    if (asked("QILIN_SURFACE_ELSEWHERE") && !went_elsewhere) return qilin::log_error("qilin_menu_preview: the window never went to another card's screen\n"), 8;
    if (asked("QILIN_SWITCH_WINDOW") && window->switched_for_test() < 10)
        return qilin::log_error("qilin_menu_preview: full screen switched %d times\n", window->switched_for_test()), 8;
    if (const uint32_t wrong = renderer->validation_errors()) {
        qilin::log_error("qilin_menu_preview: %u errors the validation layer told\n", wrong);
        return 7;
    }
    if (menu && !touches.empty()) {
        platform::file_writes().wait();  // (the menu saves on a thread of its own: read before it had, this failed now and then)
        static const char* const kShown[] = {"auto", "always", "off"};
        qilin::log_out("qilin_menu_preview: controls on the screen: %s; the menu is %s\n", kShown[size_t(platform::load_settings(folder).touch)],
                    menu->open() ? "open" : "shut");
    }
    qilin::log_out("qilin_menu_preview: closed\n");
    return 0;
}
