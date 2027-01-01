// The window, the input and the menu around the game (shell.hpp).
#include "shell.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "asleep.hpp"
#include "build.hpp"
#include "clock.hpp"
#include "data_folder.hpp"
#include "gfx/device_lost.hpp"
#include "game_events.hpp"
#include "host.hpp"
#include "hud_layout.hpp"
#include "input_script.hpp"
#include "kept_report.hpp"
#include "log.hpp"
#include "miles.hpp"
#include "miles_mixer.hpp"
#include "miles_names.hpp"
#include "miles_own.hpp"
#include "path.hpp"
#include "platform/audio_out.hpp"
#include "platform/battery_watch.hpp"
#include "platform/game_input.hpp"
#include "platform/input.hpp"
#include "platform/file_store.hpp"
#include "platform/file_worker.hpp"
#include "platform/saves.hpp"
#include "platform/phone.hpp"
#include "platform/speech.hpp"
#include "platform/picture_rate.hpp"
#include "platform/window.hpp"
#include "questions.hpp"
#include "sched.hpp"
#include "qilin/host/thread_priority.hpp"
#include "scripted_player.hpp"
#include "short_memory.hpp"
#include "spare_memory.hpp"
#include "start_up.hpp"
#include "strf.hpp"
#include "text_field.hpp"
#include "ui/auto_choice.hpp"
#include "ui/card_ease.hpp"
#include "ui/early_wait.hpp"
#include "ui/menu.hpp"
#include "ui/processor_ease.hpp"
#include "win32_window.hpp"
#include "winhost.hpp"

