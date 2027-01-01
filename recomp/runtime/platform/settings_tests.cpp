// The settings file: what is written reads back the same, every key is
// there, and a line that can't be read is named and left at its default.
// No window, no game files.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <random>
#include <limits>
#include <string>
#include <vector>

#include <thread>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "file_store.hpp"
#include "path.hpp"
#include "quick_choice.hpp"
#include "screen_colours.hpp"
#include "settings.hpp"

using namespace qilin::platform;

namespace {

// The variable default_data_folder() starts from on this platform, set to
// a folder for the test and put back afterwards.
#if defined(_WIN32)
const wchar_t* const kDataVar = L"LOCALAPPDATA";
#elif defined(__APPLE__)
const char* const kDataVar = "HOME";  // + Library/Application Support
#else
const char* const kDataVar = "XDG_DATA_HOME";
#endif
struct DataVar {
    std::optional<std::filesystem::path::string_type> old;
    DataVar() {
#if defined(_WIN32)
        if (const wchar_t* v = _wgetenv(kDataVar)) old = v;
#else
        if (const char* v = std::getenv(kDataVar)) old = v;
#endif
    }
    static void set(const std::filesystem::path::value_type* v) {
#if defined(_WIN32)
        _wputenv_s(kDataVar, v ? v : L"");
#else
        if (v) setenv(kDataVar, v, 1);
        else unsetenv(kDataVar);
#endif
    }
    ~DataVar() { set(old ? old->c_str() : nullptr); }
};

int failures = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                          \
        }                                                                        \
    } while (0)

bool has(const std::string& text, const char* what) { return text.find(what) != std::string::npos; }

}  // namespace

// A screen's profile with its three colours, each as X, Y and Z.
std::vector<std::byte> profile_of(const std::array<std::array<double, 3>, 3>& colours) {
    std::vector<std::byte> p(128 + 4 + 3 * 12 + 3 * 20);
    const auto put = [&](size_t at, uint32_t v) {
        for (size_t k = 0; k < 4; ++k) p[at + k] = std::byte(v >> (24 - 8 * k));
    };
    put(16, 0x52474220), put(36, 0x61637370), put(128, 3);
    for (size_t k = 0; k < 3; ++k) {
        const size_t at = 168 + 20 * k;
        put(132 + 12 * k, std::array{0x7258595Au, 0x6758595Au, 0x6258595Au}[k]), put(136 + 12 * k, uint32_t(at)), put(140 + 12 * k, 20);
        put(at, 0x58595A20);
        for (size_t n = 0; n < 3; ++n) put(at + 8 + 4 * n, uint32_t(int32_t(std::lround(colours[k][n] * 65536))));
    }
    return p;
}

