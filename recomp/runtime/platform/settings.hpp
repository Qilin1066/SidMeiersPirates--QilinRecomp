// The settings file: pirates.ini in the data folder, as the sister
// projects keep theirs (pirates.ini in SimsponsRoadRage--QilinRecomp, whose
// file this is but for what was the Xbox's): [display], [controls], [sound]
// and [game] sections, written with every key and comments the first time the
// game runs. The settings menu (F1 in the game)
// changes them and saves them back; the file can be edited by hand too. A
// line that can't be read is named in the log and left at its default.
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace qilin::platform {
// A text file of the player's as UTF-8: Notepad's "Unicode" (UTF-16, either order) converted, a UTF-8 mark dropped, every line ended by \n.
std::string normalized_text(const std::string& text);

// A controller's controls, in the menu's order (the Xbox's names for them: Black and White are the shoulder
// buttons, right and left). Each presses keys or the mouse in the game (game_input.hpp).
enum Control : uint32_t {
    kCtlA, kCtlB, kCtlX, kCtlY, kCtlBlack, kCtlWhite, kCtlLeftTrigger, kCtlRightTrigger,
    kCtlStart, kCtlBack, kCtlUp, kCtlDown, kCtlLeft, kCtlRight,
    kCtlLeftStickUp, kCtlLeftStickDown, kCtlLeftStickLeft, kCtlLeftStickRight,
    kCtlRightStickUp, kCtlRightStickDown, kCtlRightStickLeft, kCtlRightStickRight,
    kCtlLeftThumb, kCtlRightThumb, kControlCount
};
const char* control_name(Control c);   // as the file names it: "left_stick_up"
const char* control_label(Control c);  // as the menu shows it: "Left stick up"
// A controller's own buttons that the Xbox's hasn't (paddles, a touchpad's
// click, the share or microphone button): no control has them by default, and
// each can be given to one.
inline constexpr Control kExtraPaddle1 = Control(kControlCount + 1), kExtraPaddle2 = Control(kControlCount + 2), kExtraPaddle3 = Control(kControlCount + 3),
                         kExtraPaddle4 = Control(kControlCount + 4), kExtraTouchpad = Control(kControlCount + 5), kExtraMisc = Control(kControlCount + 6);
inline constexpr uint32_t kPadInputCount = kControlCount + 7;
const char* pad_input_name(Control input);   // as the file names it: "right_shoulder", "paddle1", "none"
const char* pad_input_label(Control input);  // as the menu does
// Which of a controller's own controls (in the Xbox layout, so the same
// names) presses each control: kControlCount for none. The default is each
// control's own; the settings menu and the file's pad_ lines change it.
using PadMap = std::array<Control, kControlCount>;
constexpr PadMap default_pad_map() {
    PadMap m{};
    for (uint32_t c = 0; c < kControlCount; ++c) m[c] = Control(c);
    return m;
}
// Keys the program takes before the game sees them: F1 (the menu), F3 (the
// frame times), F9 (a capture), F11 (full screen), F12 (a screenshot); and Escape, which the game
// and the menu both need. None of them can be the mute's key. A controller's
// control may press any of them: that goes to the game alone.
bool key_reserved(const std::string& sdl_key_name);

// menu_language's names in the settings file (ui/menu_text.hpp's languages).
inline constexpr const char* kMenuLanguages[] = {"english", "german", "french", "spanish", "italian"};

// Where the player has put the parts of the controller drawn on the screen
// (touch_controls.hpp), from their usual places: further in from their side of
// the screen and further up, in its units at 100% (160 to an inch).
struct TouchMove {
    int16_t in = 0, up = 0;
    bool operator==(const TouchMove&) const = default;
};
enum class TouchPart : uint8_t { Face, LeftTrigger, RightTrigger, White, Black, Pad, Count };
inline constexpr std::size_t kTouchParts = std::size_t(TouchPart::Count);
using TouchMoves = std::array<TouchMove, kTouchParts>;

struct Settings {
    std::shared_ptr<const Settings> enhanced_display;  // set only during Original comparison
    bool first_start = false;          // this run created pirates.ini, or filled in a frontend's few lines
    // [display]
    bool fullscreen = false;           // borderless, at the desktop's mode (F11 or Alt+Enter switch it)
    enum class Scaling : uint8_t { Integer, Fit, Stretch } scaling = Scaling::Fit;
    bool smooth = false;               // bilinear; off: sharp pixels
    bool fsr = false;                  // AMD FSR 1 where the picture is shown larger than it's drawn
    uint32_t sharpness = 80;           // FSR's sharpening, 0-100
    bool smaa = false;                 // SMAA 1x anti-aliasing
    // AMD FSR 3's temporal anti-aliasing and upscaling of the 3D scene (not
    // with smaa): drawn at the render resolution (Native) or smaller, by
    // 1.5 (Quality), 1.7 (Balanced) or 2 (Performance), and made whole.
    enum class Fsr3 { Off, Native, Quality, Balanced, Performance };
    Fsr3 fsr3 = Fsr3::Off;
    bool fsr3_fg = false;  // with FSR 3, its frame generation: a frame made between each two
    enum class Look : uint8_t { Plain, Crt } look = Look::Plain;
    uint32_t scanlines = 60;           // CRT: the gaps between raster lines, 0-100 (percent dark)
    uint32_t mask = 30;                // CRT: the phosphor stripes, 0-100
    // The picture's colours, in percent of the game's own (100: as they are).
    uint32_t brightness = 100, contrast = 100, gamma = 100;  // 50-150, 50-150, 50-200
    uint32_t saturation = 100;                               // 0 (black and white) to 200
    // Colours that a kind of colour blindness confuses, moved apart.
    enum class ColourAid : uint8_t { Off, Protanopia, Deuteranopia, Tritanopia } colour_aid = ColourAid::Off;
    uint32_t colour_aid_strength = 100;  // how far apart, 0-100 percent
    int32_t warmth = 0;                // -100 (bluer) to 100 (redder)
    uint32_t sepia = 0;                // an old print's brown over it, 0-100 percent
    uint32_t sharpening = 0;           // of the finished picture where neither FSR sharpens it, 0-100 percent
    // Screenshots: drawn anew at four times the game's own size in place of the window's, and with the game's 2D or without.
    bool screenshot_large = false, screenshot_hud = true;
    bool vsync = true;                 // at the display's refresh, no tearing; off: the lowest latency
    // Frames per second: the game's own, 60, the display's refresh rate, or
    // as many as the computer draws (capped at the refresh rate with vsync),
    // or a number of the player's own (frame_rate_limit; with vsync, no more
    // than the display's).
    enum class FrameRate : uint8_t { Original, Sixty, Display, Unlimited, Limit, Under } frame_rate = FrameRate::Display;
    // Under: a little below the display's, for one whose refresh follows the game's pictures (G-Sync, FreeSync): at its
    // whole rate every picture waits for the display after all, a picture's more delay.
    static constexpr double rate_under(double refresh) { return refresh - refresh * refresh / 3600; }
    // The rate for a computer too slow for the screen's: a whole part of it, 60 or the next above, so that each picture stands
    // as long as the others. (60 on a screen of 143 stand for two and for three of its turns.) A phone's screen follows.
    static constexpr double eased_rate([[maybe_unused]] double refresh) {
#if defined(__ANDROID__)
        return 60;
#else
        return refresh < 119 ? 60 : refresh / double(int((refresh + 1) / 60));
#endif
    }
    // The rate while a phone saves its battery (power_saving.hpp): no more than 60 pictures a second.
    static constexpr FrameRate saving_rate(FrameRate chosen, uint32_t limit) {
        return chosen == FrameRate::Original || (chosen == FrameRate::Limit && limit <= 60) ? chosen : FrameRate::Sixty;
    }
    // The pictures a second a phone's screen is asked to follow (picture_rate.hpp), twice as many with one put between each
    // two (FSR 3's frame generation); 0: no wish.
    static constexpr int picture_rate(FrameRate rate, uint32_t limit, bool generated) {
        return (generated ? 2 : 1) * (rate == FrameRate::Original || rate == FrameRate::Sixty ? 60 : rate == FrameRate::Limit ? int(limit) : 0);
    }
    static constexpr uint32_t kLeastFrameRate = 30, kMostFrameRate = 500;
    uint32_t frame_rate_limit = 120;
    bool match_refresh = false;        // full screen at a multiple of 60 Hz where the desktop's isn't, for the frame rates 60 and original
    bool even_refresh() const { return match_refresh && vsync && (frame_rate == FrameRate::Original || frame_rate == FrameRate::Sixty); }
    // With vsync, one frame at most waiting for the display (fewer swapchain
    // images): the least lag, a little less slack for a GPU near its limit.
    bool low_latency = true;
    // The frame rate counter, top left (F3 switches it): frames a second, the
    // 1% and 0.1% lows, the worst frame and a graph of the last four seconds.
    bool performance_overlay = false;
    // Which corner of the picture it is in, and whether it is the frames a second alone.
    enum class Corner : uint8_t { TopLeft, TopRight, BottomLeft, BottomRight } overlay_corner = Corner::TopLeft;
    bool overlay_short = false;
    // The time, and the charge of a computer or phone that has a battery: full screen hides the system's own.
    enum class Clock : uint8_t { Off, TopLeft, TopRight, BottomLeft, BottomRight } clock = Clock::Off;
    bool menu_contrast = false;        // the settings menu, the notices and the counter in black, white and yellow, with nothing showing through
    // The settings menu read aloud as its options are gone to (speech.hpp).
    enum class ReadAloud : uint8_t { WithReader, Always, Never } read_aloud = ReadAloud::WithReader;
    uint32_t pointer_size = 1;         // the game's pointer, this many times as large as the picture has it, 1-4
    bool spare_battery = false;        // what battery_way has, whenever the computer or phone runs on its battery
    // What is spared then, and while the system saves the battery (power_saving.hpp): pictures above 60 a second; a render
    // resolution one lower as well, where that is automatic; those above 30 too.
    enum class BatteryWay : uint8_t { Sixty, Lower, Thirty } battery_way = BatteryWay::Sixty;
    bool rest_away = false;            // and 30 while another window has the focus
    uint32_t menu_size = 100;          // the settings menu's text and all, 75-200 percent (as far as the window has room)
    uint32_t menu_language = 0;        // the settings menu's own words: 0 the system's language, else 1 + its place in kMenuLanguages
    // The graphics card that draws, by the name the settings menu lists it
    // under (gfx::Renderer::cards); empty: the best one. From the next start.
    std::string graphics_card;
    uint32_t anisotropy = 1;           // texture filtering: 1 (the game's own), 2, 4, 8 or 16
    bool texture_levels = false;       // smaller sizes made for the textures that have none (host/texture_levels.hpp)
    uint32_t corner_shade = 0;         // soft shade in the 3D world's corners: 0 none, 1 light, 2 strong
    uint32_t glow = 0;                 // around what is bright in the 3D world, 0-100 percent
    bool fine_colours = false;         // the picture drawn with 10 bits a colour: no steps in the sky and the haze
    bool screen_colours = false;       // for a screen with stronger colours than an ordinary one's (platform/screen_colours.hpp)
    // The films: as the game enlarges them, by a better filter, or with the blocks and the grain of their packing smoothed too.
    enum class Films : uint8_t { Original, Finer, Cleaner } films = Films::Original;
    uint32_t texture_detail = 0;       // the scene's textures from finer sizes: 0 the game's own, 1 half a size, 2 a whole one
    // Textures shown larger than they are, by a wider filter: none, those of the 2D (letters, pages, the map), or all.
    enum class TextureEnlarging : uint8_t { Off, Flat, All } texture_enlarging = TextureEnlarging::Off;
    // Texture packs (host/texture_packs.hpp): PNG files in textures/load in the
    // data folder drawn in their textures' place; every texture drawn saved to
    // textures/dump, once.
    bool texture_packs = true;
    bool dump_textures = false;
    // The picture's shape, width:height: 4:3 the original, wider ones show more
    // at the sides, narrower ones above and below (kNarrowestAspect to
    // kWidestAspect); 0:0 is "auto", the shape of the screen or the window.
    uint32_t aspect_w = 0, aspect_h = 0;
    // The render resolution, in multiples of the game's own lines (1-4; its
    // width follows the picture's shape); 0 is "auto", the window's size.
    uint32_t resolution = 0;
    // The HUD where the picture is wider than 4:3 (the game stretches it with
    // its frame): at the screen's edges, in the middle 4:3, or stretched.
    enum class Hud : uint8_t { Edges, Middle, Stretched } hud = Hud::Edges;
    // How much the cameras see while sailing and in battles at sea and on land, in percent of the game's own, 100-150.
    uint32_t open_view = 100;
    // Beside the pages and films that keep their own shape: black, or the page itself, blurred and darker.
    enum class BesidePages : uint8_t { Black, Blurred } beside_pages = BesidePages::Black;
    // The HUD's corners: where the game puts them, or moved (without changing
    // their size) to the insets below from the screen's edges (0: against them).
    enum class HudPlacement : uint8_t { Original, Custom } hud_placement = HudPlacement::Original;
    uint32_t hud_inset_x = 0, hud_inset_y = 0;  // percentages of the framebuffer, 0-25
    uint32_t hud_size = 100;  // percent of the game's own, 50-150: what stands at the sides and in the corners
    // [controls]
    bool rumble = true;
    uint32_t rumble_strength = 100;    // the motors at this percentage of what the game asks for, 0-100
    // How much of each stick's travel from the centre reads as the centre,
    // 0-50 percent, the rest stretched over the whole range; 0: the game's own only.
    uint32_t stick_deadzone = 0;
    // How fast the sticks answer, 50-200 percent (100: as they are); a full
    // push stays a full push (input.hpp, stick_response).
    uint32_t stick_sensitivity = 100;
    bool hold_pointer = false;         // the mouse's pointer stays in the window while the game plays
    std::string screenshot_button;     // a controller's button for a screenshot, by mute_button.hpp's names; empty: none
    uint32_t pointer_speed = 100;      // how fast a stick moves the mouse's pointer, 10-400 percent
    // What each of the controller's controls presses in the game: SDL's key names ("Keypad 8", "Space"), or the
    // mouse's ("Mouse left", "Wheel up", "Pointer left": game_input.hpp). Two may press the same.
    std::vector<std::string> keys[kControlCount];
    // A control left at its default presses what the scene has for it (a pause, the zoom, a run: game_input.cpp's
    // kSceneKeys); off: the keys above and no others.
    bool scene_buttons = true;
    bool stick_helm = false;     // the left stick is the helm at sea, in two strengths, as the game's own controller code has it
    // The digits are the number pad wherever the game is played, and Q W E, A S D and Z X C in a duel, a dance and a
    // town to sneak through, for a keyboard without one.
    bool letter_keypad = true;
    // [keyboard] The player's own keys for what is done in each part of the game: an action's name (scene_actions.hpp), and
    // keys or the mouse's buttons and wheel as above. The game's own keys for it go on working.
    std::map<std::string, std::vector<std::string>> own_keys;
    bool taps_hold = false;      // steering and running go on from one press to the next
    bool strike_again = false;   // a controller's button held strikes and fires again and again
    uint32_t key_bounce = 0;     // ms: a key or mouse button pressed again sooner isn't a press, 0-500
#if defined(__ANDROID__) || defined(QILIN_IOS)
    bool follow_pointer = true;  // the left button (a finger) held: the ship follows it, and the captain who sneaks walks to it
#else
    bool follow_pointer = false;
#endif
    bool wheel_chooses = true;   // the wheel goes up and down in menus
    bool quiet_sticky = false;   // Windows' Sticky Keys and the like don't ask in the middle of the game
    bool keep_system_keys = false;  // the Windows key doesn't leave the game
    enum class KeyHelp : uint8_t { Off, Start, Always } key_help = KeyHelp::Off;  // what the keys do, over the picture
    uint32_t trigger_point = 50; // percent of its way at which a trigger is pressed, 10-90
    bool back_layer = false;     // Back held gives A, B, X and Y a second meaning at sea
    enum class Gyro : uint8_t { Off, Screens, Always } gyro = Gyro::Off;  // a controller turned in the hand moves the pointer
    bool tilt_steers = false;    // a controller or a phone tilted steers the ship
    bool rumble_more = false;    // rumble by the loud sounds of the game, where it has none of its own
    // What the paddles, the touchpad pressed and the share button press by themselves (kExtraPaddle1 on).
    std::vector<std::string> extra_keys[kPadInputCount - kExtraPaddle1];
    bool touch_idle_fades = false;  // the controls on the screen are fainter while nobody touches them
    bool keep_pointer = true;    // full screen on one of several screens: the pointer stays on the game's while it is played
    PadMap pad = default_pad_map();                // the controllers' (pad_a = a ... in the file)
    // The game pauses by itself, under the settings menu, when the window
    // loses the focus or the controller in use goes.
#if defined(__ANDROID__) || defined(QILIN_IOS)
    bool auto_pause = true;      // the settings menu opens while another app has the focus (split screen, the notifications, a call's screen)
#else
    bool auto_pause = false;
#endif
    // The same when the computer was asleep in the middle of the game.
    bool pause_asleep = true;
    // The controller drawn on the screen for fingers (touch_controls.hpp):
    // The port's own keyboard for a captain's or a ship's name (ui/name_keys.hpp): Auto, for a player with a controller
    // and where the system shows none.
    enum class NameKeyboard : uint8_t { Auto, Always, Never } name_keyboard = NameKeyboard::Auto;
    // Auto, on a phone or tablet as it is touched with no controller
    // connected, and never elsewhere; Always, on any computer. Its size
    // (50-150 percent) and how solid it is (10-100), and its sides swapped.
    enum class Touch : uint8_t { Auto, Always, Off } touch = Touch::Auto;
    uint32_t touch_size = 100, touch_opacity = 60;
    bool touch_left_handed = false;
    TouchMoves touch_moved{};    // the buttons put elsewhere by the player
    bool phone_rumble = false;   // Android: the phone's own motor plays the rumble while no controller is connected
    bool touch_feel = false;     // a short tick of it under each button pressed on the screen (not the Android app's: TouchLayout.java)
    // [sound]
    uint32_t volume = 100;             // 0-200
    bool muted = false;                // no sound, the volume kept
    std::string mute_key, mute_button; // what turns it off and on in play: a key by SDL's name, a button by mute_button.hpp's; empty: none
    bool night_mode = false;           // quiet sounds louder and loud ones quieter (audio/night_mode.hpp)
    bool mute_unfocused = false;       // silent while another window has the focus
    bool mono = false;                 // both sides play the same: for one ear, or one speaker
    bool headphones = false;           // a little of each side for the other ear too (audio/headphones.hpp)
    bool soft_music = false;           // music that is broken off fades out instead
    bool music_goes_on = false;        // a piece that comes again goes on where it was left
    bool music_even = false;           // the ports' pieces all as loud as each other
    enum class SeaMusic : uint8_t { Off, Ports, Own } sea_music = SeaMusic::Off;  // at sea, where the game has none: its ports', or the folder "music"
    // How loud sounds of a kind are beside the others, 0-200: voices, the surroundings (sea, wind, crowds), signals and films.
    uint32_t voices_volume = 100, around_volume = 100, signs_volume = 100, films_volume = 100;
    int32_t bass = 0, treble = 0;      // decibels, -12 to 12
    bool swap_sides = false;           // left and right the other way round
    std::string louder_key, quieter_key;  // by SDL's name; empty: none
    uint32_t film_delay = 0;           // ms a film's pictures wait for its sound beyond what is known, 0-500
    int32_t balance = 0;               // -100 (the left alone) to 100 (the right alone)
    uint32_t sound_latency = 60;       // the sound kept queued ahead of the device, 20-200 ms (more where the device needs it)
    std::string sound_device;          // the playback device by its name; empty: the system's default, followed when it changes
    // [game]
    uint32_t language = 0;             // the game's own words: 0 as it is installed, else 1 + its place in kMenuLanguages
    // [play] What makes playing easier on the player. Each at its default leaves the game as it is.
    struct Play {
        static constexpr uint32_t kSlowest = 25, kFastest = 400;
        // How fast the game goes in each of its parts, in percent.
        uint32_t sail_speed = 100, battle_speed = 100, duel_speed = 100, land_speed = 100, sneak_speed = 100;
        bool slow_near_ships = false;      // sailing no faster than the game's own speed while another ship is near
        std::string hurry_key, pause_key;  // held: three times as fast; pressed: the game stands still. By SDL's name; empty: none
        // The difficulty of each part: -1 the career's, else 0 (Apprentice) to 4 (Swashbuckler).
        int32_t battle_level = -1, duel_level = -1, land_level = -1, sneak_level = -1, dance_level = -1;
        enum class Films : uint8_t { All, Story, None } films = Films::All;  // Story: without the makers' at the start
        bool autosave_ports = false;    // as a port is left
        uint32_t autosave_minutes = 0;  // and after so many at sea; 0: not
        bool autosave_quit = false;     // and as the game is closed there
        bool status = false;            // a line at sea about the crew and the stores
        uint32_t warn_food = 0;         // months of food left; 0: no warning
        bool tell_food = false;         // the game's own word about it at each month's end, which it never showed
        bool warn_mood = false;
        uint32_t message_time = 100;    // how long a message at sea stays, in percent; to 250
        bool sea_life = false;          // the dolphins and parrots at sea that the game never lets come
        bool dance_steps = false;       // a dance shows its steps on the number pad, whatever the difficulty
        bool dance_words = false;       // this step and the next in large letters
        bool dance_early = false;       // a step pressed before its beat counts
        bool duel_hints = false;        // what answers the opponent's move, in large letters
        bool battle_mine = false;       // in a battle at sea: the captain's own guns, whether they bear, and the wind
        bool battle_foe = false;        // what the enemy means to do, her guns and her damage
        bool battle_odds = false;       // how the two crews would stand if one ship boarded the other
        bool battle_away = false;       // how near the battle is to ending in the dusk
        bool fire_waits = false;        // a broadside ordered while the guns are loaded is fired once they are
        uint32_t chase_speed = 100;     // with no ship in reach of a gun, in percent of the battle's speed; to 400
        bool land_units = false;        // in a battle on land: the captain's companies, a line each
        bool land_target = false;       // and whom the chosen one would fire at
        uint32_t enemy_turn_speed = 100;  // the enemy's turn there, in percent of the battle's speed; to 400
        bool ask_withdraw = false;      // the key that gives such a battle up has to be pressed twice
        bool sneak_line = false;        // in a town at night: who has noticed the captain, and the nearest guard
        bool tell_ship = false;         // at sea: the ship that could be attacked, and whether her nation is a friend
        bool wait_start = false;        // battles, duels and towns at night begin with a key pressed
        bool rumble_cues = false;       // the controller tells of loaded guns, a guard that looks and a blow that comes
        bool dance_count = false;       // how many steps of a dance were right
        bool quick_scenes = false;      // the views before and after duels and dances pass in a moment
        bool ask_load = false;          // the keys that load a save at sea have to be pressed twice
        bool calm_questions = false;    // a question that comes up in play takes no answer in its first half second
        bool large_text = false;        // the game's small writing larger
        bool glad_crew = false;         // a crew is at its happiest right after a division (host/original_faults.hpp)
        bool escort_gold = false;       // an escort carries half the gold of the ship it guards
        bool keep_career = false;       // the last career's choices stand on the next one's page
        bool slow_near_course = false;  // sailing no faster than the game's own speed near the port a course is set for
        bool warn_damage = false;       // the flagship's hull or sails half gone
        bool warn_hands = false;        // fewer hands than the fleet needs
        uint32_t warn_undivided = 0;    // months since the plunder was divided; 0: no warning
        bool tell_people = false;       // near a port where somebody sought was last seen
        bool trade_hint = false;        // at the merchant's, what the known ports pay
        std::string trade_key;          // at the merchant's, all of the good under the pointer; empty: none
        bool trade_tens = false;        // there, Shift and the arrow keys trade ten at a time
        enum class Hire : uint8_t { All, Needed, Room } hire_most = Hire::All;  // of a tavern's men: as many as the fleet needs, or has room for
        bool ask_leave = false;         // a port's menu is left by Escape only when it is pressed twice
        bool save_names = false;        // the game's pages that load and save tell the player's own name of a save, and when it was written
        bool know_all = false;          // the captain's book also has what the captain can't know
        bool operator==(const Play&) const = default;
    };
    Play play;
    // [access] For poor sight or hearing, or hands that can't do everything.
    struct Access {
        bool read_game = false;        // the game's stories, questions and answers, and the messages at sea read aloud
        bool read_pointed = false;     // the game's writing under a resting pointer: buttons, lists, pages
        bool read_notices = false;     // and this program's own notices
        int32_t read_speed = 0;        // -10 to 10, the system's voice's own steps
        uint32_t read_volume = 100;    // percent of it
        bool read_quiets = true;       // the game is quieter while something is read
        std::string again_key, where_key, find_key;  // reads the last text again; says where the ship is; shows the pointer
        bool captions = false;         // what is heard, in words, on the side it comes from
        bool beat = false;             // the dance's beat to see
        bool tones = false;            // the dance's next step and the opponent's move as notes
        bool beacon = false;           // at sea, a note from where the port of the course lies
        bool compass = false;          // at sea, a large compass with the course and the wind
        bool dark_edge = false;        // a dark edge around the game's writing
        enum class Pointer : uint8_t { Own, Yellow, Green, Pink } pointer = Pointer::Own;  // the pointer in one strong colour
        uint32_t sign_size = 100, sign_time = 100;  // this program's signs over the game and how long its notices stay, percent; to 250, 400
        uint32_t dwell = 0;            // ms after which a resting pointer clicks; 0: never
        bool corner_menu = false;      // the pointer held in the top left corner opens the menu
        bool operator==(const Access&) const = default;
    };
    Access access;
    // [pictures]: screenshots, the photo mode, films and what is kept of the careers.
    struct Pictures {
        static constexpr uint32_t kShortest = 5, kLongest = 60;  // a film's seconds kept
        bool jpeg = false;           // screenshots and photos as JPEG files
        uint32_t quality = 90;       // of those, and of films; 50 to 100
        bool names = false;          // the captain, the place and the date in the file's name
        bool clipboard = false;      // a copy goes to the clipboard too
        bool moments = false;        // a picture by itself as something great is done
        std::string photo_key;       // opens the photo mode; by SDL's name, empty: none
        uint32_t photo_size = 2;     // times the game's picture: 1, 2, 4 or 8
        bool photo_caption = false;  // who, where and when under it
        bool photo_thirds = false;   // lines to compose by
        bool film = false;           // the last seconds are kept, for a key to save them
        uint32_t film_seconds = 15;
        uint32_t film_rate = 30;     // pictures a second: 15, 30 or 60
        uint32_t film_lines = 720;   // 480, 720 or 1080
        bool film_sound = true;
        std::string film_key;        // saves the last seconds
        std::string record_key;      // begins a film, and ends it
        bool tell_goals = false;     // a goal reached is said
        bool tell_records = false;   // and a record broken
        bool operator==(const Pictures&) const = default;
    };
    Pictures pictures;
    // Lines this version doesn't know (a setting a newer version wrote, or a
    // section of its own), by their section's name: written back as they
    // were, in their section, so saving here doesn't drop them.
    std::vector<std::pair<std::string, std::string>> unknown;
    // What was found wrong with the file as it was read, for the player; empty: nothing.
    std::string trouble;
    // The file is there but couldn't be read (a cloud copy not downloaded,
    // held by another program, no permission): these are the defaults, and
    // save_settings won't write them over the player's own.
    bool unread = false;
    // Lines the file had that a save leaves out (a value that can't be read,
    // "vsync = of"; a line that isn't a setting): load_settings keeps the
    // file as it was beside it, as pirates.ini.bak, so a hand edit isn't lost.
    bool dropped_lines = false;
    uint32_t dropped = 0;  // how many
};

// How many times smaller FSR 3 draws the scene in each mode (1 off and native).
inline float fsr3_ratio(Settings::Fsr3 f) {
    return f == Settings::Fsr3::Quality ? 1.5f : f == Settings::Fsr3::Balanced ? 1.7f : f == Settings::Fsr3::Performance ? 2.0f : 1.0f;
}
// The shape asked for: width over height, or `screen` (the screen's own) for auto.
float aspect_ratio(const Settings& s, float screen);
// From a phone held upright to three wide screens side by side.
inline constexpr float kNarrowestAspect = 0.4f, kWidestAspect = 6.0f;
// The render resolution's scale across and down, for a picture `aspect` wide
// shown `shown_lines` high (auto rounds to the nearest whole multiple of the game's own `lines`).
void resolution_scale(const Settings& s, float aspect, uint32_t shown_lines, uint32_t* x, uint32_t* y, uint32_t lines = 480);

Settings default_settings();
void default_keys(Settings& s);  // what the controls press and the controllers' buttons back to the defaults
// The menu's pages, each back to its defaults: the controls (with the
// rumble and the dead zone), the display (but not full screen, which is the
// window's to switch) and the game's own, the sound and the language.
void default_controls(Settings& s);
void default_display(Settings& s);
void default_game(Settings& s);
void default_play(Settings& s);  // [play]
void default_pictures(Settings& s);  // [pictures]
void default_all(Settings& s);  // all four

// pirates.ini in `folder`: read it, or write the defaults there if it's missing.
Settings load_settings(const std::filesystem::path& folder);
// Whether a settings file is a frontend's (Recomp Launcher's), written before the game ever ran: a few lines, no more.
bool frontend_settings(const std::string& text);
// A settings file whole, with `over`'s lines in the place of its own; empty if it is damaged.
std::string joined_settings(const std::string& text, const std::string& over);
// Write it back (through a temporary file, so a failure leaves the old one);
// false if it can't be written.
bool save_settings(const std::filesystem::path& folder, const Settings& s);
// The settings that aren't at their defaults, "name = value" each, for a log
// or a report: without the names of the player's own devices.
std::vector<std::string> changed_settings(const Settings& s);
// The player's own sets of settings, 1 to kSettingsSets, each a file like pirates.ini in `folder`/settings-sets:
// for a television, say, a battery or another screen. keep_set writes one; kept_set reads it, nothing where there is
// none or it is damaged. What belongs to the computer and not to a way of playing stays as it is in `now`: the
// graphics card, the sound device, the menu's language and full screen.
inline constexpr uint32_t kSettingsSets = 3;
std::filesystem::path set_file(const std::filesystem::path& folder, uint32_t set);
bool keep_set(const std::filesystem::path& folder, uint32_t set, const Settings& s);
std::optional<Settings> kept_set(const std::filesystem::path& folder, uint32_t set, const Settings& now);
// The menu's language as the file has it, for a message before the settings are loaded; nothing is changed or logged.
uint32_t menu_language_of(const std::filesystem::path& folder);
std::filesystem::path settings_file(const std::filesystem::path& folder);
// The game's data folder (the settings, saves, the pipeline cache): the
// platform's per-user data directory, under qilin/pirates.
std::filesystem::path default_data_folder();

// The text, and reading it (problems into `warnings`, one per line).
void set_original_display(Settings& s, bool original);
std::string settings_text(const Settings& s);
Settings parse_settings(const std::string& text, std::vector<std::string>& warnings);
}  // namespace qilin::platform