namespace qilin::host {
namespace {
using namespace std::chrono_literals;
using Steady = std::chrono::steady_clock;
using win::CursorImage;

struct Load {  // what a second of pictures took, in ms
    uint32_t pictures = 0;
    double ms = 0, card_ms = 0, cpu_ms = 0;
};

struct Shell {
    ShellOptions options;
    platform::Settings settings;
    std::unique_ptr<platform::Window> window;
    platform::Input input;
    platform::GameInput game;
    ui::GameHooks hooks;
    std::unique_ptr<ui::Menu> menu;
    gfx::Presenter* presenter = nullptr;  // Direct3D's (d3d9_game.cpp)
    InputScript script;
    std::unique_ptr<ScriptedPlayer> unseen;  // the script as a whole player (--unseen)
    platform::PadState scripted;             // the controls the script holds
    std::vector<std::string> scripted_held;  // their names
    std::vector<std::string> shots;          // pictures to take of the next frame
    std::string series;                      // and one of each of the next ones
    uint32_t series_left = 0, series_taken = 0;
    clock::Clock::time_point began{}, updated{};
    uint32_t width = 640, height = 480;  // the game's own picture
    bool pumping = false, in_menu = false, focused = true, asking = false;  // asking: a message box is up
    // The end asked for: the game is told once, and has until then to end by itself.
    bool quitting = false;
    Steady::time_point quit_by{}, save_by{};  // save_by: until when the save before it is waited for
    bool close_asked = false;                 // the window was closed, and the menu asks whether that was meant
    bool stopped = false;
    // The pointer: what user32 and Direct3D were last told, and the one on the screen.
    std::shared_ptr<const CursorImage> system_cursor, direct3d_cursor, shown_cursor;
    SDL_Cursor* made_cursor = nullptr;
    uint32_t cursor_scale = 0;
    bool cursor_set = false;
    // Frames.
    Steady::time_point last_shown{}, looked{};
    std::chrono::nanoseconds asleep{};  // how long the computer had slept by then
    clock::Clock::time_point next_frame{};
    float rate = 0;                   // frame_rate's: 0 the game's own, below 0 unlimited
    uint32_t seen_w = 0, seen_h = 0;  // the window as the settings were last applied to it
    Box seen_safe{0, 0, 1, 1};        // and what of it nothing covers
    float seen_refresh = 0;
    // What the battery or the heat spares: the most pictures a second, 0 any; a render resolution so many lower.
    struct Spared {
        uint32_t most = 0, less = 0;
        bool operator==(const Spared&) const = default;
    } spared_now;
    bool resting = false;                  // behind another window (Settings::rest_away)
    ui::ProcessorEase processor;
    Steady::time_point leave_by{};         // the app is left: until when the save before that is waited for
    bool menu_after = false;               // and the menu, shut for it, opens again
    double target = 0;                     // the pictures a second asked for, as ease_card last saw it
    ui::CardEase ease;
    ui::EarlyWait early;
    Load load, load_now;
    uint32_t loads = 0, loads_judged = 0;  // how many seconds there were; as ease_processor last looked
    double load_cpu = 0;  // the thread's time as of load_now's beginning
    ui::AutoChoice choice;
    platform::Settings before_choice;
    Steady::time_point turn_began{};     // when the last frame had been shown
    double turn_ms = 0;                  // the game's last turn
    uint32_t napped = 0;                 // of it, its nap as it was asked for (nap_length)
    double card_ms = 0, showing_ms = 0;  // the graphics card's work as of the last picture; of it in showing them
    win::Size desktop{1920, 1080};
    bool by_controller = false, tapped = false;  // what the player last used, and whether the picture was just touched
    uint64_t name_done = 0;                      // until when the name just ended keeps its keyboard away
    bool back = false;                           // the window has the focus again, or the app is in front again
    uint64_t menu_rounds = 0;  // of the menu's loop: the script's time goes on there, the game's doesn't
    // A lost graphics device: the last one's name, when it was lost, and whether the picture was made easier for that.
    std::string card_before;
    Steady::time_point card_lost_at{};
    gfx::LossWatch losses;
    bool spared = false;
    uint32_t picture_lines = 1;  // the render resolution as of the last picture, in multiples of the game's lines
};
Shell* g = nullptr;
// Whether the window's events are a player's: not for a hidden one, but where the script stands for the player whole.
bool has_player() { return g->window && (!g->options.hidden || g->options.unseen); }

// What is only kept for later is given back to the system (spare_memory.hpp).
void let_memory_go() {
    let_small_files_go();
    if (g->hooks.spare_memory) g->hooks.spare_memory();
    const size_t pages = let_kept_pages_go();
    trim_heap();
    log_out("qilin_run: memory kept for later is given back (%zu MB of the game's pages; %llu MB stay in use)\n", pages >> 20,
            static_cast<unsigned long long>(process_memory() >> 20));
}
// The system said that memory runs short, or refused some.
void look_at_memory() {
    static Steady::time_point last{};
    const bool short_of_it = take_short(), told = g->window && g->window->take_low_memory();
    if ((!short_of_it && !told) || (last != Steady::time_point{} && Steady::now() - last < 10s)) return;
    last = Steady::now();
    let_memory_go();
}

// The game's clock, its sound and the motors standing still while this lives: under the menu, a message, in the
// background. One in another changes nothing.
class Pause {
public:
    Pause() {
        if (depth_++) return;
        win::mixer::pause(true);
        win::pause_clock(true);
        g->input.pause_rumble(true);
    }
    ~Pause() {
        if (--depth_) return;
        g->input.pause_rumble(false);
        win::pause_clock(false);  // (the mixer's own count of the pause ends with the clock where it stood)
        win::mixer::pause(false);
        g->next_frame = {};
        g->last_shown = {};
        g->looked = {};
    }
    Pause(const Pause&) = delete;
    Pause& operator=(const Pause&) = delete;

private:
    static inline int depth_ = 0;
};

#if defined(__ANDROID__) || defined(QILIN_IOS)
constexpr bool kHandheld = true;
#else
constexpr bool kHandheld = false;
#endif
// While there is no graphics device: the time isn't taken from the game.
std::unique_ptr<Pause> g_no_card;

// ------------------------------------------------------------ settings
void sound_settings(const platform::Settings& s) {
    const bool silent = s.muted || (s.mute_unfocused && !g->focused);
    win::mixer::set_volume(silent ? 0.0f : float(s.volume) / 100.0f);
    win::mixer::set_sides(s.mono, float(s.balance) / 100.0f);
    win::mixer::set_night_mode(s.night_mode);
    win::mixer::set_headphones(s.headphones);
    win::set_film_delay(s.film_delay);
    win::mixer::set_soft_ends(s.soft_music);
    win::set_music_goes_on(s.music_goes_on);
    win::set_music_even(s.music_even);
    using Kind = win::mixer::Kind;
    win::mixer::set_kind_volume(Kind::voice, float(s.voices_volume) / 100.0f);
    win::mixer::set_kind_volume(Kind::around, float(s.around_volume) / 100.0f);
    win::mixer::set_kind_volume(Kind::sign, float(s.signs_volume) / 100.0f);
    win::mixer::set_kind_volume(Kind::film, float(s.films_volume) / 100.0f);
    win::mixer::set_tone(float(s.bass), float(s.treble));
    win::mixer::set_swapped(s.swap_sides);
    win::own_sounds::choose_sea_music(s.sea_music, g->options.data / "music");
    win::sounds::want_captions(s.access.captions);
}

// A phone's screen follows the rate of the pictures shown, and is let go while the app isn't in front.
void follow_rate([[maybe_unused]] bool away = false) {
#if defined(__ANDROID__)
    const platform::Settings& s = g->settings;
    const auto asked = g->hooks.eased_rate || g->hooks.eased_processor ? platform::Settings::FrameRate::Sixty : s.frame_rate;
    const auto rate = g->spared_now.most ? platform::Settings::saving_rate(asked, s.frame_rate_limit) : asked;
    const bool generated = g->presenter && g->presenter->picture().fsr3_fg, thirty = g->spared_now.most == 30;
    platform::ask_picture_rate(away ? 0 : platform::Settings::picture_rate(thirty ? platform::Settings::FrameRate::Limit : rate, thirty ? 30 : s.frame_rate_limit, generated));
#endif
}

// What of the window no camera, rounded corner or strip for gestures covers, fractions of it.
Box safe_area(const platform::Window& window) {
    SDL_Rect safe{};
    int w = 0, h = 0;
    if (!SDL_GetWindowSize(window.sdl(), &w, &h) || w <= 0 || h <= 0 || !SDL_GetWindowSafeArea(window.sdl(), &safe) || safe.w <= 0 || safe.h <= 0)
        return {0, 0, 1, 1};
    const auto part = [](int at, int of) { return float(at) / float(of); };
    return {part(safe.x, w), part(safe.y, h), part(safe.x + safe.w, w), part(safe.y + safe.h, h)};
}

void apply_settings() {
    const platform::Settings& s = g->settings;
    g->game.set_keys(s.keys);
    g->game.set_pointer_speed(s.pointer_speed);
    g->input.set_pad(s.pad);
    g->input.set_rumble(s.rumble);
    g->input.set_rumble_strength(s.rumble_strength);
    g->input.set_phone_rumble(s.phone_rumble);
    g->game.set_follows_scene(s.scene_buttons, s.letter_keypad);
    g->game.set_stick_helm(s.stick_helm);
    g->game.set_own_keys(s.own_keys);
    g->game.set_extra_keys(s.extra_keys);
    g->game.set_ways({.taps_hold = s.taps_hold, .again = s.strike_again, .bounce = s.key_bounce, .follow_pointer = s.follow_pointer,
                      .wheel_chooses = s.wheel_chooses, .trigger_point = s.trigger_point, .back_layer = s.back_layer,
                      .gyro = platform::GameInput::Ways::Gyro(s.gyro), .tilt = s.tilt_steers});
    win::mixer::listen_for_thumps(s.rumble && s.rumble_more);
    g->input.set_sensors(s.gyro != platform::Settings::Gyro::Off, s.tilt_steers, kHandheld && has_player());
    g->game.set_touchpad_clicks(std::ranges::find(s.pad, uint32_t(platform::kExtraTouchpad), [](auto c) { return uint32_t(c); }) == std::end(s.pad));
    if (g->window) g->window->keep_pointer(s.keep_pointer && has_player());
    g->input.set_stick_deadzone(s.stick_deadzone);
    g->input.set_stick_sensitivity(s.stick_sensitivity);
    sound_settings(s);
    platform::AudioOut::set_cushion(s.sound_latency);
#if defined(__ANDROID__)
    // (The controls on the screen are the app's own.)
    static int fades = -1;
    if (const int now = s.touch_idle_fades; now != fades && platform::phone::say(platform::phone::Say::Fades, now)) fades = now;
#endif
    if (g->options.sound) {
        static std::string device = s.sound_device;
        if (std::exchange(device, s.sound_device) != s.sound_device) win::change_sound_device(s.sound_device.c_str());
        // A change under the menu is heard at once: the game stands still there.
        const auto heard = std::tuple(s.volume, s.balance, s.mono, s.headphones, s.muted, s.bass, s.treble, s.swap_sides);
        static auto before = heard;
        if (std::exchange(before, heard) != heard && g->in_menu && !s.muted) win::mixer::try_out();
    }
    if (!g->presenter) return;
    if (!g->window) return ui::apply_settings(s, g->hooks, *g->presenter, 0, 0, 60);
    g->window->request_even_refresh(s.even_refresh());
    g->hooks.screen = s.screen_colours ? g->window->screen_colours() : std::nullopt;
    g->window->pixel_size(&g->seen_w, &g->seen_h);
    g->seen_refresh = g->window->refresh_rate();
    // (In full screen the screen's own; a window of another shape is filled as well.)
    const float shape = g->seen_w && g->seen_h ? float(g->seen_w) / float(g->seen_h) : g->window->screen_aspect();
    g->presenter->set_picture(ui::picture_of(s, g->hooks, shape));  // (how large it is shown follows its shape)
    const auto shown = g->presenter->shown(g->seen_w, g->seen_h);
    const uint32_t lines = shown.height ? shown.height : g->seen_h;
    // What a slow card is spared, of what the player left to the computer.
    platform::Settings eased = s;
    const bool displays = s.frame_rate == platform::Settings::FrameRate::Display || s.frame_rate == platform::Settings::FrameRate::Under;
    g->hooks.eased_rate = g->ease.sixty() && !g->spared_now.most && displays;
    g->hooks.eased_processor = g->processor.sixty() && !g->spared_now.most && displays;
    g->hooks.eased_to = float(platform::Settings::eased_rate(g->seen_refresh));
    const uint32_t less = std::max(g->ease.less(), g->spared_now.less);
    g->hooks.eased_size = g->ease.less() && !s.resolution;
    g->hooks.spared_size = g->spared_now.less > g->ease.less() && !s.resolution;
    if (g->hooks.eased_rate || g->hooks.eased_processor) eased.frame_rate = platform::Settings::FrameRate::Sixty;
    if ((g->resting || g->spared_now.most == 30) && (s.frame_rate != platform::Settings::FrameRate::Limit || s.frame_rate_limit > 30))
        eased.frame_rate = platform::Settings::FrameRate::Limit, eased.frame_rate_limit = 30;
    if (g->hooks.eased_size || g->hooks.spared_size) {
        uint32_t x = 1, y = 1;
        platform::resolution_scale(s, 4.0f / 3.0f, lines, &x, &y, g->hooks.height);
        eased.resolution = y > less ? y - less : 1;
    }
    if (g->hooks.hud_clear) {
        // A phone's camera or its rounded corners, where the picture reaches there.
        const auto& safe = g->seen_safe = safe_area(*g->window);
        const auto part = [](float covered, uint32_t of) { return of ? std::max(covered, 0.0f) / float(of) : 0.0f; };
        const float w = float(g->seen_w), h = float(g->seen_h), x = float(shown.x), y = float(shown.y);
        g->hooks.hud_clear(part(safe.left * w - x, shown.width), part(safe.top * h - y, shown.height),
                           part((1 - safe.right) * w - (w - x - float(shown.width)), shown.width),
                           part((1 - safe.bottom) * h - (h - y - float(shown.height)), shown.height));
    }
    ui::apply_settings(eased, g->hooks, *g->presenter, shape, lines, g->seen_refresh, g->spared_now.most != 0);
    if ((g->hooks.eased_rate || g->hooks.eased_processor) && !g->resting && !clock::is_virtual() && g->hooks.frame_rate)
        g->hooks.frame_rate(g->hooks.eased_to);
    follow_rate();
}

// What a second of pictures took of the graphics card's time and of the game's own thread's: for the frame times (F3).
void count_load(double ms, double card_ms) {
    Load& now = g->load_now;
    if (ms > 500) return now = {}, g->load_cpu = thread_cpu_ms(), void();  // (a page loading, the menu)
    ++now.pictures, now.ms += ms, now.card_ms += card_ms;
    if (now.ms < 1000) return;
    const double cpu = thread_cpu_ms();
    now.cpu_ms = cpu - std::exchange(g->load_cpu, cpu);
    g->load = std::exchange(now, {});
    ++g->loads;
}

// What holds the pictures back, and what a player could do about it or still ask for.
void load_lines(std::vector<std::string>& lines) {
    const Load& s = g->load;
    if (!s.pictures || s.ms <= 0) return;
    const double card = s.card_ms / s.ms, core = s.cpu_ms / s.ms;
    lines.push_back(s.card_ms > 0 ? strf("busy: the graphics card %.0f%%, the game's processor core %.0f%%", std::min(card, 1.0) * 100, std::min(core, 1.0) * 100)
                                  : strf("busy: the game's processor core %.0f%%", std::min(core, 1.0) * 100));
    const bool late = g->target > 0 && s.pictures * 1000.0 < 0.9 * g->target * s.ms;
    const auto& set = g->settings;
    if (g->hooks.eased_size || g->resting || g->spared_now.most) return;  // (said already)
    if (late && card > 0.85) lines.push_back("The graphics card is the limit: a lower render resolution helps");
    else if (late && core > 0.85) lines.push_back("The processor is the limit: close other programs, or ask for fewer frames");
    else if (late && card < 0.6 && core < 0.6) lines.push_back("Neither is the limit: the display, vsync or another program holds the frames back");
    else if (const double more = double(set.resolution + 1) / std::max(set.resolution, 1u);
             !late && g->target > 0 && s.card_ms > 0 && set.resolution && set.resolution < 4 && card * more * more < 0.6)
        lines.push_back(strf("The graphics card has room: a render resolution of %ux would do as well", unsigned(set.resolution + 1)));
}

// The settings that suit this computer, found while the game goes on (auto_choice.hpp).
void find_settings() {
    g->before_choice = g->settings;
    g->choice.begin();
    platform::choose_quality(g->settings, g->choice.quality());
    log_out("qilin_run: looking for the settings that suit this computer\n");
    apply_settings();
    if (g->menu) g->menu->banner("Trying the picture's settings: play on for some seconds.", "choice");
}
void leave_choice() {  // the menu was opened meanwhile: all as it was
    if (!g->choice.running()) return;
    g->choice.stop();
    g->settings = g->before_choice;
    apply_settings();
    if (g->menu) g->menu->banner("The search for the best settings was broken off: they are as they were.", "choice");
}
void look_for_settings(double ms, double card_ms) {
    using Now = ui::AutoChoice::Now;
    const Now now = g->choice.picture(ms, card_ms, g->target);
    if (now == Now::Goes) return;
    const double load = g->choice.load();
    log_out("qilin_run: %s: the graphics card's work is %.0f%% of its time\n", now == Now::Done ? "these settings are taken" : "too much for this computer", load * 100);
    if (now == Now::Done) {
        g->ease.restart();
        if (g->menu) g->menu->chosen(g->choice.quality(), load, load > 1);
        return;
    }
    platform::choose_quality(g->settings, g->choice.quality());
    apply_settings();
}

// Whether the processor can keep up, by the last second's pictures. True: something was changed.
bool ease_processor(double target, double wish) {
    if (std::exchange(g->loads_judged, g->loads) == g->loads) return false;
    const Load& s = g->load;
    if (!g->processor.second(s.pictures, s.ms, s.cpu_ms, target, wish)) return false;
    log_out("qilin_run: the processor %s (%.0f of %.0f pictures a second, %.1f ms of its work for each)\n",
            g->processor.sixty() ? "is too slow for the pictures: fewer from now on" : "has room again: the screen's whole rate from now on",
            s.pictures * 1000 / s.ms, target, s.cpu_ms / s.pictures);
    apply_settings();
    return true;
}

// A picture was shown `ms` after the last: whether the card can keep up with what it is asked.
void ease_card(gfx::Presenter& p, const gfx::Frame& frame, double ms) {
    const double card = frame.card_ms + p.card_ms(), spent = card - std::exchange(g->card_ms, card);
    const double showing = p.card_ms() - std::exchange(g->showing_ms, p.card_ms());
    if (spent >= 0) g->early.turn(g->turn_ms, spent), count_load(ms, spent);
    using Rate = platform::Settings::FrameRate;
    const platform::Settings& s = g->settings;
    const double refresh = g->seen_refresh > 0 ? double(g->seen_refresh) : 60;
    ui::CardEase::Asked asked;
    const bool displays = s.frame_rate == Rate::Display || s.frame_rate == Rate::Under;
    asked.target = s.frame_rate == Rate::Display ? refresh : s.frame_rate == Rate::Under ? platform::Settings::rate_under(refresh)
                   : s.frame_rate == Rate::Limit ? double(s.frame_rate_limit) : s.frame_rate == Rate::Unlimited ? 0.0 : 60.0;
    if (s.vsync) asked.target = std::min(asked.target, refresh);
    asked.wish = asked.target;
    if (g->spared_now.most || ((g->ease.sixty() || g->processor.sixty()) && displays))
        asked.target = std::min(asked.target, (g->spared_now.most ? double(g->spared_now.most) : platform::Settings::eased_rate(refresh)));
    g->target = asked.target;
    if (!clock::is_virtual() && ms < 500) report_game_work(int64_t(1e9 / (asked.target > 0 ? asked.target : refresh)));
    if (g->choice.running()) return look_for_settings(ms, std::max(spent, 0.0));
    if (g->options.hidden || spent < 0 || g->resting) return;
    if (displays && !g->spared_now.most && ease_processor(asked.target, asked.wish)) return;
    asked.rate = displays && !g->spared_now.most;
    asked.size = !s.resolution;
    asked.lines = p.resolution_scale_y();
    const bool was_sixty = g->ease.sixty();
    const uint32_t was_less = g->ease.less();
    if (!g->ease.picture(ms, spent, asked, showing)) return;
    const auto& second = g->ease.judged();
    const double pictures = std::max<double>(second.pictures, 1);
    log_out("qilin_run: the graphics card %s (%.0f of %.0f pictures a second, %.2f ms of its work for each, %.2f of it in showing them)\n",
            g->ease.less() < was_less     ? "has room again: a higher render resolution from now on"
            : was_sixty && !g->ease.sixty() ? "has room again: the screen's whole rate from now on"
            : g->ease.less()              ? "is too slow for the picture: a lower render resolution from now on"
                                          : "is too slow for the picture: fewer pictures a second from now on",
            pictures * 1000 / std::max(second.ms, 1.0), asked.target, second.card_ms / pictures, second.showing_ms / pictures);
    apply_settings();
}

// What the battery and the heat spare now (Settings::battery_way, platform/cooling.hpp).
Shell::Spared spared_by_now() {
    Shell::Spared s;
    if (g->window->saves_power() || (g->settings.spare_battery && g->window->on_battery())) {
        using Way = platform::Settings::BatteryWay;
        s.most = g->settings.battery_way == Way::Thirty ? 30 : 60, s.less = g->settings.battery_way == Way::Sixty ? 0 : 1;
    }
    if (const int cooling = g->window->cooling()) {
        s.most = cooling == platform::Cooling::kMost ? 30 : s.most ? s.most : 60;
        if (cooling > 1) s.less = 1;
    }
    return s;
}

// The window's size, its screen or the battery changed: what follows them is set again.
void follow_window() {
    if (!g->window || !g->presenter) return;
    uint32_t w = 0, h = 0;
    g->window->pixel_size(&w, &h);
    const Shell::Spared spared = spared_by_now();
    const bool resting = g->settings.rest_away && !g->focused && has_player();
    if (w == g->seen_w && h == g->seen_h && spared == g->spared_now && resting == g->resting && g->window->refresh_rate() == g->seen_refresh &&
        safe_area(*g->window) == g->seen_safe) return;
    if (g->spared_now.most && !spared.most) g->ease.restart(), g->processor.restart();  // (cooled down, or charged: it may manage again)
    g->spared_now = spared, g->resting = resting;
    // (A pause's last two thousandths of a second are spent looking at the clock, to end it in time: an eighth of a
    // processor core's work at 60 pictures a second, which a battery has to pay for.)
    sched::spare_processor(spared.most || g->window->on_battery());
    apply_settings();
}

// ------------------------------------------------------------ the pointer
// A pointer of the game's in the player's one strong colour: its light parts in it, its dark ones black.
void colour(uint8_t* pixel) {
    using Pointer = platform::Settings::Access::Pointer;
    const Pointer wanted = g->settings.access.pointer;
    if (wanted == Pointer::Own || !pixel[3]) return;
    constexpr uint8_t kColours[][3] = {{255, 230, 0}, {60, 255, 60}, {255, 70, 220}};
    const bool light = 2 * pixel[0] + 5 * pixel[1] + pixel[2] > 8 * 70;
    for (size_t k = 0; k < 3; ++k) pixel[k] = light ? kColours[size_t(wanted) - 1][k] : 0;
    pixel[3] = 255;
}

SDL_Surface* surface_of(const CursorImage::Frame& f, uint32_t scale) {
    SDL_Surface* const s = SDL_CreateSurface(int(f.width * scale), int(f.height * scale), SDL_PIXELFORMAT_RGBA32);
    if (!s) return nullptr;
    for (uint32_t y = 0; y < f.height * scale; ++y) {
        uint8_t* const row = static_cast<uint8_t*>(s->pixels) + size_t(y) * size_t(s->pitch);
        for (uint32_t x = 0; x < f.width * scale; ++x) {
            std::memcpy(row + size_t(x) * 4, f.rgba.data() + (size_t(y / scale) * f.width + x / scale) * 4, 4);
            colour(row + size_t(x) * 4);
        }
    }
    return s;
}

SDL_Cursor* make_cursor(const CursorImage& image, uint32_t scale) {
    if (image.frames.empty()) {
        SDL_SystemCursor which = SDL_SYSTEM_CURSOR_DEFAULT;
        switch (image.stock) {  // winuser.h's IDC_ numbers
            case 32513: which = SDL_SYSTEM_CURSOR_TEXT; break;
            case 32514: which = SDL_SYSTEM_CURSOR_WAIT; break;
            case 32515: which = SDL_SYSTEM_CURSOR_CROSSHAIR; break;
            case 32642: which = SDL_SYSTEM_CURSOR_NWSE_RESIZE; break;
            case 32643: which = SDL_SYSTEM_CURSOR_NESW_RESIZE; break;
            case 32644: which = SDL_SYSTEM_CURSOR_EW_RESIZE; break;
            case 32645: which = SDL_SYSTEM_CURSOR_NS_RESIZE; break;
            case 32646: which = SDL_SYSTEM_CURSOR_MOVE; break;
            case 32648: which = SDL_SYSTEM_CURSOR_NOT_ALLOWED; break;
            case 32649: which = SDL_SYSTEM_CURSOR_POINTER; break;
            case 32650: which = SDL_SYSTEM_CURSOR_PROGRESS; break;
            default: break;
        }
        return SDL_CreateSystemCursor(which);
    }
    std::vector<SDL_Surface*> surfaces;
    for (const CursorImage::Frame& f : image.frames) surfaces.push_back(surface_of(f, scale));
    SDL_Cursor* made = nullptr;
    if (std::ranges::find(surfaces, nullptr) == surfaces.end()) {
        const CursorImage::Frame& first = image.frames[image.order.empty() ? 0 : image.order[0] % image.frames.size()];
        const int hot_x = int(first.hot_x * scale), hot_y = int(first.hot_y * scale);
        if (image.order.size() > 1) {
            std::vector<SDL_CursorFrameInfo> steps;
            for (size_t k = 0; k < image.order.size(); ++k) {
                const uint32_t ticks = k < image.ticks.size() ? image.ticks[k] : 6;
                steps.push_back({surfaces[image.order[k] % surfaces.size()], std::max(1u, ticks * 1000 / 60)});
            }
            made = SDL_CreateAnimatedCursor(steps.data(), int(steps.size()), hot_x, hot_y);
        }
        if (!made) {
            const size_t k = image.order.empty() ? 0 : image.order[0] % surfaces.size();
            made = SDL_CreateColorCursor(surfaces[k], hot_x, hot_y);
        }
    }
    for (SDL_Surface* const s : surfaces) SDL_DestroySurface(s);
    return made;
}

// The pointer as a controller moves it, which the menu draws: the system's is the mouse's. False: it isn't to be drawn.
bool draw_pointer(const std::shared_ptr<const CursorImage>& image) {
    if (!g->menu) return false;
    constexpr float kRests = 5;  // seconds; the game's screens keep theirs, with something to point at
    const bool there = image && g->game.pointer_by_controller() &&
                       (g->game.pointer_rested() < kRests || g->game.scene() == platform::Scene::Screens);
    if (!there) {
        g->menu->show_pointer({});
        return false;
    }
    static const std::shared_ptr<const CursorImage> plain = [] {  // in a stock pointer's place: an arrow
        constexpr const char* kRows[] = {"#", "##", "#.#", "#..#", "#...#", "#....#", "#.....#", "#......#", "#.......#", "#........#",
                                         "#.....#####", "#..#..#", "#.# #..#", "##  #..#", "#    #..#", "     #..#", "      ##"};
        CursorImage::Frame f;
        f.width = 11, f.height = uint32_t(std::size(kRows));
        f.rgba.resize(size_t(f.width) * f.height * 4);
        for (size_t y = 0; y < std::size(kRows); ++y)
            for (size_t x = 0; kRows[y][x]; ++x)
                if (const char c = kRows[y][x]; c != ' ') {
                    uint8_t* const at = f.rgba.data() + (y * f.width + x) * 4;
                    at[0] = at[1] = at[2] = c == '#' ? 0 : 255, at[3] = 255;
                }
        auto made = std::make_shared<CursorImage>();
        made->frames.push_back(std::move(f));
        return made;
    }();
    const CursorImage& from = image->frames.empty() ? *plain : *image;
    size_t which = from.order.empty() ? 0 : from.order[0];
    if (from.order.size() > 1) {
        uint32_t whole = 0;
        const auto ticks = [&](size_t k) { return k < from.ticks.size() ? std::max(from.ticks[k], 1u) : 6u; };
        for (size_t k = 0; k < from.order.size(); ++k) whole += ticks(k);
        uint32_t at = uint32_t(SDL_GetTicks() * 60 / 1000 % whole);
        for (size_t k = 0; k < from.order.size(); at -= ticks(k++))
            if (at < ticks(k)) {
                which = from.order[k];
                break;
            }
    }
    const std::shared_ptr<const CursorImage> owner = image->frames.empty() ? plain : image;
    const CursorImage::Frame& f = owner->frames[which % owner->frames.size()];
    const platform::GameInput::Place& place = g->game.place();
    ui::Menu::Pointer p;
    p.width = f.width, p.height = f.height;
    p.pixels = {owner, &f.rgba};
    if (static std::shared_ptr<std::vector<uint8_t>> coloured; g->settings.access.pointer != platform::Settings::Access::Pointer::Own) {
        static const CursorImage::Frame* of = nullptr;
        static auto as = platform::Settings::Access::Pointer::Own;
        static std::shared_ptr<const CursorImage> kept;
        if (!coloured || of != &f || as != g->settings.access.pointer) {
            of = &f, as = g->settings.access.pointer, kept = owner;
            coloured = std::make_shared<std::vector<uint8_t>>(f.rgba);
            for (size_t k = 0; k + 4 <= coloured->size(); k += 4) colour(coloured->data() + k);
        }
        p.pixels = coloured;
    }
    p.size = std::max(place.h / std::max(place.game_height, 1.0f), 1.0f) * float(image->frames.empty() ? 1u : std::clamp(g->settings.pointer_size, 1u, 4u));
    p.x = place.x + g->game.x() * place.w - float(f.hot_x) * p.size;
    p.y = place.y + g->game.y() * place.h - float(f.hot_y) * p.size;
    g->menu->show_pointer(std::move(p));
    return true;
}

// The game's pointer over its picture, as large there as the game's own would be (whole multiples of it).
void follow_cursor() {
    if (!has_player() || g->in_menu) return;
    const auto& wanted = g->direct3d_cursor ? g->direct3d_cursor : g->system_cursor;
    // (While a controller plays, the mouse's stands over the picture for nothing.)
    const bool drawn = draw_pointer(wanted), idle = g->by_controller && g->game.pointer_rested() > 3;
    g->window->set_game_cursor(wanted && !drawn && !idle ? platform::Window::GameCursor::Shown : platform::Window::GameCursor::Hidden);
    if (!wanted) return;
    int w = 0, h = 0;
    uint32_t scale = 1;
    if (g->presenter && SDL_GetWindowSize(g->window->sdl(), &w, &h) && w > 0 && h > 0)
        scale = std::clamp(
            uint32_t(std::lround(double(g->presenter->shown(uint32_t(w), uint32_t(h)).height) / g->height)), 1u, 8u);
    if (wanted->frames.size()) scale *= std::clamp(g->settings.pointer_size, 1u, 4u);
    static auto colour_shown = g->settings.access.pointer;
    if (std::exchange(colour_shown, g->settings.access.pointer) == g->settings.access.pointer && g->cursor_set && wanted == g->shown_cursor && scale == g->cursor_scale) return;
    SDL_Cursor* const made = make_cursor(*wanted, scale);
    if (!made) {
        static bool said = false;
        if (!std::exchange(said, true))
            log_error("qilin_run: a pointer of the game's can't be made (SDL: %s)\n", SDL_GetError());
    } else {
        SDL_SetCursor(made);
        if (g->made_cursor) SDL_DestroyCursor(g->made_cursor);
        g->made_cursor = made;
    }
    g->shown_cursor = wanted, g->cursor_scale = scale, g->cursor_set = true;
    if (!g->unseen) return;
    const size_t frames = wanted->frames.size();
    log_out("qilin_run: pointer: %s %u, %zu pictures, %u times as large\n", frames ? "the game's" : "the system's",
            unsigned(wanted->stock), frames, unsigned(scale));
}

// ------------------------------------------------------------ the end
// From here on the game closes by itself. quit_by is looked at on its first thread, which may wait for another of them
// for good: nothing was left to see then, and the next start was told that the game is running.
void game_ends() {
    static bool begun = false;
    if (std::exchange(begun, true)) return;
    expect_end(15s, sched::all_wait, [] {
        static char text[16384];
        const size_t n = sched::describe_threads(text, sizeof text);
        log_error("The game's threads:\n%.*s", int(n), text);
        run_at_stop("closing");
    });
}

void ask_to_quit(const char* who) {
    if (g->quitting) return;
    g->quitting = true;
    g->quit_by = Steady::now() + 3s;
    log_out("qilin_run: %s after %llu frames\n", who, static_cast<unsigned long long>(frames_shown()));
    if (g->menu && g->menu->open()) g->menu->close_and_save();
    if (g->window) g->window->hide();  // (gone at once: what is still to be written follows)
    win::mixer::set_volume(0);
    // The game closes as by its window's button, and writes its own settings; one that asks something instead, or is
    // in the middle of a film, isn't waited for.
    if (!win::window_exists()) win::end_process(0);
    game_ends();
    win::post_close();
}

// Before the game is closed at sea: saved first, where that is `wanted`. True: it is still to come, at the next step.
bool saves_first(bool wanted) {
    if (g->quitting || !g->hooks.save_now) return false;
    if (g->save_by == Steady::time_point{}) {
        if (!wanted || !g->hooks.save_now()) return false;
        g->save_by = Steady::now() + 2s;
        if (g->menu && g->menu->open()) g->menu->close_and_save();  // (the game stands still under it)
    }
    return g->hooks.saves_soon() && Steady::now() < g->save_by;
}

// The window closed by its button, a slip of the hand in the middle of a career: asked about, unless it is closed again.
bool asks_first() {
    if (!has_player() || g->quitting || !g->menu || !g->menu->ok() || !g->presenter || g->presenter->lost()) return false;
    if (!g->menu->open()) g->close_asked = false;
    if (g->close_asked || !g->hooks.unsaved || g->hooks.unsaved() < 60 || !g->window->forget_close()) return false;
    log_out("qilin_run: the window was closed with %u s not saved: the player is asked\n", unsigned(g->hooks.unsaved()));
    g->close_asked = true, g->save_by = {};
    if (g->window->minimized()) SDL_RestoreWindow(g->window->sdl());  // (from the taskbar: nobody would see the question)
    g->menu->ask_quit();
    return true;
}

void look_at_quit() {
    const bool saved = g->settings.play.autosave_quit;
    // (Windows ends, and there is no time for a question: what was sailed isn't lost.)
    if (quit_asked() && !saves_first(has_player())) ask_to_quit("the system asked the game to end,");
    else if (g->window && g->window->quit_requested() && !saves_first(saved) && !asks_first()) ask_to_quit("the window was closed");
    else if (g->menu && g->menu->quit_requested() && !saves_first(saved)) ask_to_quit("the player quit from the menu");
    if (g->quitting && Steady::now() > g->quit_by) win::end_process(0);
}

// ------------------------------------------------------------ the script
void window_key(const std::string& name, bool down) {
    if (!g->window) return log_error("qilin_run: the script's window-%s needs a window (--hidden)\n", name.c_str());
    const bool alt = name.starts_with("Alt+");
    SDL_Event e;
    std::memset(&e, 0, sizeof e);
    e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    e.key.scancode = SDL_Scancode(platform::press_named(alt ? name.substr(4) : name));
    e.key.key = SDL_GetKeyFromScancode(e.key.scancode, SDL_KMOD_NONE, false);
    e.key.down = down;
    e.key.mod = alt ? SDL_KMOD_LALT : SDL_KMOD_NONE;
    e.key.windowID = SDL_GetWindowID(g->window->sdl());
    SDL_PushEvent(&e);
}

// The game's memory, for a script that starts one of its modes or looks at its numbers.
void touch_memory(const ScriptAct& act) {
    const rt::Context* c = current_context();
    const bool write = act.kind == ScriptAct::Kind::poke;
    const uint32_t size = write ? uint32_t(act.name.size() / 2) : uint32_t(act.x) * 4;
    if (!c || !guest_readable(act.address, size))
        return log_error("qilin_run: the script: nothing at %08X\n", act.address);
    if (write) {
        for (uint32_t i = 0; i < size; ++i)
            c->mem[act.address + i] = uint8_t(std::stoul(act.name.substr(i * 2, 2), nullptr, 16));
        return log_out("script: %08X is %s now\n", act.address, act.name.c_str());
    }
    std::string words;
    for (uint32_t i = 0; i < size; i += 4) words += strf(" %08X", ld32(*c, act.address + i));
    log_out("script: %08X has%s (esp %08X)\n", act.address, words.c_str(), c->esp);
}

// The same things done as SDL's events where the script stands for a whole player. True: done.
bool act_as_player(const ScriptAct& act) {
    using Kind = ScriptAct::Kind;
    if (!g->unseen) return false;
    switch (act.kind) {
        case Kind::key: return g->unseen->key(platform::press_named(act.name), act.down), true;
        case Kind::aim: {
            int w = 0, h = 0;
            if (!g->presenter || !SDL_GetWindowSize(g->window->sdl(), &w, &h) || w <= 0 || h <= 0) return true;
            const auto at = g->presenter->shown(uint32_t(w), uint32_t(h));
            g->unseen->pointer(float(at.x) + (float(act.x) + 0.5f) / float(g->width) * float(at.width),
                               float(at.y) + (float(act.y) + 0.5f) / float(g->height) * float(at.height));
            return true;
        }
        case Kind::text: return g->unseen->text(act.name), true;
        case Kind::focus: return g->window->pretend_focus(act.down), g->unseen->focus(act.down), true;
        case Kind::close: return g->unseen->close(), true;
        case Kind::pad:
            if (!g->unseen->plugged()) return false;
            for (uint32_t c = 0; c < platform::kControlCount; ++c)
                if (act.name == platform::control_name(platform::Control(c)))
                    g->unseen->hold(platform::Control(c), act.down);
            return true;
        default: return false;
    }
}

// What the script does to the window itself.
void change_window(const ScriptAct& act) {
    using Kind = ScriptAct::Kind;
    if (!g->window) return log_error("qilin_run: the script changes a window: --hidden or --unseen has one\n");
    if (act.kind == Kind::screen) return g->window->pretend_refresh(float(act.x));
    if (act.kind == Kind::size) {
        if (!SDL_SetWindowSize(g->window->sdl(), act.x, act.y))
            log_error("qilin_run: the script: no window of %dx%d (SDL: %s)\n", act.x, act.y, SDL_GetError());
        return;
    }
    g->window->pretend_minimized(act.down);
    if (g->unseen) g->window->pretend_focus(!act.down), g->unseen->focus(!act.down);
}

void plug_controller(bool in) {
    if (!g->unseen) return log_error("qilin_run: the script's controller needs --unseen\n");
    std::string why;
    if (!in) return g->unseen->unplug();
    if (!g->unseen->plug(&why)) log_error("qilin_run: no controller for the script (SDL: %s)\n", why.c_str());
}

void run_script() {
    if (g->script.finished()) return;
    static int64_t ms = 0;  // (the clock stands still under the menu)
    if (!g->in_menu) ms = std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - g->began).count();
    for (const ScriptAct& act : g->script.due(frames_shown() + g->menu_rounds, uint64_t(ms) + g->menu_rounds * 15)) {
        if (act_as_player(act)) continue;
        switch (act.kind) {
            case ScriptAct::Kind::key: g->game.hold(act.name, act.down); break;
            case ScriptAct::Kind::aim:
                g->game.aim((float(act.x) + 0.5f) / float(g->width), (float(act.y) + 0.5f) / float(g->height));
                break;
            case ScriptAct::Kind::text:
                win::post_game_events(g->game.take(), g->width, g->height);
                win::post_text(act.name.c_str());
                break;
            case ScriptAct::Kind::pad:
                if (act.down)
                    g->scripted_held.push_back(act.name);
                else
                    std::erase(g->scripted_held, act.name);
                g->scripted = {};
                for (const std::string& held : g->scripted_held)
                    for (uint32_t c = 0; c < platform::kControlCount; ++c)
                        if (held == platform::control_name(platform::Control(c)))
                            platform::push_control(g->scripted, platform::Control(c));
                break;
            case ScriptAct::Kind::window_key: window_key(act.name, act.down); break;
            case ScriptAct::Kind::shot:
                if (act.x) g->series = act.name, g->series_left = uint32_t(act.x), g->series_taken = 0;
                else g->shots.push_back(act.name);
                break;
            case ScriptAct::Kind::focus: win::post_active(act.down); break;
            case ScriptAct::Kind::close: win::post_close(); break;
            case ScriptAct::Kind::say:
                log_out("script: %s\n", act.name.c_str());
                // (What stands over the picture, which the pictures written leave out.)
                if (act.name == "status") log_out("%s\n%s\n", g->hooks.hint ? g->hooks.hint().c_str() : "", g->hooks.status ? g->hooks.status().c_str() : "");
                win::mixer::note("say " + act.name);
                break;
            case ScriptAct::Kind::poke:
            case ScriptAct::Kind::peek: touch_memory(act); break;
            case ScriptAct::Kind::quit: win::end_process(0); break;
            case ScriptAct::Kind::size:
            case ScriptAct::Kind::minimize:
            case ScriptAct::Kind::screen: change_window(act); break;
            case ScriptAct::Kind::room:
                platform::leave_room(act.down ? std::optional<uint64_t>(act.x) : std::nullopt);
                break;
            case ScriptAct::Kind::plug: plug_controller(act.down); break;
        }
    }
}

void take_shots() {
    if (g->series_left) {
        --g->series_left;
        g->shots.push_back(strf("%s_%03u", g->series.c_str(), unsigned(g->series_taken++)));
    }
    if (g->shots.empty() || !g->presenter) return;
    const auto folder = g->options.shots.empty() ? g->options.data / "shots" : g->options.shots;
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    uint32_t w = g->width, h = g->height;
    if (g->window) g->window->pixel_size(&w, &h);
    for (const std::string& name : std::exchange(g->shots, {})) {
        win::mixer::note("shot " + name);
        const std::string file =
            name.empty() ? strf("shot_%06llu", static_cast<unsigned long long>(frames_shown())) : name;
        gfx::write_png_later(utf8_path(folder / native_path(file + ".png")),
                             g->window ? g->presenter->read_presented(w, h, true) : g->presenter->read_frame());
    }
}

// ------------------------------------------------------------ what user32 asks for
bool on_event(const SDL_Event& e) {
    if (has_player() && (e.type == SDL_EVENT_WINDOW_FOCUS_LOST || e.type == SDL_EVENT_WINDOW_FOCUS_GAINED)) {
        g->focused = e.type == SDL_EVENT_WINDOW_FOCUS_GAINED;
        g->back |= g->focused;
        win::post_active(g->focused);
        sound_settings(g->settings);
    }
    if (g->settings.screen_colours && (e.type == SDL_EVENT_WINDOW_DISPLAY_CHANGED || e.type == SDL_EVENT_WINDOW_ICCPROF_CHANGED)) apply_settings();
    if (e.type == SDL_EVENT_DROP_FILE && e.drop.data && has_player())
        platform::file_writes().post([data = g->options.data, from = native_path(e.drop.data)] { return take_in_dropped(data, from); });
    const bool taken = g->menu && g->menu->handle(e);
    // (Controllers are heard without the focus.)
    const bool pads = e.type >= SDL_EVENT_GAMEPAD_AXIS_MOTION && e.type <= SDL_EVENT_GAMEPAD_SENSOR_UPDATE;
    if (!taken && !(pads && (!g->input.focused() || (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && g->in_menu)))) g->game.on_event(e);
    return taken;
}

// What the keyboards on the screen go by (text_field.hpp).
// A phone's on-screen controls are a controller of SDL's as well (TouchPad.java, touch_controls.hpp): who plays with
// them has fingers on the screen.
bool real_controller() { return !kHandheld || platform::Input::pads_there() == platform::Input::PadsThere::Real; }
void who_plays(const platform::PadState& pad, const std::vector<platform::GameEvent>& events) {
    using Kind = platform::GameEvent::Kind;
    for (const platform::GameEvent& e : events) {
        if (e.kind == Kind::Button && e.down) g->tapped = true;
        if (e.keyboard && e.kind != Kind::Pointer && e.kind != Kind::Wheel) g->by_controller = false;
    }
    if (controller_used(pad) && real_controller()) g->by_controller = true;
}
Typing typing_now() {
    Typing now;
    now.window = g->window->sdl();
    now.in_menu = g->in_menu;
    if (!now.in_menu) now.field = win::typing_field();
    now.tapped = std::exchange(g->tapped, false);
    now.back = std::exchange(g->back, false);
    now.controller = g->by_controller;
    now.setting = g->settings.name_keyboard;
    now.script = g->options.hidden;
    int w = 0, h = 0;
    if (!SDL_GetWindowSize(now.window, &w, &h)) return now;
    now.width = float(w), now.height = float(h);
    if (!g->presenter || w <= 0 || h <= 0) return now;
    const auto at = g->presenter->shown(uint32_t(w), uint32_t(h));
    if (at.width && at.height)
        now.x = float(at.x), now.y = float(at.y), now.width = float(at.width), now.height = float(at.height);
    return now;
}

// The port's own keyboard (ui/name_keys.hpp).
ui::NameKeys::Pad keys_pad(const platform::PadState& pad) {
    using namespace platform;
    constexpr int kPushed = 16000;
    const auto way = [&](uint16_t less, uint16_t more, int stick) {
        return (pad.buttons & less) || stick < -kPushed ? -1 : (pad.buttons & more) || stick > kPushed ? 1 : 0;
    };
    ui::NameKeys::Pad out;
    out.across = way(kPadLeft, kPadRight, pad.thumbs[0]);
    out.down = way(kPadUp, kPadDown, -pad.thumbs[1]);
    const auto held = [&](PadAnalog a) { return pad.analog[a] > 96; };
    out.press = held(kPadA), out.erase = held(kPadB), out.space = held(kPadX), out.shift = held(kPadY);
    out.accents = held(kPadWhite) || held(kPadBlack), out.done = (pad.buttons & kPadStart) != 0;
    return out;
}
void follow_name() {
    const Typing now = typing_now();
    const bool wanted = follow_typing(now);
    if (!g->menu) return;
    ui::NameKeys& keys = g->menu->name_keys();
    const bool field = now.field && !now.in_menu;
    const float foot = field ? now.y + (now.field->top + now.field->height) * now.height : 0;
    g->menu->name_typed(field, foot);
    // (The game is seen to have left the name only a moment after it did. An empty one it asks for again.)
    if (wanted && SDL_GetTicks() >= g->name_done) {
        keys.show(keys_pad(platform::GameInput::all_ports(g->input)));
        keys.word_begins(now.field->name.empty() || now.field->name.ends_with(' '));
    } else if (keys.shown()) {
        keys.hide();
        g->input.hold_until_released();  // the press that ended the name isn't also the game's
    }
}
// What was typed on it, as the events a real keyboard makes.
void type_name(const platform::PadState& pad) {
    ui::NameKeys& keys = g->menu->name_keys();
    keys.pad(keys_pad(pad), SDL_GetTicks());
    for (const ui::NameKeys::Typed& typed : keys.take()) {
        SDL_Event e;
        std::memset(&e, 0, sizeof e);
        if (typed.kind == ui::NameKeys::Typed::Kind::Letter) {
            char utf8[5] = {};
            SDL_UCS4ToUTF8(typed.letter, utf8);
            e.type = SDL_EVENT_TEXT_INPUT, e.text.text = utf8;
            g->game.on_event(e);
            continue;
        }
        const bool done = typed.kind == ui::NameKeys::Typed::Kind::Done;
        if (done) g->name_done = SDL_GetTicks() + 600;
        e.key.scancode = done ? SDL_SCANCODE_RETURN : SDL_SCANCODE_BACKSPACE;
        for (const bool down : {true, false}) {
            e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP, e.key.down = down;
            g->game.on_event(e);
        }
    }
    win::post_game_events(g->game.take(), g->width, g->height);
}
// A controller's buttons press keys of the game's that are letters (A is F): none of them is meant for a name.
bool types_by_controller(const platform::GameEvent& e) {
    if (e.kind != platform::GameEvent::Kind::Key || e.keyboard) return false;
    const uint32_t key = platform::windows_key(e.press).virtual_key;
    return e.down && key >= 0x20 && !(key >= 0x21 && key <= 0x2F) && !(key >= 0x70 && key <= 0x87);
}

#if defined(__ANDROID__) || defined(QILIN_IOS)
// The player goes to another app, where the system may end this one without a word: what was sailed since the last save
// isn't lost. The game goes on for the moment that takes; it can't save under the menu, which waits, or opens again.
void leave() {
    if (!g->hooks.save_now || !g->hooks.unsaved || g->hooks.unsaved() < 60 || g->quitting || !g->hooks.save_now()) return;
    g->leave_by = Steady::now() + 700ms;
    if (g->menu && g->menu->open()) g->menu->close_and_save(), g->menu_after = true;
}
// Whether that is still to come.
bool leaving() {
    if (g->leave_by == Steady::time_point{}) return false;
    const bool waits = g->hooks.saves_soon() && Steady::now() < g->leave_by;
    if (!waits) g->leave_by = {};
    if (g->menu) g->menu->hold_pause(waits);
    if (!waits && std::exchange(g->menu_after, false) && g->menu) g->menu->reopen();
    return waits;
}
#endif

void hear_phone() {
#if defined(__ANDROID__) || defined(QILIN_IOS)
    using platform::phone::Told;
    if (platform::phone::take(Told::Leaving)) leave();
    if (leaving()) return;
    const bool pause = platform::phone::take(Told::Pause), call = platform::phone::take(Told::Call),
               headphones = platform::phone::take(Told::Headphones);
    if (g->menu && (pause || call || headphones)) g->menu->pause_for_phone();
#endif
}

#if defined(QILIN_IOS)
// iPadOS allows no GPU work in the background. The system's word comes while this thread looks at the window's events, so
// the drawing is finished there and then, before the system's call returns (Window::set_park_pause).
void park_drawing() {
    g->leave_by = {};  // (no time is left for it)
    if (g->presenter) g->presenter->park(true);
    g->window->set_parked(true);
}
// The game stands still from the home screen's coming to its going: drawn on until its next picture, it was ended.
void wait_in_background() {
    static bool was = false;
    if (!std::exchange(was, g->window->in_background()) && was) leave();
    if (!was || leaving()) return;
    let_memory_go();
    const Pause pause;
    park_drawing();
    if (g->menu) g->menu->keep();
    while (g->window->in_background() && !g->window->quit_requested()) {
        g->window->pump(&g->input, on_event);
        std::this_thread::sleep_for(20ms);
    }
    if (g->presenter) g->presenter->park(false);
    g->window->set_parked(false);
}
#endif

// The key that hurries the game, as it is held.
void hurry() {
    if (!g->hooks.hurry) return;
    const std::string& key = g->settings.play.hurry_key;
    const SDL_Scancode code = key.empty() || !has_player() || !g->focused ? SDL_SCANCODE_UNKNOWN : SDL_GetScancodeFromName(key.c_str());
    int count = 0;
    const bool* const held = SDL_GetKeyboardState(&count);
    g->hooks.hurry(code != SDL_SCANCODE_UNKNOWN && int(code) < count && held[code]);
}

// A pointer that rests clicks by itself, once each time it has come to rest; and the one held in the corner opens the
// menu. Moved by the mouse, a controller or whatever else moves it.
void rest_clicks() {
    static float x = -1, y = -1;
    static Steady::time_point since{};
    static bool clicked = true, held = false;
    const auto& access = g->settings.access;
    if (std::exchange(held, false)) g->game.click(false);
    const auto now = Steady::now();
    const float new_x = g->game.x(), new_y = g->game.y();
    if (std::abs(new_x - x) > 0.004f || std::abs(new_y - y) > 0.006f) {
        x = new_x, y = new_y, since = now, clicked = false;
        if (g->hooks.pointer) g->hooks.pointer(x, y, 0);
        return;
    }
    if (g->hooks.pointer) g->hooks.pointer(x, y, std::chrono::duration<float>(now - since).count());
    if (clicked || (!access.dwell && !access.corner_menu) || (!g->focused && has_player()) || g->game.held(platform::kPressMouseLeft)) return;
    const auto rested = now - since;
    if (access.corner_menu && x < 0.01f && y < 0.015f) {
        if (rested >= 1s && g->menu && !g->menu->open()) clicked = true, g->menu->show_menu();
        return;
    }
    if (!access.dwell || rested < std::chrono::milliseconds(access.dwell)) return;
    clicked = held = true;
    g->game.click(true);
}

void pump() {
    if (!g || g->stopped || g->pumping || !sched::on_main_thread()) return;
    g->pumping = true;
    run_script();
    const bool name_asked = !g->in_menu && win::typing_field().has_value();
    g->game.set_typing(name_asked);
    g->game.set_scene(win::scene());
    const win::PointerOver over = win::pointer_over();
    g->game.set_pointer_over(over.world, over.page);
    if (g->window && !g->quitting && show_asked()) {
        log_out("qilin_run: started a second time: the window is brought to the front\n");
        if (!g->options.hidden) {
            if (g->window->minimized()) SDL_RestoreWindow(g->window->sdl());
            SDL_RaiseWindow(g->window->sdl());
        }
        show_done();
    }
    if (g->window && !g->quitting) {
        g->window->pump(&g->input, on_event);
        g->window->play_keys(g->settings.quiet_sticky && !g->in_menu && !g->asking, g->settings.keep_system_keys && !g->in_menu && !g->asking);
#if defined(QILIN_IOS)
        wait_in_background();
#endif
        int w = 0, h = 0;
        if (g->presenter && SDL_GetWindowSize(g->window->sdl(), &w, &h) && w > 0 && h > 0) {
            const auto at = g->presenter->shown(uint32_t(w), uint32_t(h));
            if (at.width && at.height)
                g->game.set_picture(
                    {float(at.x), float(at.y), float(at.width), float(at.height), float(g->width), float(g->height)});
        }
        g->window->hold_pointer(g->settings.hold_pointer && !g->in_menu && !g->asking);
        hear_phone();
        if (has_player()) follow_name();
    }
    if (!g->in_menu) {
        const auto now = clock::now();
        const float seconds =
            g->updated == clock::Clock::time_point{} ? 0.0f : std::chrono::duration<float>(now - g->updated).count();
        g->updated = now;
        platform::PadState pad = platform::GameInput::all_ports(g->input);
        if (!g->scripted_held.empty()) pad = g->scripted;
        // The port's own keyboard has the controller to itself while it is there.
        const bool keys = has_player() && g->menu && !g->menu->open() && g->menu->name_keys().shown();
        g->game.set_scene(win::scene());
        g->game.update(keys ? platform::PadState{} : pad, seconds);
        win::steer(g->game.helm());
        // (Not on the desk of somebody who plays with the keyboard. In steps: a Bluetooth controller is slow to answer
        // while it is told of every small change.)
        if (g->menu) g->menu->played_by(g->by_controller);
        const bool shakes = g->by_controller || !real_controller();
        auto [heavy, light] = shakes ? win::motors() : std::pair<uint16_t, uint16_t>{};
        if (shakes && g->settings.rumble_more)
            if (const float loud = win::mixer::thump(); loud > 0) heavy = std::max(heavy, uint16_t(loud * 0xB000)), light = std::max(light, uint16_t(loud * 0x7000));
        const auto step = [](uint16_t speed) { return uint16_t(std::min((uint32_t(speed) + 0xFFF) / 0x1000 * 0x1000, 0xFFFFu)); };
        // The controller in the hand: they all play as one, and the first may lie on a shelf.
        for (uint32_t port = 0; port < platform::Input::kPorts; ++port)
            if (port != g->input.in_hand() && controller_used(g->input.state(port))) g->input.rumble(g->input.in_hand(), 0, 0), g->input.take_in_hand(port);
        g->input.rumble(g->input.in_hand(), step(heavy), step(light));
        hurry();
        rest_clicks();
        std::vector<platform::GameEvent> events = g->game.take();
        who_plays(pad, events);
        if (has_player() && win::typing_field()) std::erase_if(events, types_by_controller);
        // (A phone or tablet with a keyboard connected takes no text while none is asked for, as that would bring its own
        // keyboard up: the game never heard its letter keys.)
        const bool text = !g->window || SDL_TextInputActive(g->window->sdl());
        win::post_game_events(events, g->width, g->height, !name_asked || text || !kHandheld);
        if (keys) type_name(pad);
        follow_cursor();
    }
    look_at_quit();
    look_at_memory();
    g->pumping = false;
}

void picture_size(uint32_t width, uint32_t height) {
    if (!width || !height) return;
    g->width = width, g->height = height;
    g->hooks.width = width, g->hooks.height = height;
    g->game.set_picture(
        {0, 0, float(width), float(height), float(width), float(height)});  // (until the window's is known)
    apply_settings();
}

uint32_t message_box(const std::string& title, const std::string& text, uint32_t type) {
    // MessageBox's types: the buttons (type & 15), the picture (type & 0xF0), the default button (type & 0xF00).
    struct Button {
        int id;
        const char* label;
    };
    static constexpr Button kOk{1, "OK"}, kCancel{2, "Cancel"}, kAbort{3, "Abort"}, kRetry{4, "Retry"},
        kIgnore{5, "Ignore"}, kYes{6, "Yes"}, kNo{7, "No"};
    std::vector<Button> shown;
    switch (type & 15) {
        case 1: shown = {kOk, kCancel}; break;
        case 2: shown = {kAbort, kRetry, kIgnore}; break;
        case 3: shown = {kYes, kNo, kCancel}; break;
        case 4: shown = {kYes, kNo}; break;
        case 5: shown = {kRetry, kCancel}; break;
        default: shown = {kOk}; break;
    }
    const size_t first = std::min<size_t>(type >> 8 & 15, shown.size() - 1);
    log_out("qilin_run: the game asks: %s: %s\n", title.c_str(), text.c_str());
    if (g->quitting) return uint32_t(shown[0].id);
    const int refuse = shown.size() == 1 || (type & 15) == 4 ? shown.back().id : shown.back().id == 5 ? 3 : 2;
    std::vector<SDL_MessageBoxButtonData> buttons;
    for (size_t k = shown.size(); k-- > 0;) {  // (SDL puts the first one rightmost)
        SDL_MessageBoxButtonFlags flags = 0;
        if (k == first) flags |= SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT;
        if (shown[k].id == refuse) flags |= SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT;
        buttons.push_back({flags, shown[k].id, shown[k].label});
    }
    const uint32_t picture = type >> 4 & 15;
    const SDL_MessageBoxFlags kind = picture == 1   ? SDL_MESSAGEBOX_ERROR
                                     : picture == 3 ? SDL_MESSAGEBOX_WARNING
                                                    : SDL_MESSAGEBOX_INFORMATION;
    const SDL_MessageBoxData box = {kind,           g->window->sdl(), title.c_str(), text.c_str(), int(buttons.size()),
                                    buttons.data(), nullptr};
    int pressed = refuse;
    {
        const Pause pause;
        g->game.let_go();
        g->window->hold_pointer(false);
        g->asking = true;
        if (!questions::ask(box, &pressed) || pressed < 0) pressed = refuse;
        g->asking = false;
    }
    return uint32_t(pressed);
}

// The main menu's page of the web. (It named the address to a browser the registry told it of, and nothing opened.)
bool open_page(const std::string& address) {
    if (questions::answered()) return log_out("qilin_run: the page %s would be opened\n", address.c_str()), true;
    if (SDL_OpenURL(address.c_str())) return log_out("qilin_run: the page %s is opened\n", address.c_str()), true;
    log_error("qilin_run: it couldn't be (SDL: %s)\n", SDL_GetError());
    platform::saves::tell("No browser could be opened for " + address);
    return true;
}

// ------------------------------------------------------------ frames
// The menu is open: the game stands still under it, its last picture shown again with the menu over it.
void menu_loop(gfx::Presenter& p) {
    leave_choice();
    const Pause pause;
    g->in_menu = true;
    platform::phone::say(platform::phone::Say::Menu, 1);
    g->window->want_cursor(true);
    g->window->hold_pointer(false);
    g->window->set_waiting(true);
    g->game.let_go();
    while (g->menu->open() && !g->quitting && !p.lost()) {
        pump();
        if (!g->menu->open() || g->quitting) break;
        follow_window();
        if (g->menu->wants_frame() && !g->window->minimized()) {
            g->menu->tick();
            if (!g->menu->show_photo()) p.present_again();
            take_shots();
        }
        std::this_thread::sleep_for(15ms);
        ++g->menu_rounds;
    }
    g->window->set_waiting(false);
    g->window->want_cursor(false);
    g->in_menu = false;
    platform::phone::say(platform::phone::Say::Menu, 0);
    g->cursor_set = false;
    g->input.hold_until_released();  // the press that closed the menu isn't also the game's
    g->menu->restart_frame_times();
    if (g->hooks.stood_still) g->hooks.stood_still();
}

#if defined(__ANDROID__)
// SDL holds the whole game while the app is away; the time is taken off its clocks.
void app_away(bool away) {
    static std::unique_ptr<Pause> pause;
    if (away && g->menu) g->menu->keep();
    if (away && !pause) pause = std::make_unique<Pause>();
    if (away) let_memory_go();
    if (!away) pause.reset();
    if (g->presenter) follow_rate(away);
}
#endif

// The next frame's time by the rate asked for. At the game's own it is sixty a second at most, as on the screens it
// was made for; with a clock of its own (virtual time) a frame is a sixtieth of a second, or --virtual-rate's part,
// however long it took.
void pace() {
    if (g->quitting) return;
    float rate = clock::virtual_rate() && g->rate != 0 ? float(clock::virtual_rate())
                 : g->rate == 0 || clock::is_virtual() ? 60.0f
                                                       : g->rate;
    // (The map moves as far with each picture, however many there are: no more of them than it was made for.)
    if (win::on_map() && (rate < 0 || rate > 60)) rate = 60;
    if (rate < 0) return;
    const auto step = std::chrono::nanoseconds(int64_t(1e9 / double(rate)));
    const auto now = clock::now();
    // (Behind by more than a frame: counted from now, not caught up.)
    if (g->next_frame == clock::Clock::time_point{} || now - g->next_frame > step)
        g->next_frame = now;
    else
        g->next_frame += step;
    if (g->next_frame > now) sched::pace_until(g->next_frame);
}

// What a page's nap of `ms` after a picture may take, for the next one to come in time. (A round takes what the last one
// did: turn_ms, its nap among it.)
uint32_t nap_length(uint32_t ms) {
    const double turn = g->rate < 0 ? 0 : 1000.0 / double(g->rate == 0 ? 60.0f : g->rate);
    const double left = turn - (g->turn_ms - double(g->napped)) - 3;
    return g->napped = uint32_t(std::clamp(left, 1.0, double(ms)));
}

// The computer slept since the last frame. (Two minutes without one are taken for that too: some laptops' sleep isn't one
// to their own clock.)
void look_at_sleep() {
    const auto now = Steady::now();
    const auto asleep = time_asleep().value_or(0ns);
    if (g->looked != Steady::time_point{} && (asleep - g->asleep > 2s || now - g->looked > 2min) && g->menu) g->menu->computer_slept();
    g->looked = now, g->asleep = asleep;
}

}  // namespace