int main() {
    {  // Display P3 shows less of its own red for an ordinary one; an ordinary screen has nothing to change.
        const auto wide = profile_of({{{0.5151, 0.2412, -0.0011}, {0.2920, 0.6922, 0.0419}, {0.1571, 0.0666, 0.7841}}});
        const auto rows = screen_colours(wide);
        CHECK(rows.has_value());
        const std::array<float, 9> wanted{0.8225f, 0.1774f, 0, 0.0332f, 0.9669f, 0, 0.0171f, 0.0724f, 0.9108f};
        for (size_t k = 0; rows && k < 9; ++k) CHECK(std::fabs((*rows)[k] - wanted[k]) < 0.002f);
        for (size_t k = 0; rows && k < 3; ++k) CHECK(std::fabs((*rows)[3 * k] + (*rows)[3 * k + 1] + (*rows)[3 * k + 2] - 1) < 1e-5f);
        CHECK(!screen_colours(profile_of({{{0.4361, 0.2225, 0.0139}, {0.3851, 0.7169, 0.0971}, {0.1431, 0.0606, 0.7141}}})));
        for (const size_t part : {size_t(0), size_t(100), size_t(131), size_t(150), wide.size() - 1}) CHECK(!screen_colours(std::span(wide).first(part)));
    }
    {
        std::vector<std::string> warnings;
        Settings s = parse_settings("[ sound ]\nvolume = +20\nvolume = -4294967276\n[display]\naspect = 16 : 9\n", warnings);
        CHECK(s.volume == 20 && s.aspect_w == 16 && s.aspect_h == 9);
        CHECK(warnings.size() == 1 && warnings[0].ends_with("(ignored)"));
        std::string numeric = "[sound]\nvolume=25";
        numeric.push_back('\0');
        numeric += "trailing\n";
        warnings.clear();
        CHECK(parse_settings(numeric, warnings).volume == default_settings().volume && warnings.size() == 1);

        s.sound_device = "  USB #2 \"studio\" \\ path\nmodel\t";
        s.keys[kCtlA] = {",", "#", "Right Shift"};
        warnings.clear();
        Settings back = parse_settings(settings_text(s), warnings);
        CHECK(warnings.empty() && back.sound_device == s.sound_device && back.keys[kCtlA] == s.keys[kCtlA]);

        back = parse_settings("[controls]\na = f9, escape, F1, f11, Space, space, Z\nb = I\nb = \"incomplete\n", warnings);
        CHECK(back.keys[kCtlA] == std::vector<std::string>({"f9", "escape", "F1", "f11", "Space", "Z"}));  // (a control may press any)
        CHECK(back.keys[kCtlB] == std::vector<std::string>({"I"}));
        CHECK(warnings.size() == 1);  // the open quote

        // The controllers' buttons: each control its own by default (a file
        // from before they were saved reads so), any of them or none by hand,
        // and back to the defaults with the keys.
        CHECK(default_settings().pad == default_pad_map());
        warnings.clear();
        back = parse_settings("[controls]\na = Space\n", warnings);
        CHECK(warnings.empty() && back.pad == default_pad_map());
        s.pad[kCtlA] = kCtlRightTrigger;
        s.pad[kCtlRightTrigger] = kCtlA;
        s.pad[kCtlLeftThumb] = kControlCount;
        back = parse_settings(settings_text(s), warnings);
        CHECK(warnings.empty() && back.pad == s.pad);
        CHECK(has(settings_text(s), "pad_a = right_trigger") && has(settings_text(s), "pad_left_stick_click = none"));
        back = parse_settings("[controls]\npad_b = left_stick_up\npad_x = start\npad_y = nothing\npad_nothing = a\n", warnings);
        CHECK(back.pad[kCtlB] == kCtlLeftStickUp && back.pad[kCtlX] == kCtlStart && back.pad[kCtlY] == kCtlY && warnings.size() == 2);
        default_keys(back);
        CHECK(back.pad == default_pad_map());
        s.pad = default_pad_map();

        uint32_t x = 0, y = 0;
        s.resolution = 0;
        resolution_scale(s, std::numeric_limits<float>::quiet_NaN(), UINT32_MAX, &x, &y);
        CHECK(x == 4 && y == 4);
        resolution_scale(s, std::numeric_limits<float>::max(), 960, &x, &y);
        CHECK(x == 8 && y == 2);
    }

    // On and off as a hand-edited file may spell them: any case; anything
    // else is still named and left at its default.
    {
        std::vector<std::string> warnings;
        const Settings d = default_settings();
        Settings s = parse_settings("[display]\nfullscreen = True\nvsync = OFF\nsmooth = Yes\n[sound]\nmute_unfocused = nO\n", warnings);
        CHECK(warnings.empty() && s.fullscreen && !s.vsync && s.smooth && !s.mute_unfocused);
        s = parse_settings("[display]\nfullscreen = truee\nvsync = 2\n", warnings);
        CHECK(warnings.size() == 2 && s.fullscreen == d.fullscreen && s.vsync == d.vsync);
    }
    // Sections, names and words in any case too; key names keep theirs.
    {
        std::vector<std::string> warnings;
        const Settings s = parse_settings("[Display]\nScaling = Fit\nLook = CRT\nAntialiasing = FSR3\nFSR3_Mode = Quality\n"
                                          "Frame_Rate = Unlimited\nAspect = Auto\nResolution = AUTO\nHUD = Middle\n"
                                          "[CONTROLS]\nA = Space, K\nPad_B = Right_Trigger\n",
                                          warnings);
        CHECK(warnings.empty());
        CHECK(s.scaling == Settings::Scaling::Fit && s.look == Settings::Look::Crt && s.fsr3 == Settings::Fsr3::Quality);
        CHECK(s.frame_rate == Settings::FrameRate::Unlimited && s.aspect_w == 0 && s.resolution == 0 && s.hud == Settings::Hud::Middle);
        CHECK(s.keys[kCtlA] == std::vector<std::string>({"Space", "K"}) && s.pad[kCtlB] == kCtlRightTrigger);
    }


    // The defaults: written, read back, written again: the same text, no warnings.
    {
        const Settings d = default_settings();
        const std::string text = settings_text(d);
        std::vector<std::string> warnings;
        const Settings back = parse_settings(text, warnings);
        CHECK(warnings.empty());
        CHECK(settings_text(back) == text);
        for (const char* section : {"[display]", "[controls]", "[sound]", "[game]"}) CHECK(has(text, section));
        for (const char* key : {"fullscreen =", "scaling =", "smooth =", "fsr =", "sharpness =", "antialiasing =", "fsr3_mode =", "fsr3_frame_generation =", "performance_overlay =", "look =", "scanlines =", "mask =",
                                "vsync =", "frame_rate =", "low_latency =", "anisotropy =", "texture_packs =", "dump_textures =", "aspect =", "resolution =", "hud =", "rumble =",
                                "hud_placement =", "hud_inset_x =", "hud_inset_y =", "hud_size =", "open_view =", "beside_pages =", "volume =", "language =", "pointer_speed =",
                                "graphics_card =", "pause_asleep =", "texture_levels =", "texture_detail =", "texture_enlarging =", "corner_shade =", "glow =", "fine_colours =", "screen_colours =", "enlarged_films =",
                                "warmth =", "sepia =", "sharpening =", "colour_aid_strength =", "screenshot_large =", "screenshot_hud ="})
            CHECK(has(text, key));
        // Every control of the Xbox controller has a line, and the defaults give the keyboard the face buttons.
        for (uint32_t c = 0; c < kControlCount; ++c) CHECK(has(text, control_name(Control(c))));
        CHECK(!d.keys[kCtlA].empty() && !d.keys[kCtlStart].empty());
        CHECK(has(text, "Sid Meier's Pirates!"));
        CHECK(settings_file("folder").filename() == "pirates.ini");
    }
    // Everything changed from its default survives the round trip.
    {
        Settings s = default_settings();
        s.fullscreen = true;
        s.scaling = Settings::Scaling::Integer;
        s.smooth = true;
        s.fsr = true;
        s.sharpness = 35;
        s.smaa = true;
        s.look = Settings::Look::Crt;
        s.scanlines = 10;
        s.mask = 90;
        s.vsync = false;
        s.frame_rate = Settings::FrameRate::Unlimited;
        s.low_latency = false;
        s.performance_overlay = true;
        s.anisotropy = 16;
        s.texture_packs = false, s.dump_textures = true;
        s.texture_levels = true, s.texture_detail = 2, s.texture_enlarging = Settings::TextureEnlarging::All;
        s.fine_colours = s.screen_colours = true, s.films = Settings::Films::Cleaner;
        s.corner_shade = 1, s.glow = 30, s.warmth = -20, s.sepia = 15, s.sharpening = 60, s.colour_aid_strength = 40;
        s.screenshot_large = true, s.screenshot_hud = false;
        s.aspect_w = 21, s.aspect_h = 9;
        s.resolution = 3;
        s.hud = Settings::Hud::Middle;
        s.hud_placement = Settings::HudPlacement::Custom;
        s.hud_inset_x = 5;
        s.hud_inset_y = 25;
        s.hud_size = 70;
        s.open_view = 130;
        s.beside_pages = Settings::BesidePages::Blurred;
        s.pointer_speed = 250;
        s.rumble = false;
        s.keys[kCtlA] = {"Z", "Return"};
        s.keys[kCtlBlack].clear();
        s.volume = 5;
        s.sound_device = "USB interface";
        s.language = 4;
        std::vector<std::string> warnings;
        const Settings b = parse_settings(std::string("\xEF\xBB\xBF") + settings_text(s), warnings);  // read past an editor's byte-order mark
        CHECK(warnings.empty());
        CHECK(b.fullscreen && b.scaling == Settings::Scaling::Integer && b.smooth && b.fsr && b.sharpness == 35 && b.smaa);
        CHECK(b.look == Settings::Look::Crt && b.scanlines == 10 && b.mask == 90 && !b.vsync);
        CHECK(b.fsr3 == Settings::Fsr3::Off);
        // FSR 3 is the anti-aliasing, in its mode (either key first), and SMAA's off with it.
        const Settings f = parse_settings("[display]\nfsr3_mode = balanced\nantialiasing = fsr3\n", warnings);
        CHECK(warnings.empty() && f.fsr3 == Settings::Fsr3::Balanced && !f.smaa);
        CHECK(parse_settings(settings_text(f), warnings).fsr3 == Settings::Fsr3::Balanced);
        CHECK(parse_settings("[display]\nantialiasing = fsr3\n", warnings).fsr3 == Settings::Fsr3::Native);
        CHECK(parse_settings("[display]\nfsr3_frame_generation = on\n", warnings).fsr3_fg);
        CHECK(parse_settings("[display]\nfsr3_mode = performance\n", warnings).fsr3 == Settings::Fsr3::Off);
        CHECK(warnings.empty());
        CHECK(b.frame_rate == Settings::FrameRate::Unlimited && !b.low_latency && b.performance_overlay && b.anisotropy == 16);
        CHECK(!b.texture_packs && b.dump_textures);
        CHECK(b.texture_levels && b.texture_detail == 2 && b.texture_enlarging == Settings::TextureEnlarging::All);
        CHECK(b.fine_colours && b.screen_colours && b.films == Settings::Films::Cleaner);
        CHECK(b.corner_shade == 1 && b.glow == 30 && b.warmth == -20 && b.sepia == 15 && b.sharpening == 60 && b.colour_aid_strength == 40);
        CHECK(b.screenshot_large && !b.screenshot_hud);
        CHECK(b.aspect_w == 21 && b.aspect_h == 9 && b.resolution == 3 && b.hud == Settings::Hud::Middle);
        CHECK(b.hud_placement == Settings::HudPlacement::Custom && b.hud_inset_x == 5 && b.hud_inset_y == 25 && b.hud_size == 70 && b.open_view == 130 && b.beside_pages == Settings::BesidePages::Blurred);
        CHECK(b.pointer_speed == 250);
        CHECK(!b.rumble && b.keys[kCtlA] == std::vector<std::string>({"Z", "Return"}) && b.keys[kCtlBlack].empty());
        CHECK(b.volume == 5 && b.sound_device == "USB interface" && b.language == 4);
        {  // [play]: the game as it is, and each choice kept.
            CHECK(default_settings().play == Settings::Play{});
            Settings own = default_settings();
            own.play = {.sail_speed = 250, .battle_speed = 50, .duel_speed = 75, .land_speed = 400, .sneak_speed = 25, .slow_near_ships = true, .hurry_key = ";", .pause_key = "Pause",
                        .battle_level = 0, .duel_level = 1, .land_level = 2, .sneak_level = 3, .dance_level = 4,
                        .films = Settings::Play::Films::None, .autosave_ports = true, .autosave_minutes = 15, .autosave_quit = true, .status = true, .warn_food = 3, .tell_food = true, .warn_mood = true,
                        .message_time = 200, .sea_life = true, .dance_steps = true, .dance_words = true, .dance_early = true, .duel_hints = true,
                        .battle_mine = true, .battle_foe = true, .battle_odds = true, .battle_away = true, .fire_waits = true, .chase_speed = 250, .land_units = true, .land_target = true, .enemy_turn_speed = 250, .ask_withdraw = true, .sneak_line = true, .tell_ship = true, .wait_start = true, .rumble_cues = true, .dance_count = true,
                        .quick_scenes = true, .ask_load = true, .calm_questions = true, .large_text = true, .glad_crew = true, .escort_gold = true, .keep_career = true, .slow_near_course = true, .warn_damage = true, .warn_hands = true, .warn_undivided = 12, .tell_people = true,
                        .trade_hint = true, .trade_key = "Tab", .trade_tens = true, .hire_most = Settings::Play::Hire::Room, .ask_leave = true, .save_names = true, .know_all = true};
            std::vector<std::string> said;
            CHECK(parse_settings(settings_text(own), said).play == own.play && said.empty());
            CHECK(default_settings().pictures == Settings::Pictures{});
            own.pictures = {.jpeg = true, .quality = 75, .names = true, .clipboard = true, .moments = true, .photo_key = "P", .photo_size = 4, .photo_caption = true, .photo_thirds = true,
                            .film = true, .film_seconds = 40, .film_rate = 60, .film_lines = 1080, .film_sound = false, .film_key = "#", .record_key = "]", .tell_goals = true, .tell_records = true};
            CHECK(parse_settings(settings_text(own), said).pictures == own.pictures && said.empty());
            CHECK(parse_settings("[pictures]\nfilm_rate = 29\n", said).pictures.film_rate == 30 && said.size() == 1);
            said.clear();
            CHECK(parse_settings("[play]\nduel_level = 5\nfilms = some\nsailing_speed = 401\n", said).play == Settings::Play{} && said.size() == 3);
        }
        {  // The sound's further settings and [access]: as the game has it, and kept.
            Settings own = default_settings();
            CHECK(own.access == Settings::Access{} && !own.access.read_game && !own.access.captions && !own.access.dwell && own.films_volume == 100);
            own.music_even = own.swap_sides = true, own.sea_music = Settings::SeaMusic::Own, own.bass = -12, own.treble = 5;
            own.voices_volume = 0, own.around_volume = 200, own.signs_volume = 40, own.films_volume = 70, own.louder_key = "=", own.quieter_key = "-";
            Settings::Access& a = own.access;
            a.read_game = a.read_pointed = a.read_notices = a.captions = a.beat = a.tones = a.beacon = a.compass = a.dark_edge = a.corner_menu = true, a.read_quiets = false;
            a.read_speed = -3, a.read_volume = 60, a.again_key = "R", a.where_key = "#", a.find_key = ";", a.pointer = Settings::Access::Pointer::Pink;
            a.sign_size = 200, a.sign_time = 400, a.dwell = 800;
            std::vector<std::string> said;
            Settings read = parse_settings(settings_text(own), said);
            CHECK(said.empty() && read.access == own.access && settings_text(read) == settings_text(own));
            CHECK(read.music_even && read.swap_sides && read.sea_music == own.sea_music && read.bass == -12 && read.treble == 5 && read.voices_volume == 0 &&
                  read.around_volume == 200 && read.signs_volume == 40 && read.films_volume == 70 && read.louder_key == "=" && read.quieter_key == "-");
            default_all(read);
            CHECK(settings_text(read) == settings_text(default_settings()));
            CHECK(parse_settings("[access]\nrest_clicks = 200\npointer_colour = blue\nsign_size = 90\n[sound]\nsea_music = loud\nbass = 13\n", said).access == Settings::Access{} && said.size() == 5);
        }
        {  // The mute, the night mode and the buttons on the screen put elsewhere: off, and kept.
            const Settings usual = default_settings();
            CHECK(!usual.muted && usual.mute_key.empty() && usual.mute_button.empty() && !usual.night_mode && !usual.soft_music && !usual.music_goes_on && usual.touch_moved == TouchMoves{} && !usual.phone_rumble && !usual.touch_feel);
            Settings own = usual;
            own.muted = own.night_mode = own.soft_music = own.music_goes_on = own.phone_rumble = own.touch_feel = true, own.mute_key = ";", own.mute_button = "paddle1";
            own.touch_moved[size_t(TouchPart::Face)] = {-12, 40}, own.touch_moved[size_t(TouchPart::Pad)] = {0, -7};
            std::vector<std::string> said;
            const Settings read = parse_settings(settings_text(own), said);
            CHECK(said.empty() && read.muted && read.night_mode && read.soft_music && read.music_goes_on && read.phone_rumble && read.touch_feel && read.mute_key == ";" && read.mute_button == "paddle1");
            CHECK(read.touch_moved == own.touch_moved);
            for (const char* bad : {"face", "face 1", "face 1 2 3", "nose 1 2", "face 3000 0", "face a b"}) {
                said.clear();
                CHECK(parse_settings("[controls]\ntouch_moved = " + std::string(bad) + "\n", said).touch_moved == TouchMoves{} && said.size() == 1);
            }
        }
        {  // Several settings by one choice; what isn't theirs stays.
            Settings s1 = default_settings();
            s1.brightness = 80, s1.fsr3 = Settings::Fsr3::Quality, s1.fsr3_fg = true;
            for (const Quality q : {Quality::Light, Quality::Balanced, Quality::Best}) {
                choose_quality(s1, q);
                for (const Quality other : {Quality::Light, Quality::Balanced, Quality::Best}) CHECK(has_quality(s1, other) == (other == q));
            }
            CHECK(s1.brightness == 80 && s1.fsr3 == Settings::Fsr3::Off && !has_least_delay(s1));
            choose_least_delay(s1);
            CHECK(has_least_delay(s1) && has_quality(s1, Quality::Best) && s1.frame_rate == default_settings().frame_rate);
        }
        {
            Settings own = default_settings();
            own.brightness = 60, own.contrast = 70, own.gamma = 180, own.saturation = 0, own.colour_aid = Settings::ColourAid::Tritanopia;
            own.frame_rate = Settings::FrameRate::Limit, own.frame_rate_limit = 90, own.match_refresh = true, own.menu_size = 150, own.menu_language = 3;
            own.mono = true, own.balance = -40, own.sound_latency = 35, own.headphones = true, own.film_delay = 240;
            std::vector<std::string> notes;
            const Settings read = parse_settings(settings_text(own), notes);
            CHECK(notes.empty() && read.brightness == 60 && read.contrast == 70 && read.gamma == 180 && read.saturation == 0);
            CHECK(read.colour_aid == Settings::ColourAid::Tritanopia && read.frame_rate == Settings::FrameRate::Limit && read.frame_rate_limit == 90);
            CHECK(read.match_refresh && read.menu_size == 150 && read.menu_language == 3 && read.mono && read.balance == -40 && read.sound_latency == 35);
            CHECK(read.headphones && read.film_delay == 240);
            // Compared with the console's picture: its colours, but the aid a player needs stays.
            set_original_display(own, true);
            CHECK(own.brightness == 100 && own.saturation == 100 && own.colour_aid == Settings::ColourAid::Tritanopia);
            set_original_display(own, false);
            CHECK(own.brightness == 60 && own.saturation == 0);
            default_display(own), default_game(own);
            CHECK(own.menu_language == 3);  // (the menu's language stays: with it gone, a player might not find the way back)
            own.menu_language = 0;
            CHECK(settings_text(own) == settings_text(default_settings()));
            parse_settings("[sound]\nbalance = 101\nlatency = 5\n[display]\nframe_rate_limit = 9\n", notes);
            CHECK(notes.size() == 3);
        }
        CHECK(parse_settings("[game]\nlanguage = Spanish\n", warnings).language == 4 && warnings.empty());
        CHECK(parse_settings("[game]\nlanguage = klingon\n", warnings).language == 0 && warnings.size() == 1);
        CHECK(settings_text(b) == settings_text(s));
    }
    // The player's own sets: what was kept comes back, but for what belongs to the computer; a damaged one doesn't.
    {
        namespace fs = std::filesystem;
        const fs::path base = fs::temp_directory_path() / ("qilin-pirates-settings-sets-" + std::to_string(std::random_device{}()));
        Settings s = default_settings();
        s.overlay_corner = Settings::Corner::BottomRight, s.overlay_short = s.menu_contrast = s.spare_battery = s.rest_away = s.hold_pointer = true, s.battery_way = Settings::BatteryWay::Thirty, s.clock = Settings::Clock::BottomLeft, s.read_aloud = Settings::ReadAloud::Always;
        s.pointer_size = 3, s.screenshot_button = "paddle2", s.sound_device = "Television", s.graphics_card = "Old card", s.fullscreen = true;
        CHECK(!kept_set(base, 1, s) && keep_set(base, 1, s) && !kept_set(base, 2, s));
        Settings now = default_settings();
        now.sound_device = "Headset", now.menu_language = 2;
        const auto back = kept_set(base, 1, now);
        CHECK(back && back->sound_device == "Headset" && back->graphics_card.empty() && back->menu_language == 2 && back->fullscreen == now.fullscreen);
        now.overlay_corner = s.overlay_corner, now.overlay_short = now.menu_contrast = now.spare_battery = now.rest_away = now.hold_pointer = true, now.battery_way = Settings::BatteryWay::Thirty, now.clock = Settings::Clock::BottomLeft, now.read_aloud = Settings::ReadAloud::Always;
        now.pointer_size = 3, now.screenshot_button = "paddle2";
        CHECK(back && settings_text(*back) == settings_text(now));
        default_all(now);
        now.menu_language = 0;
        CHECK(settings_text(now) == settings_text(default_settings()));
        std::ofstream(set_file(base, 1), std::ios::binary | std::ios::trunc) << std::string(200, '\0');
        CHECK(!kept_set(base, 1, now));
        std::error_code ec;
        fs::remove_all(base, ec);
    }
    // Lines that can't be read: each named, each left at its default, the rest still read.
    {
        std::vector<std::string> warnings;
        const Settings d = default_settings();
        const Settings s = parse_settings("[display]\nvsync = maybe\nanisotropy = 99\nnonsense\nsharpness = 50\n"
                                          "[sound]\nvolume = 201\nbalance = 400\n[game]\nlanguage = 9\n[nowhere]\nkey = 1\n",
                                          warnings);
        CHECK(warnings.size() == 7);
        CHECK(s.vsync == d.vsync && s.anisotropy == d.anisotropy && s.volume == d.volume && s.balance == d.balance && s.language == d.language);
        CHECK(s.sharpness == 50);
        for (const std::string& w : warnings) CHECK(w.starts_with("line "));
    }
    // The picture's shape and the render resolution.
    {
        std::vector<std::string> warnings;
        const Settings s = parse_settings("[display]\nhud_placement = unknown\nhud_inset_x = 26\nhud_inset_y = -1\n", warnings);
        CHECK(warnings.size() == 3);
        CHECK(s.hud_placement == Settings::HudPlacement::Original && s.hud_inset_x == 0 && s.hud_inset_y == 0);
    }

    // The picture's shape and the render resolution.
    {
        Settings s = default_settings();
        {
            // Shapes outside 4:3 to 4:1 are named and left at the default.
            std::vector<std::string> aspect_warnings;
            const Settings narrow = parse_settings("[display]\naspect = 1:3\n", aspect_warnings);
            const Settings wide = parse_settings("[display]\naspect = 7:1\n", aspect_warnings);
            CHECK(aspect_warnings.size() == 2 && narrow.aspect_w == default_settings().aspect_w && wide.aspect_h == default_settings().aspect_h);
            const Settings edge = parse_settings("[display]\naspect = 4:1\n", aspect_warnings);
            const Settings original = parse_settings("[display]\naspect = 4:3\n", aspect_warnings);
            CHECK(aspect_warnings.size() == 2 && edge.aspect_w == 4 && edge.aspect_h == 1 && original.aspect_h == 3);
        }
        CHECK(aspect_ratio(s, 2.0f) == 2.0f);  // auto: the screen's own
        s.aspect_w = 4, s.aspect_h = 3;
        CHECK(aspect_ratio(s, 2.0f) > 1.33f && aspect_ratio(s, 2.0f) < 1.34f);
        uint32_t x = 0, y = 0;
        s.resolution = 2;
        resolution_scale(s, 4.0f / 3.0f, 1440, &x, &y);
        CHECK(x == 2 && y == 2);
        s.resolution = 0;  // auto: the nearest whole multiple of 480 lines to what is shown
        resolution_scale(s, 4.0f / 3.0f, 1440, &x, &y);
        CHECK(y == 3 && x >= 3);
    }
    // The keys the program keeps for itself can't be given to the game.
    CHECK(key_reserved("Escape") && key_reserved("F1") && key_reserved("F3") && key_reserved("F9") && key_reserved("F11") &&
          !key_reserved("Space"));
    // A file saved as UTF-16 (Notepad's "Unicode", either byte order, with
    // its byte-order mark) reads as the same text in UTF-8, characters
    // outside the basic plane too; and lines ended by a lone CR (an old Mac
    // editor's) are lines.
    {
        const std::u16string text = u"[sound]\r\nvolume = 33\r\ndevice = Kopfh\u00f6rer \U0001F3A7\r\n[display]\r\nvsync = off\r\n";
        for (const bool big : {false, true}) {
            std::string bytes = big ? "\xfe\xff" : "\xff\xfe";
            for (const char16_t unit : text) {
                const char high = char(unit >> 8), low = char(unit & 0xFF);
                bytes.push_back(big ? high : low);
                bytes.push_back(big ? low : high);
            }
            std::vector<std::string> warnings;
            const Settings s = parse_settings(bytes, warnings);
            CHECK(warnings.empty() && s.volume == 33 && !s.vsync);
            CHECK(s.sound_device == "Kopfh\xc3\xb6rer \xf0\x9f\x8e\xa7");
        }
        std::vector<std::string> warnings;
        const Settings mac = parse_settings("[sound]\rvolume = 44\r[display]\rvsync = off\r", warnings);
        CHECK(warnings.empty() && mac.volume == 44 && !mac.vsync);
    }
    // Comments in either INI convention, '#' after a value or ';' starting a
    // line, are skipped, not warned about.
    {
        std::vector<std::string> warnings;
        const Settings s = parse_settings("; written by hand\n[sound]\n; volume = 3\nvolume = 7 # quieter\n[controls]\na = ;, Z\n", warnings);
        CHECK(warnings.empty() && s.volume == 7 && s.keys[kCtlA] == std::vector<std::string>({";", "Z"}));
    }
    // And a ';' comment after a section or a value, but not in a key's or a
    // device's name; the lines after such a section are read in it.
    {
        std::vector<std::string> warnings;
        const Settings s = parse_settings("[display] ; the picture\nvsync = off ; tears\naspect = 16:9\t; wide\n[sound];\n"
                                          "[controls]\npad_a = b ; swapped\na = Z, ;\n[sound]\nvolume = 7 ;\ndevice = Desk ; left\n",
                                          warnings);
        CHECK(warnings.empty() && !s.vsync && s.aspect_w == 16 && s.volume == 7);
        CHECK(s.pad[kCtlA] == kCtlB && s.keys[kCtlA] == std::vector<std::string>({"Z", ";"}) && s.sound_device == "Desk ; left");
    }
    // Texture filtering has only the levels the file names.
    {
        std::vector<std::string> warnings;
        CHECK(parse_settings("[display]\nanisotropy = 3\n", warnings).anisotropy == 1);
        CHECK(warnings.size() == 1 && has(warnings[0], "1, 2, 4, 8 or 16 expected"));
        warnings.clear();
        for (const uint32_t level : {1u, 2u, 4u, 8u, 16u})
            CHECK(parse_settings("[display]\nanisotropy = " + std::to_string(level) + "\n", warnings).anisotropy == level);
        CHECK(warnings.empty());
    }
    // Each page back to its defaults, the other pages' settings left alone.
    {
        Settings changed = default_settings();
        changed.fullscreen = true;
        changed.scaling = Settings::Scaling::Integer, changed.smooth = changed.fsr = changed.fsr3_fg = true, changed.sharpness = 5;
        changed.fsr3 = Settings::Fsr3::Quality, changed.look = Settings::Look::Crt, changed.scanlines = changed.mask = 1;
        changed.vsync = changed.low_latency = changed.texture_packs = false, changed.performance_overlay = changed.dump_textures = true;
        changed.frame_rate = Settings::FrameRate::Unlimited, changed.anisotropy = 8, changed.aspect_w = 16, changed.aspect_h = 9;
        changed.texture_levels = changed.screenshot_large = true, changed.texture_detail = 1, changed.texture_enlarging = Settings::TextureEnlarging::Flat;
        changed.fine_colours = changed.screen_colours = true, changed.films = Settings::Films::Finer;
        changed.corner_shade = 2, changed.glow = changed.sepia = changed.sharpening = changed.colour_aid_strength = 9, changed.warmth = 5, changed.screenshot_hud = false;
        changed.resolution = 2, changed.hud = Settings::Hud::Middle, changed.hud_placement = Settings::HudPlacement::Custom;
        changed.hud_inset_x = changed.hud_inset_y = 3;
        changed.volume = 1;
        changed.mute_unfocused = true, changed.sound_device = "Desk", changed.language = 3;
        changed.rumble = false, changed.rumble_strength = 5, changed.stick_deadzone = 20, changed.stick_sensitivity = 70, changed.pointer_speed = 50;
        changed.name_keyboard = Settings::NameKeyboard::Always;
        changed.touch = Settings::Touch::Always, changed.touch_size = 70, changed.touch_opacity = 20, changed.touch_left_handed = true;
        changed.auto_pause = true, changed.keys[kCtlA] = {"Z"}, changed.pad[kCtlA] = kCtlB;
        changed.pause_asleep = false;
        // When full screen takes a refresh of its own.
        {
            Settings even = default_settings();
            CHECK(!even.even_refresh());
            even.match_refresh = even.vsync = true, even.frame_rate = Settings::FrameRate::Original;
            CHECK(even.even_refresh());
            even.frame_rate = Settings::FrameRate::Display;
            CHECK(!even.even_refresh());
            even.frame_rate = Settings::FrameRate::Sixty, even.vsync = false;
            CHECK(!even.even_refresh());
            std::vector<std::string> said;
            (void)parse_settings("[sound]\nchannels = 6\n", said);  // (of a file from before)
            CHECK(said.empty());
        }
        // The ones that aren't at their defaults, for a report: no device's name.
        {
            Settings few = default_settings();
            CHECK(changed_settings(few).empty());
            few.volume = 40, few.sound_device = "Somebody's headset", few.graphics_card = "GPU; the \"second\"", few.pad[kCtlA] = kExtraPaddle2;
            const std::vector<std::string> lines = changed_settings(few);
            CHECK(lines.size() == 3 && std::ranges::find(lines, "volume = 40") != lines.end());
            CHECK(std::ranges::none_of(lines, [](const std::string& l) { return l.contains("headset"); }));
            std::vector<std::string> none;
            const Settings read = parse_settings(settings_text(few), none);
            CHECK(none.empty() && read.graphics_card == few.graphics_card && read.pad[kCtlA] == kExtraPaddle2 && read.pause_asleep);
            CHECK(!parse_settings("[controls]\npause_asleep = off\n", none).pause_asleep && none.empty());
        }
        Settings s = changed;
        default_display(s);
        CHECK(s.fullscreen && s.volume == 1 && !s.rumble && s.keys[kCtlA] == changed.keys[kCtlA]);
        default_game(s);
        CHECK(!s.rumble && s.pad[kCtlA] == kCtlB);
        default_controls(s);
        s.fullscreen = false;
        CHECK(settings_text(s) == settings_text(default_settings()));  // nothing any page has is missed
        s = changed;
        set_original_display(s, true);
        default_display(s);  // out of the comparison, which would bring the old settings back
        CHECK(!s.enhanced_display && s.anisotropy == 1 && s.aspect_w == 0);
    }
    // A warning says what was wrong, so a hand edit can be put right: the
    // values a setting takes, a name no section has, a section no file has,
    // a setting before any section.
    {
        std::vector<std::string> warnings;
        (void)parse_settings("volume = 3\n[sound]\nvolume = 250\nbalance = 400\n[display]\nvsink = on\nvsync = maybe\n[audio]\nvolume = 5\n",
                             warnings);
        CHECK(warnings.size() == 6);
        if (warnings.size() == 6) {
            CHECK(has(warnings[0], "line 1: ") && has(warnings[0], "before any [section]"));
            CHECK(has(warnings[1], "line 3: ") && has(warnings[1], "0-200 expected"));
            CHECK(has(warnings[2], "-100 to 100 expected"));
            CHECK(has(warnings[3], "\"vsink\" isn't a setting in [display]"));
            CHECK(has(warnings[4], "on or off expected"));
            CHECK(has(warnings[5], "[audio] isn't a section"));
        }
        for (const std::string& w : warnings) CHECK(w.ends_with("(ignored)"));
    }
    // Lines this version doesn't know (a newer version's setting, a section of
    // its own) are written back as they were, each in its section, so a save
    // here doesn't drop them; a known setting's value that can't be read
    // isn't (the setting's value in effect is written in its place).
    {
        std::vector<std::string> warnings;
        const Settings s = parse_settings("[display]\nvsync = off\nfuture_mode = Bright # a comment\n[controls]\nturbo = on\n"
                                          "pad_turbo = a\n[Network]\nPort = 1234\n[sound]\nvolume = loud\n",
                                          warnings);
        CHECK(warnings.size() == 5 && !s.vsync);
        const std::string text = settings_text(s);
        CHECK(has(text, "\nfuture_mode = Bright\n") && has(text, "\nturbo = on\n") && has(text, "\npad_turbo = a\n"));
        CHECK(has(text, "\n[network]\nPort = 1234\n") && !has(text, "\nvolume = loud\n"));
        CHECK(text.find("future_mode") < text.find("[controls]") && text.find("turbo = on") > text.find("[controls]"));
        CHECK(text.find("turbo = on") < text.find("[sound]") && text.find("pad_turbo = a") < text.find("[sound]"));
        // Read again and written again: the same text, nothing doubled.
        warnings.clear();
        const Settings again = parse_settings(text, warnings);
        CHECK(warnings.size() == 4 && settings_text(again) == text);
        // The defaults keep nothing extra.
        CHECK(default_settings().unknown.empty());
    }
    // A settings file that is a link to a copy elsewhere (a synced folder):
    // saved through the link, which stays a link. (Where links can't be made
    // without rights, as on Windows outside developer mode, not checked.)
    {
        namespace fs = std::filesystem;
        const fs::path base = fs::temp_directory_path() / ("qilin-pirates-settings-link-" + std::to_string(std::random_device{}()));
        std::error_code ec;
        fs::remove_all(base, ec);
        fs::create_directories(base / "synced", ec);
        fs::create_directories(base / "data", ec);
        const fs::path copy = base / "synced" / "pirates.ini";
        Settings s = default_settings();
        CHECK(atomic_write(copy, settings_text(s)));
        fs::create_symlink(copy, settings_file(base / "data"), ec);
        if (!ec) {
            s.volume = 12;
            CHECK(save_settings(base / "data", s));
            CHECK(fs::is_symlink(fs::symlink_status(settings_file(base / "data"))));
            std::string text;
            CHECK(read_file(copy, text));
            std::vector<std::string> warnings;
            CHECK(parse_settings(text, warnings).volume == 12 && load_settings(base / "data").volume == 12);
        }
        fs::remove_all(base, ec);
    }

    // A settings file that's there but can't be read (here a folder in its
    // place; for a player, a cloud copy not downloaded): the defaults, which
    // are never saved over it, by the menu or anything else.
    {
        namespace fs = std::filesystem;
        const fs::path base = fs::temp_directory_path() / ("qilin-pirates-settings-unread-" + std::to_string(std::random_device{}()));
        std::error_code ec;
        const fs::path fresh = base / "fresh";
        const Settings first = load_settings(fresh);
        CHECK(first.first_start && first.volume == default_settings().volume && fs::is_regular_file(settings_file(fresh), ec));
        const Settings next = load_settings(fresh);
        CHECK(!next.first_start && !next.unread);
        // Made by a frontend before the game ever ran: its settings, and still the first start, once.
        const fs::path offered = base / "offered";
        fs::create_directories(offered, ec);
        for (const char* few : {"[display]\nfullscreen = on\n[sound]\nvolume = 40\n", "[display]\r\nfullscreen=on\r\n\r\n[sound]\r\nvolume=40\r\n"}) {
            CHECK(atomic_write(settings_file(offered), few));
            const Settings asked = load_settings(offered);
            CHECK(asked.first_start && asked.fullscreen && asked.volume == 40);
            const Settings after = load_settings(offered);
            CHECK(!after.first_start && after.fullscreen && after.volume == 40);
        }
        const fs::path blocked = base / "blocked";
        fs::create_directories(settings_file(blocked), ec);
        Settings unread = load_settings(blocked);
        CHECK(!unread.first_start && unread.unread && unread.volume == default_settings().volume);
        unread.volume = 9;
        CHECK(!save_settings(blocked, unread) && fs::is_directory(settings_file(blocked)));
        Settings kept = load_settings(fresh);
        kept.unread = true;  // (as if this one, readable now, hadn't been at the start)
        kept.volume = 9;
        CHECK(!save_settings(fresh, kept) && load_settings(fresh).volume == default_settings().volume);
#if defined(_WIN32)
        // Held by another program as the game starts (a sync client, a backup) and let go a moment later: waited for,
        // or the player's settings were left out, and no change saved, for the whole run.
        Settings mine = load_settings(fresh);
        mine.volume = 31;
        CHECK(save_settings(fresh, mine));
        const HANDLE held = CreateFileW(settings_file(fresh).c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        CHECK(held != INVALID_HANDLE_VALUE);
        std::string now;
        CHECK(!read_file(settings_file(fresh), now));
        std::thread other([held] {
            std::this_thread::sleep_for(std::chrono::milliseconds(120));
            CloseHandle(held);
        });
        const Settings waited = load_settings(fresh);
        other.join();
        CHECK(!waited.unread && waited.volume == 31);
#endif
        fs::remove_all(base, ec);
    }

    // A data folder outside the code page (on Windows, a Japanese or accented
    // user name in LOCALAPPDATA): the folder is the one named, the settings
    // are saved there and read back, and a log written there reads back.
    {
        namespace fs = std::filesystem;
        const fs::path base = (fs::temp_directory_path() / fs::path(u8"qilin-テスト-éè")).concat("-" + std::to_string(std::random_device{}()));
        std::error_code ec;
        fs::remove_all(base, ec);
        {
            const DataVar keep;
            DataVar::set(base.c_str());
            const fs::path folder = default_data_folder();
            CHECK(qilin::utf8_path(folder).starts_with(qilin::utf8_path(base)));
            CHECK(folder.filename() == "pirates");
            Settings s = default_settings();
            s.volume = 5;
            s.sharpness = 35;
            s.hud_placement = Settings::HudPlacement::Custom;
            s.hud_inset_x = 7;
            s.hud_inset_y = 9;
            fs::create_directories(folder, ec);
        const auto entry = settings_file(folder);
        const auto first_contents = settings_text(s);
        Settings other = s;
        other.volume = 8;
        const auto second_contents = settings_text(other);
        bool first = false, second = false;
        std::thread first_writer([&] { first = atomic_create(entry, first_contents); });
        std::thread second_writer([&] { second = atomic_create(entry, second_contents); });
        first_writer.join();
        second_writer.join();
        CHECK(first != second);
        CHECK(load_settings(folder).volume == (first ? s.volume : other.volume));
        CHECK(!atomic_create(entry, "[sound]\nvolume = 99\n"));
        CHECK(fs::directory_iterator(folder) != fs::directory_iterator());
        // (One file and the last good start's copy, pirates.ini.last: no temporary left.)
        CHECK(std::ranges::count_if(fs::directory_iterator(folder), fs::directory_iterator(), [](const fs::directory_entry& e) {
                  return e.path().filename() != "pirates.ini.last";
              }) == 1);
        const auto missing_target = folder / "missing_target";
        const auto linked_folder = folder / "linked";
        fs::create_directories(linked_folder, ec);
        fs::create_symlink(missing_target, settings_file(linked_folder), ec);
        if (!ec) {
            CHECK(load_settings(linked_folder).volume == default_settings().volume);
            CHECK(fs::is_symlink(fs::symlink_status(settings_file(linked_folder))));
            CHECK(!fs::exists(missing_target));
        }
        CHECK(save_settings(folder, s));
            CHECK(fs::is_regular_file(settings_file(folder), ec));
            CHECK(!fs::exists(fs::path(settings_file(folder)).concat(".new"), ec));
            const Settings b = load_settings(folder);
            CHECK(b.volume == 5 && b.sharpness == 35);
            CHECK(b.hud_placement == Settings::HudPlacement::Custom && b.hud_inset_x == 7 && b.hud_inset_y == 9);
            if (std::FILE* f = qilin::open_file(folder / "run.log", "wb")) {
                CHECK(std::fputs("a log line\n", f) >= 0);
                std::fclose(f);
            } else {
                CHECK(!"the log opens");
            }
            std::string line;
            std::getline(std::ifstream(folder / "run.log", std::ios::binary), line);
            CHECK(line == "a log line");
        }
        CHECK(fs::exists(base, ec));
        fs::remove_all(base, ec);
    }

    // A settings file a power cut left as zeros (or empty): the last good
    // start's settings, the damaged file kept aside; a save with nothing
    // changed writes nothing; a file edited by hand while the game ran is
    // kept as .edited before the menu's save replaces it.
    {
        namespace fs = std::filesystem;
        const fs::path base = fs::temp_directory_path() / ("qilin-pirates-settings-damaged-" + std::to_string(std::random_device{}()));
        std::error_code ec;
        fs::remove_all(base, ec);
        Settings s = load_settings(base);
        s.volume = 33;
        CHECK(save_settings(base, s));
        CHECK(load_settings(base).volume == 33);  // (the good start: kept as pirates.ini.last)
        fs::path last = settings_file(base);
        last += ".last";
        CHECK(fs::is_regular_file(last, ec));
        CHECK(atomic_write(settings_file(base), std::string(4096, '\0')));
        const Settings restored = load_settings(base);
        CHECK(restored.volume == 33 && !restored.dropped_lines);
        fs::path damaged = settings_file(base);
        damaged += ".damaged";
        CHECK(fs::is_regular_file(damaged, ec));
        // A second one is kept beside the first, the same one once more not again.
        for (int twice = 0; twice < 2; ++twice) {
            CHECK(atomic_write(settings_file(base), std::string("[sound]\n\0", 9)) && load_settings(base).volume == 33);
            std::string first_kept, second_kept;
            CHECK(read_file(damaged, first_kept) && first_kept == std::string(4096, '\0'));
            CHECK(read_file(fs::path(damaged) += ".1", second_kept) && second_kept.size() == 9);
            CHECK(!fs::exists(fs::path(damaged) += ".2"));
        }
        // Unchanged: the file isn't written again (its time stays).
        const auto before = fs::last_write_time(settings_file(base), ec);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK(save_settings(base, restored) && fs::last_write_time(settings_file(base), ec) == before);
        // Edited by hand meanwhile: kept beside it.
        CHECK(atomic_write(settings_file(base), "[sound]\nvolume = 7\n"));
        Settings mine = restored;
        mine.volume = 44;
        CHECK(save_settings(base, mine));
        fs::path edited = settings_file(base);
        edited += ".edited";
        std::string kept;
        CHECK(read_file(edited, kept) && kept == "[sound]\nvolume = 7\n");
        CHECK(load_settings(base).volume == 44);
        fs::remove_all(base, ec);
    }

    // Sound and controls: muting without the focus, the rumble's strength and
    // the sticks' dead zone, kept by the file; out of range named and left at the default.
    {
        Settings t = default_settings();
        CHECK(!t.mute_unfocused && t.rumble_strength == 100 && t.stick_deadzone == 0);
        t.mute_unfocused = true, t.rumble_strength = 35, t.stick_deadzone = 12;
        std::vector<std::string> notes;
        const Settings back = parse_settings(settings_text(t), notes);
        CHECK(notes.empty() && back.mute_unfocused && back.rumble_strength == 35 && back.stick_deadzone == 12);
        const Settings bad = parse_settings("[controls]\nrumble_strength = 101\nstick_deadzone = 51\n[sound]\nmute_unfocused = maybe\n", notes);
        CHECK(notes.size() == 3 && !bad.mute_unfocused && bad.rumble_strength == 100 && bad.stick_deadzone == 0);
        // The sticks' sensitivity and the pointer's speed.
        CHECK(t.stick_sensitivity == 100 && t.pointer_speed == 100 && !t.auto_pause);
        t.stick_sensitivity = 150, t.pointer_speed = 30, t.auto_pause = true;
        notes.clear();
        const Settings kept = parse_settings(settings_text(t), notes);
        CHECK(notes.empty() && kept.stick_sensitivity == 150 && kept.pointer_speed == 30 && kept.auto_pause);
        const Settings out = parse_settings("[controls]\nstick_sensitivity = 49\npointer_speed = 401\n", notes);
        CHECK(notes.size() == 2 && out.stick_sensitivity == 100 && out.pointer_speed == 100);
        // The controls on the screen: by themselves on phones alone unless asked for.
        CHECK(t.touch == Settings::Touch::Auto && t.touch_size == 100 && t.touch_opacity == 60 && !t.touch_left_handed);
        for (const Settings::Touch touch : {Settings::Touch::Always, Settings::Touch::Off, Settings::Touch::Auto}) {
            t.touch = touch, t.touch_size = 135, t.touch_opacity = 25, t.touch_left_handed = true;
            notes.clear();
            const Settings read = parse_settings(settings_text(t), notes);
            CHECK(notes.empty() && read.touch == touch && read.touch_size == 135 && read.touch_opacity == 25 && read.touch_left_handed);
        }
        for (const Settings::NameKeyboard keyboard : {Settings::NameKeyboard::Always, Settings::NameKeyboard::Never, Settings::NameKeyboard::Auto}) {
            t.name_keyboard = keyboard;
            notes.clear();
            CHECK(parse_settings(settings_text(t), notes).name_keyboard == keyboard && notes.empty());
        }
        CHECK(parse_settings("[controls]\nname_keyboard = sometimes\n", notes).name_keyboard == Settings::NameKeyboard::Auto && notes.size() == 1);
        notes.clear();
        t.own_keys = {{"sail_left", {"A", "Mouse button 4"}}, {"menu_ok", {","}}};
        t.extra_keys[1] = {"Tab", "Keypad 5"}, t.gyro = Settings::Gyro::Screens, t.key_help = Settings::KeyHelp::Start, t.key_bounce = 80, t.trigger_point = 20;
        const Settings keys = parse_settings(settings_text(t), notes);
        CHECK(notes.empty() && keys.own_keys == t.own_keys && keys.extra_keys[1] == t.extra_keys[1] && keys.gyro == t.gyro && keys.key_help == t.key_help &&
              keys.key_bounce == 80 && keys.trigger_point == 20);
        CHECK(parse_settings("[keyboard]\nsail_sideways = A\n", notes).own_keys.empty() && notes.size() == 1);
        notes.clear();
        const Settings odd = parse_settings("[controls]\ntouch_controls = Always\ntouch_size = 40\ntouch_opacity = 0\n", notes);
        CHECK(notes.size() == 2 && odd.touch == Settings::Touch::Always && odd.touch_size == 100 && odd.touch_opacity == 60);
    }
    if (failures) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("all settings tests passed\n");
    return 0;
}