bool start_shell(const ShellOptions& options, std::string* why) {
    static Shell& shell = *new Shell;  // (the run ends without destructors)
    g = &shell;
    g->options = options;
    if (!options.script.empty()) {
        auto script = InputScript::parse(options.script, why);
        if (!script) return *why = "the input script: " + *why, false;
        g->script = std::move(*script);
    }
    g->settings = platform::load_settings(options.data);
    log_settings(g->settings);
    std::string changed;
    for (const std::string& line : platform::changed_settings(g->settings)) changed += line + "; ";
    kept_report::fact(kept_report::Fact::Settings, "settings: " + (changed.empty() ? "the defaults" : changed));
    g->hooks.computer = computer_line();
    g->began = clock::now();
    g->hooks.rumble = true;
    if (options.window) g->hooks.find_settings = find_settings;
    g->hooks.welcome = options.window && !options.hidden && !questions::answered();
    if (!g->hooks.frame_rate) g->hooks.frame_rate = [](float rate) { g->rate = rate, g->next_frame = {}; };

    gfx::tell_png_failures([](const std::string& path) {
        platform::saves::tell("The picture " + utf8_path(native_path(path).filename()) +
                              " couldn't be written: is the disk full?");
    });
    win::WindowHooks hooks;
    hooks.pump = pump;
    hooks.created = [](const std::string&, uint32_t w, uint32_t h) { picture_size(w, h); };
    hooks.resized = picture_size;
    hooks.ending = game_ends;
    hooks.cursor = [](std::shared_ptr<const CursorImage> image) { g->system_cursor = std::move(image); };
    if (options.window) {
        // The window is the runtime's, there from the start; the game's own is made behind it.
        const bool full = options.fullscreen.value_or(g->settings.fullscreen) ||
                          (!options.hidden && platform::Window::in_game_mode());
        const float shape = platform::aspect_ratio(g->settings, platform::Window::main_screen_aspect());
        constexpr uint32_t kLines = 768;
        const uint32_t across = opening_width(shape, kLines);
        g->window =
            platform::Window::create(std::string(game::kTitle), across, kLines, full && !options.hidden, why, options.hidden,
                                     options.hidden ? std::filesystem::path() : options.data / "window.txt");
        if (!g->window) return *why = "The game's window can't be opened (" + *why + ").", false;
        if (options.hidden && options.unseen) {
            g->unseen = std::make_unique<ScriptedPlayer>(g->window->sdl());
            g->window->pretend_focus(true);
        }
        if (has_player() && g->input.start()) g->input.add_mappings(options.data / "gamecontrollerdb.txt");
#if defined(__ANDROID__)
        g->window->set_away(app_away);
#elif defined(QILIN_IOS)
        g->window->set_park_pause(park_drawing);
#endif
        if (has_player()) {
            hooks.message_box = message_box;  // (without one a question stops the run, which nobody would answer)
            hooks.sends_text = true;
            hooks.open_page = open_page;
            if (const SDL_DisplayMode* mode = SDL_GetDesktopDisplayMode(SDL_GetDisplayForWindow(g->window->sdl())))
                g->desktop = {uint32_t(std::lround(float(mode->w) * mode->pixel_density)),
                              uint32_t(std::lround(float(mode->h) * mode->pixel_density))};
            win::set_desktop_size(g->desktop);
        }
    }
    platform::AudioOut::set_cushion(g->settings.sound_latency);  // (before the device opens)
    if (options.sound) win::use_sound_device(g->settings.sound_device.c_str());
    platform::speech::set_heard(options.sound && !options.hidden);
    g->hooks.heard = [] {
        std::vector<ui::GameHooks::Heard> all;
        for (const win::sounds::Caption& each : win::sounds::captions()) all.push_back({each.words, each.side, each.count});
        return all;
    };
    win::set_window_hooks(hooks);
    win::set_nap_length(nap_length);
    apply_settings();
    return true;
}

platform::Settings& shell_settings() { return g->settings; }
win::Size desktop_size() { return g->desktop; }
ui::GameHooks& game_hooks() {
    if (!g) rt::trap(0, "game_hooks before start_shell");
    return g->hooks;
}

void configure_presenter(gfx::Config& config) {
    config.gpu = g->options.gpu;
    config.card = g->settings.graphics_card;
    if (!g->window) return;
    platform::Window* const w = g->window.get();
    config.surface.instance_extensions = w->vulkan_instance_extensions();
    config.surface.loader = w->vulkan_loader();
    config.surface.create = [w](void* instance, std::string* error) { return w->create_surface(instance, error); };
    config.surface.size = [w](uint32_t* width, uint32_t* height) {
        if (w->minimized())
            *width = *height = 0;
        else
            w->pixel_size(width, height);
    };
}

void presenter_made(gfx::Presenter& presenter) {
    g->presenter = &presenter;
    kept_report::fact(kept_report::Fact::Card, "graphics: " + presenter.device_name());
    g_no_card.reset();
    apply_settings();
}


// What can only be decided by the player: whether to wait on. False: the game is to end.
static bool keeps_trying(const char* const what) {
    const SDL_MessageBoxButtonData buttons[] = {{SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "Close the game"},
                                                {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "Keep trying"}};
    const std::string title(game::kTitle), text = std::string(what) + "\n\nAnything since the game last saved is lost if you close it now.";
    const SDL_MessageBoxData box = {SDL_MESSAGEBOX_WARNING, g->window->sdl(), title.c_str(), text.c_str(), 2, buttons, nullptr};
    int pressed = 1;
    g->window->hold_pointer(false);
    g->asking = true;
    if (!questions::ask(box, &pressed)) pressed = 1;
    g->asking = false;
    return pressed != 0;
}

void presenter_lost(gfx::Presenter& presenter) {
    if (g->menu) g->menu->let_go();
    g->card_before = presenter.device_name();
    if (!g_no_card) g_no_card = std::make_unique<Pause>();
    if (presenter.lost_elsewhere()) return;
    const auto now = Steady::now();
    const bool again = g->card_lost_at != Steady::time_point{} && now - g->card_lost_at < 2min;
    g->card_lost_at = now;
    if (again && !g->options.hidden) g->ease.spare(g->ease.less() || g->picture_lines > 1), g->spared = true;
    if (!g->losses.goes_on(now) && has_player() &&
        !keeps_trying("The graphics card failed three times in two minutes. Close other programs that use it, and bring its driver up to date; a card that is too hot fails as well."))
        win::end_process(0);
}

bool wait_for_card(double seconds, const std::string& why) {
    if (!has_player()) return seconds < 60;
    // (The system takes a window for hung that doesn't look at its events for five seconds. They are kept for the game,
    // but for the one that closes it.)
    SDL_PumpEvents();
    if (quit_asked() || SDL_HasEvent(SDL_EVENT_QUIT) || SDL_HasEvent(SDL_EVENT_WINDOW_CLOSE_REQUESTED)) {
        log_out("qilin_run: closed while there was no graphics device (%s)\n", why.c_str());
        win::end_process(0);
    }
    static double asked = 0;
    if (seconds < asked) asked = 0;  // (another loss)
    if (seconds - asked < 60) return true;
    if (!keeps_trying("The graphics card hasn't come back for a minute. Its driver may still be installing, or another program has the whole screen."))
        win::end_process(0);
    asked = seconds;
    return true;
}

// A picture in the window, with the menu over it.
void show_picture(gfx::Presenter& p, const gfx::Frame& frame) {
    static uint64_t shown = 0;
    if (!g->window || g->quitting) {
        p.present(frame, !g->quitting);
        if (!p.lost()) take_shots();
        if (!shown++) start_done();
        return;
    }
    if (g->menu) g->menu->tick();
    p.present(frame);
    if (p.lost()) return;
    if (!shown++) {
        start_done();
        platform::phone::say(platform::phone::Say::Started);
    }
    if (g->hooks.shown) g->hooks.shown(p);
    take_shots();
    const auto now = Steady::now();
    ease_card(p, frame, g->last_shown == Steady::time_point{} ? 1e9 : std::chrono::duration<double, std::milli>(now - g->last_shown).count());
    if (g->menu && g->settings.performance_overlay && g->last_shown != Steady::time_point{}) {
        using Rate = platform::Settings::FrameRate;
        const Rate r = g->settings.frame_rate;
        const char* const target = r == Rate::Original  ? "the game's own"
                                   : r == Rate::Sixty   ? "60"
                                   : r == Rate::Display ? "the display's"
                                   : r == Rate::Limit   ? "your own"
                                   : r == Rate::Under   ? "just under the display's"
                                                        : "unlimited";
        std::vector<std::string> lines{
            strf("target: %s  (display %.0f Hz)", target, double(g->window->refresh_rate())),
            strf("the game draws %ux%u, vsync %s", frame.width, frame.height, g->settings.vsync ? "on" : "off")};
        // What was lowered and why, and what a player could do about a rate that is missed.
        if (g->resting) lines.push_back("30 at most: another window is in front");
        else if (const uint32_t most = g->spared_now.most)
            lines.push_back(g->window->cooling() ? most == 30 ? "30 at most: the device is too hot" : "60 at most: the device is too hot"
                            : most == 30 ? "30 at most: the battery is spared" : "60 at most: the battery is spared");
        else if (g->hooks.eased_processor) lines.push_back(strf("%.0f at most: the processor is too slow for more", double(g->hooks.eased_to)));
        else if (g->hooks.eased_rate) lines.push_back(strf("%.0f at most: the graphics card is too slow for more", double(g->hooks.eased_to)));
        if (g->hooks.spared_size) lines.push_back("a lower resolution: the battery is spared, or the device too hot");
        else if (g->hooks.eased_size) lines.push_back("a lower resolution: the graphics card is too slow for the window's");
        load_lines(lines);
        g->menu->frame_shown(std::chrono::duration<double, std::milli>(now - g->last_shown).count(), std::move(lines));
    }
    g->last_shown = now;
}

// The battery runs out: the player is told (a phone does that itself), and at the last what was sailed is saved.
void watch_battery() {
    static platform::BatteryWatch watch;
    using Word = platform::BatteryWatch::Word;
    const int percent = g->window->battery_percent();
    const Word word = watch.look(g->window->on_battery(), percent);
    if (word == Word::None) return;
    if (!kHandheld && g->menu) g->menu->banner("The battery is low: " + std::to_string(percent) + "%.", "power");
    if (word == Word::Last && g->hooks.save_now && g->hooks.unsaved && g->hooks.unsaved() >= 60) g->hooks.save_now();
}

// What the window and the menu need before a frame, and after it.
void before_frame(gfx::Presenter& p) {
    follow_window();
    if (has_player()) watch_battery();
    win::mixer::set_hushed(g->settings.access.read_quiets && platform::speech::speaking());
    for (std::string& note : platform::saves::take_notes())
        if (g->menu) g->menu->banner(std::move(note));
    if (g->menu && g->menu->let_go_of() && g->menu->take_up()) {
        if (p.lost_elsewhere()) g->menu->card_changed();
        else if (p.card_well()) g->menu->banner("The picture couldn't be shown for some seconds and was started again: the game goes on where it was.");
        else g->menu->card_back(p.device_name() != g->card_before);
        if (std::exchange(g->spared, false) && (g->hooks.eased_rate || g->hooks.eased_size))
            g->menu->banner("The graphics card failed twice in a short while: the picture is made easier for it for some time. Your settings stay as they are.");
    }
    g->picture_lines = p.resolution_scale_y();
}

void after_frame(gfx::Presenter& p) {
    g->input.keep_rumbling();
    // The menu, once the window has shown a frame (it draws with the window's images).
    if (!g->menu) {
        auto menu = std::make_unique<ui::Menu>(
            *g->window, p, g->settings, g->options.data, [](const platform::Settings&) {
                g->ease.restart(), g->processor.restart();  // (the player's choice is tried as it is)
                apply_settings();
            }, g->hooks,
            &g->input, &g->game, std::string(game::kTitle));
        if (menu->ok()) {
            g->menu = std::move(menu);
            if (!g->options.banner.empty()) g->menu->banner(std::move(g->options.banner));
            // (Each only stood in the log, and the game was slow, or its colours wrong, for no reason a player could see.)
            if (p.on_processor()) g->menu->banner("No graphics card draws the game, but the processor, slowly: install the newest driver from the card's maker (NVIDIA, AMD or Intel).");
            if (!p.card_refused().empty()) g->menu->banner("The graphics card chosen in the menu can't be used now: another one draws. The Display page says why.");
            if (p.hdr_only()) g->menu->banner("This screen takes only HDR colours, and the game's look wrong there: turn HDR off for it in the system's display settings.");
        }
    }
    look_at_sleep();
    if (g->window->minimized()) std::this_thread::sleep_for(30ms);
    if (g->menu) g->menu->look_for_photo();
    if (g->menu && g->menu->open()) menu_loop(p);
}

void show_frame(gfx::Presenter& p, const gfx::Frame& frame) {
    const bool seen = g->window && !g->quitting;
    if (g->turn_began != Steady::time_point{})
        g->turn_ms = std::chrono::duration<double, std::milli>(Steady::now() - g->turn_began).count();
    if (seen) before_frame(p);
    show_picture(p, frame);
    if (p.lost() && seen) return;
    if (seen) after_frame(p);
    if (seen && g->settings.low_latency && !clock::is_virtual()) p.stay_close();
    if (seen && g->settings.vsync && g->settings.low_latency && !clock::is_virtual() && g->seen_refresh > 0 &&
        g->early.fits(1000.0 / double(g->seen_refresh)))
        p.acquire_early();
    pace();
    g->turn_began = Steady::now();
}

void show_between(gfx::Presenter& p, const gfx::Frame& frame) { show_picture(p, frame); }

void step_over(gfx::Presenter& p) {
    if (!g->window || g->quitting) return;
    before_frame(p);
    after_frame(p);
}

void show_direct3d_cursor(std::shared_ptr<const CursorImage> image) { g->direct3d_cursor = std::move(image); }

void stop_shell() {
    if (!g || std::exchange(g->stopped, true)) return;
    if (g->menu && g->menu->open()) g->menu->close_and_save();
    // (From another of the game's threads it would wait for the window's own, which doesn't run.)
    if (g->window && sched::on_main_thread()) g->window->hide();
    g->input.stop_rumble();
}

}  // namespace qilin::host
