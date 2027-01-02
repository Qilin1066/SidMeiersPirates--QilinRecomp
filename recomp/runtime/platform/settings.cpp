#include "settings.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <ranges>
#include <sstream>

#include "file_store.hpp"
#include "path.hpp"
#include "log.hpp"
#include "scene_actions.hpp"

namespace qilin::platform {
namespace {

struct ControlInfo {
    const char* name;
    const char* label;
    std::vector<std::string> keys;  // the defaults
};
const ControlInfo& info(Control c) {
    static const ControlInfo kInfo[kControlCount] = {
        {"a", "A", {"Keypad 5", "F"}},
        {"b", "B", {"Escape"}},
        {"x", "X", {"Keypad 7"}},
        {"y", "Y", {"Keypad 9"}},
        {"right_shoulder", "Right shoulder", {"Keypad 3"}},
        {"left_shoulder", "Left shoulder", {"Keypad 1"}},
        {"left_trigger", "Left trigger", {"Mouse right"}},
        {"right_trigger", "Right trigger", {"Mouse left"}},
        {"start", "Start", {"Return"}},
        {"back", "Back", {"Tab"}},
        {"dpad_up", "D-pad up", {"Keypad 8"}},
        {"dpad_down", "D-pad down", {"Keypad 2"}},
        {"dpad_left", "D-pad left", {"Keypad 4"}},
        {"dpad_right", "D-pad right", {"Keypad 6"}},
        {"left_stick_up", "Left stick up", {"Keypad 8"}},
        {"left_stick_down", "Left stick down", {"Keypad 2"}},
        {"left_stick_left", "Left stick left", {"Keypad 4"}},
        {"left_stick_right", "Left stick right", {"Keypad 6"}},
        {"right_stick_up", "Right stick up", {"Pointer up"}},
        {"right_stick_down", "Right stick down", {"Pointer down"}},
        {"right_stick_left", "Right stick left", {"Pointer left"}},
        {"right_stick_right", "Right stick right", {"Pointer right"}},
        {"left_stick_click", "Left stick click", {"Left Shift"}},
        {"right_stick_click", "Right stick click", {"V"}},
    };
    return kInfo[c];
}

std::string trim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

// Separators inside quoted settings are data. Backslashes escape the next
// character only inside quotes, so bare values keep their existing syntax.
size_t separator(std::string_view s, char delimiter) {
    bool quoted = false;
    for (size_t i = 0; i < s.size(); ++i) {
        if (quoted && s[i] == '\\' && i + 1 < s.size()) ++i;
        else if (s[i] == '"') quoted = !quoted;
        else if (!quoted && s[i] == delimiter) return i;
    }
    return std::string_view::npos;
}

// A comment in the other INI convention after a section or a value: a ';'
// with a space or tab before it ("vsync = on ; no tearing"). Not for text
// (key names, the sound device): ';' is a key's name and may be in a device's.
std::string without_semicolon_comment(const std::string& s) {
    for (size_t at = s.find(';'); at != std::string::npos; at = s.find(';', at + 1))
        if (at && (s[at - 1] == ' ' || s[at - 1] == '\t')) return trim(s.substr(0, at));
    return s;
}

bool read_string(const std::string& text, std::string& result) {
    if (!text.starts_with('"')) {
        result = text;
        return true;
    }
    std::string decoded;
    for (size_t i = 1; i < text.size(); ++i) {
        char ch = text[i];
        if (ch == '"') {
            if (i + 1 != text.size()) return false;
            result = std::move(decoded);
            return true;
        }
        if (ch == '\\') {
            if (++i == text.size()) return false;
            ch = text[i];
            switch (ch) {
                case 'n': ch = '\n'; break;
                case 'r': ch = '\r'; break;
                case 't': ch = '\t'; break;
                case '"': case '\\': break;
                default: return false;
            }
        }
        decoded.push_back(ch);
    }
    return false;
}

std::string write_string(const std::string& text) {
    if (text.find_first_of("#,\"\r\n") == std::string::npos && trim(text) == text) return text;
    std::string encoded(1, '"');
    for (char ch : text) {
        switch (ch) {
            case '\n': encoded += "\\n"; break;
            case '\r': encoded += "\\r"; break;
            case '\t': encoded += "\\t"; break;
            case '"': case '\\': encoded.push_back('\\'); [[fallthrough]];
            default: encoded.push_back(ch); break;
        }
    }
    encoded.push_back('"');
    return encoded;
}

std::string lower(std::string s) {
    for (char& ch : s)
        if (ch >= 'A' && ch <= 'Z') ch = char(ch + ('a' - 'A'));
    return s;
}

bool same_key(std::string_view a, std::string_view b) {
    const auto lower = [](char ch) { return ch >= 'A' && ch <= 'Z' ? char(ch + ('a' - 'A')) : ch; };
    return std::ranges::equal(a, b, [&](char x, char y) { return lower(x) == lower(y); });
}

}  // namespace

// The file's text as UTF-8 with one '\n' a line: a file saved as UTF-16
// (Windows Notepad's "Unicode" and "Unicode big endian", told by their
// byte-order mark) converted, a UTF-8 byte-order mark dropped, and lines
// ended by "\r\n" or a lone '\r' (an old Mac editor's) taken as lines.
// Without this a UTF-16 file read as one warning a line and every setting
// at its default, and a '\r'-only one as a single line.
std::string normalized_text(const std::string& text) {
    std::string utf8;
    const bool le = text.starts_with("\xff\xfe"), be = text.starts_with("\xfe\xff");
    if (le || be) {
        const auto unit = [&](size_t at) {
            const uint32_t first = uint8_t(text[at]), second = uint8_t(text[at + 1]);
            return be ? (first << 8 | second) : (second << 8 | first);
        };
        utf8.reserve(text.size());
        for (size_t i = 2; i + 1 < text.size(); i += 2) {
            uint32_t cp = unit(i);
            if (cp >= 0xD800 && cp < 0xDC00 && i + 3 < text.size()) {
                const uint32_t low = unit(i + 2);
                if (low >= 0xDC00 && low < 0xE000) cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00), i += 2;
            }
            if (cp >= 0xD800 && cp < 0xE000) cp = 0xFFFD;  // an unpaired surrogate
            if (cp < 0x80) {
                utf8.push_back(char(cp));
            } else if (cp < 0x800) {
                utf8.push_back(char(0xC0 | cp >> 6)), utf8.push_back(char(0x80 | (cp & 0x3F)));
            } else if (cp < 0x10000) {
                utf8.push_back(char(0xE0 | cp >> 12)), utf8.push_back(char(0x80 | (cp >> 6 & 0x3F)));
                utf8.push_back(char(0x80 | (cp & 0x3F)));
            } else {
                utf8.push_back(char(0xF0 | cp >> 18)), utf8.push_back(char(0x80 | (cp >> 12 & 0x3F)));
                utf8.push_back(char(0x80 | (cp >> 6 & 0x3F))), utf8.push_back(char(0x80 | (cp & 0x3F)));
            }
        }
    } else {
        utf8 = text.starts_with("\xef\xbb\xbf") ? text.substr(3) : text;
    }
    if (utf8.find('\r') == std::string::npos) return utf8;
    std::string lines;
    lines.reserve(utf8.size());
    for (size_t i = 0; i < utf8.size(); ++i) {
        if (utf8[i] != '\r') lines.push_back(utf8[i]);
        else if (i + 1 == utf8.size() || utf8[i + 1] != '\n') lines.push_back('\n');
    }
    return lines;
}

namespace {

// In any case ("On", "TRUE"): pirates.ini is edited by hand too (the
// players' READMEs say so), and "fullscreen = True" was ignored with a warning.
bool read_bool(const std::string& v, bool* out) {
    for (const char* yes : {"on", "true", "yes", "1"})
        if (same_key(v, yes)) return *out = true, true;
    for (const char* no : {"off", "false", "no", "0"})
        if (same_key(v, no)) return *out = false, true;
    return false;
}
bool read_uint(std::string_view v, uint32_t lo, uint32_t hi, uint32_t* out) {
    if (v.starts_with('+')) v.remove_prefix(1);
    if (v.empty()) return false;
    uint32_t n = 0;
    const auto end = v.data() + v.size();
    const auto result = std::from_chars(v.data(), end, n);
    if (result.ec != std::errc{} || result.ptr != end || n < lo || n > hi) return false;
    *out = n;
    return true;
}
bool read_int(std::string_view v, int32_t lo, int32_t hi, int32_t* out) {
    if (v.starts_with('+')) v.remove_prefix(1);
    int32_t n = 0;
    const auto result = std::from_chars(v.data(), v.data() + v.size(), n);
    if (v.empty() || result.ec != std::errc{} || result.ptr != v.data() + v.size() || n < lo || n > hi) return false;
    *out = n;
    return true;
}
const char* on(bool b) { return b ? "on" : "off"; }
std::string level_text(int32_t level) { return level < 0 ? "career" : std::to_string(level); }
constexpr std::string_view kFilms[] = {"all", "story", "none"};
constexpr std::string_view kHire[] = {"all", "needed", "room"};
constexpr std::string_view kSeaMusic[] = {"off", "ports", "own"};
constexpr std::string_view kPointers[] = {"off", "yellow", "green", "pink"};
// colour_aid's values, in Settings::ColourAid's order.
constexpr std::string_view kColourAids[] = {"off", "protanopia", "deuteranopia", "tritanopia"};
constexpr std::string_view kCornerShades[] = {"off", "light", "strong"};
constexpr std::string_view kTextureDetails[] = {"original", "sharper", "sharpest"};
constexpr std::string_view kEnlargedFilms[] = {"original", "finer", "cleaner"};
constexpr std::string_view kTextureEnlargings[] = {"off", "flat", "all"};
// touch_controls' values, in Settings::Touch's order.
constexpr std::string_view kCorners[] = {"top_left", "top_right", "bottom_left", "bottom_right"};  // overlay_corner's
constexpr std::string_view kClocks[] = {"off", "top_left", "top_right", "bottom_left", "bottom_right"};  // clock's
constexpr std::string_view kBatteryWays[] = {"60", "lower", "30"};  // battery_way's
constexpr std::string_view kTouch[] = {"auto", "always", "off"};
// name_keyboard's, in Settings::NameKeyboard's order.
constexpr std::string_view kKeyHelps[] = {"off", "start", "always"}, kGyros[] = {"off", "screens", "always"};
constexpr std::string_view kNameKeyboards[] = {"automatic", "always", "never"};

// touch_moved's: the parts moved, by name, each with how far in and up.
constexpr std::string_view kTouchPartNames[kTouchParts] = {"face", "left_trigger", "right_trigger", "left_shoulder", "right_shoulder", "pad"};
std::string touch_moves_text(const TouchMoves& moves) {
    std::string out;
    for (size_t k = 0; k < kTouchParts; ++k) {
        if (moves[k] == TouchMove{}) continue;
        if (!out.empty()) out += ", ";
        out.append(kTouchPartNames[k]).append(" ").append(std::to_string(moves[k].in)).append(" ").append(std::to_string(moves[k].up));
    }
    return out;
}
bool read_touch_moves(const std::string& text, TouchMoves* out) {
    TouchMoves moves{};
    std::istringstream parts(text);
    for (std::string part; std::getline(parts, part, ',');) {
        std::istringstream words(part);
        std::string name, more;
        int in = 0, up = 0;
        if (!(words >> name)) continue;  // (nothing between two commas)
        const auto at = std::ranges::find(kTouchPartNames, std::string_view(name));
        if (at == std::end(kTouchPartNames) || !(words >> in >> up) || words >> more || in < -2000 || in > 2000 || up < -2000 || up > 2000) return false;
        moves[size_t(at - std::begin(kTouchPartNames))] = {int16_t(in), int16_t(up)};
    }
    *out = moves;
    return true;
}

bool known_section(std::string_view section) {
    return section == "display" || section == "controls" || section == "keyboard" || section == "sound" || section == "game" || section == "play" || section == "access" || section == "pictures";
}
// "auto" (0:0), or W:H with both 1-10000.
bool read_aspect(const std::string& v, uint32_t* w, uint32_t* h) {
    if (v == "auto") return *w = 0, *h = 0, true;
    const size_t colon = v.find(':');
    uint32_t a = 0, b = 0;
    if (colon == std::string::npos || !read_uint(trim(v.substr(0, colon)), 1, 10000, &a) ||
        !read_uint(trim(v.substr(colon + 1)), 1, 10000, &b))
        return false;
    // As the file's comment says: a narrower or wider shape was read without a
    // word, then drawn as another while the menu showed it.
    if (const float shape = float(a) / float(b); shape < kNarrowestAspect || shape > kWidestAspect) return false;
    return *w = a, *h = b, true;
}

}  // namespace

const char* control_name(Control c) { return info(c).name; }
const char* control_label(Control c) { return info(c).label; }

static constexpr std::pair<const char*, const char*> kExtraInputs[] = {
    {"paddle1", "Paddle 1"}, {"paddle2", "Paddle 2"}, {"paddle3", "Paddle 3"},
    {"paddle4", "Paddle 4"}, {"touchpad", "Touchpad"}, {"misc", "Share button"},
};
static_assert(std::size(kExtraInputs) == kPadInputCount - kExtraPaddle1);
const char* pad_input_label(Control input) {
    if (input < kControlCount) return control_label(input);
    return input > kControlCount && uint32_t(input) < kPadInputCount ? kExtraInputs[uint32_t(input) - kExtraPaddle1].second : "None";
}
const char* pad_input_name(Control input) {
    if (input < kControlCount) return control_name(input);
    return input > kControlCount && uint32_t(input) < kPadInputCount ? kExtraInputs[uint32_t(input) - kExtraPaddle1].first : "none";
}
bool key_reserved(const std::string& name) {
    return same_key(name, "Escape") || same_key(name, "F1") || same_key(name, "F3") || same_key(name, "F9") ||
           same_key(name, "F11") || same_key(name, "F12");
}

void default_keys(Settings& s) {
    for (uint32_t c = 0; c < kControlCount; ++c) s.keys[c] = info(Control(c)).keys;
    s.pad = default_pad_map();
}

void default_controls(Settings& s) {
    const Settings d;
    default_keys(s);
    s.rumble = d.rumble;
    s.rumble_strength = d.rumble_strength;
    s.stick_deadzone = d.stick_deadzone;
    s.stick_sensitivity = d.stick_sensitivity;
    s.pointer_speed = d.pointer_speed;
    s.hold_pointer = d.hold_pointer;
    s.pointer_size = d.pointer_size;
    s.scene_buttons = d.scene_buttons;
    s.stick_helm = d.stick_helm;
    s.letter_keypad = d.letter_keypad;
    s.keep_pointer = d.keep_pointer;
    s.own_keys = d.own_keys;
    s.taps_hold = d.taps_hold;
    s.strike_again = d.strike_again;
    s.key_bounce = d.key_bounce;
    s.follow_pointer = d.follow_pointer;
    s.wheel_chooses = d.wheel_chooses;
    s.quiet_sticky = d.quiet_sticky;
    s.keep_system_keys = d.keep_system_keys;
    s.key_help = d.key_help;
    s.trigger_point = d.trigger_point;
    s.back_layer = d.back_layer;
    s.gyro = d.gyro;
    s.tilt_steers = d.tilt_steers;
    s.rumble_more = d.rumble_more;
    for (auto& keys : s.extra_keys) keys.clear();
    s.touch_idle_fades = d.touch_idle_fades;
    s.name_keyboard = d.name_keyboard;
    s.touch = d.touch;
    s.touch_size = d.touch_size;
    s.touch_opacity = d.touch_opacity;
    s.touch_left_handed = d.touch_left_handed;
    s.touch_moved = d.touch_moved;
    s.phone_rumble = d.phone_rumble;
    s.touch_feel = d.touch_feel;
}

void default_display(Settings& s) {
    const Settings d;
    // (Not full screen: that's the window's, switched by the window's thread.)
    set_original_display(s, false);  // (what the comparison set aside)
    s.scaling = d.scaling;
    s.smooth = d.smooth;
    s.fsr = d.fsr;
    s.sharpness = d.sharpness;
    s.smaa = d.smaa;
    s.fsr3 = d.fsr3;
    s.fsr3_fg = d.fsr3_fg;
    s.look = d.look;
    s.scanlines = d.scanlines;
    s.mask = d.mask;
    s.brightness = d.brightness;
    s.contrast = d.contrast;
    s.gamma = d.gamma;
    s.saturation = d.saturation;
    s.colour_aid = d.colour_aid;
    s.colour_aid_strength = d.colour_aid_strength;
    s.warmth = d.warmth;
    s.sepia = d.sepia;
    s.sharpening = d.sharpening;
    s.screenshot_large = d.screenshot_large;
    s.screenshot_hud = d.screenshot_hud;
    s.vsync = d.vsync;
    s.frame_rate = d.frame_rate;
    s.frame_rate_limit = d.frame_rate_limit;
    s.match_refresh = d.match_refresh;
    s.menu_size = d.menu_size;
    s.low_latency = d.low_latency;
    s.performance_overlay = d.performance_overlay;
    s.overlay_corner = d.overlay_corner;
    s.overlay_short = d.overlay_short;
    s.clock = d.clock;
    s.menu_contrast = d.menu_contrast;
    s.read_aloud = d.read_aloud;
    s.spare_battery = d.spare_battery;
    s.battery_way = d.battery_way;
    s.rest_away = d.rest_away;
    s.screenshot_button = d.screenshot_button;
    s.graphics_card = d.graphics_card;
    s.anisotropy = d.anisotropy;
    s.texture_levels = d.texture_levels;
    s.corner_shade = d.corner_shade;
    s.glow = d.glow;
    s.fine_colours = d.fine_colours;
    s.screen_colours = d.screen_colours;
    s.films = d.films;
    s.texture_detail = d.texture_detail;
    s.texture_enlarging = d.texture_enlarging;
    s.texture_packs = d.texture_packs;
    s.dump_textures = d.dump_textures;
    s.aspect_w = d.aspect_w;
    s.aspect_h = d.aspect_h;
    s.resolution = d.resolution;
    s.hud = d.hud;
    s.beside_pages = d.beside_pages;
    s.open_view = d.open_view;
    s.hud_placement = d.hud_placement;
    s.hud_inset_x = d.hud_inset_x;
    s.hud_inset_y = d.hud_inset_y;
    s.hud_size = d.hud_size;
}

void default_game(Settings& s) {
    const Settings d;
    s.auto_pause = d.auto_pause;
    s.pause_asleep = d.pause_asleep;
    s.volume = d.volume;
    s.muted = d.muted;
    s.mute_key = d.mute_key, s.mute_button = d.mute_button;
    s.night_mode = d.night_mode;
    s.soft_music = d.soft_music, s.music_goes_on = d.music_goes_on, s.music_even = d.music_even, s.sea_music = d.sea_music;
    s.voices_volume = d.voices_volume, s.around_volume = d.around_volume, s.signs_volume = d.signs_volume, s.films_volume = d.films_volume;
    s.bass = d.bass, s.treble = d.treble, s.swap_sides = d.swap_sides;
    s.louder_key = d.louder_key, s.quieter_key = d.quieter_key;
    s.mute_unfocused = d.mute_unfocused;
    s.mono = d.mono;
    s.headphones = d.headphones, s.film_delay = d.film_delay;
    s.balance = d.balance;
    s.sound_latency = d.sound_latency;
    s.sound_device = d.sound_device;
    s.language = d.language;
}

void default_play(Settings& s) { s.play = {}, s.access = {}; }
void default_pictures(Settings& s) { s.pictures = {}; }
void default_all(Settings& s) {
    default_display(s);
    default_controls(s);
    default_game(s);
    default_play(s);
    default_pictures(s);
}

float aspect_ratio(const Settings& s, float screen) {
    return s.aspect_w && s.aspect_h ? float(s.aspect_w) / float(s.aspect_h) : screen;
}

void resolution_scale(const Settings& s, float aspect, uint32_t shown_lines, uint32_t* x, uint32_t* y, uint32_t lines) {
    lines = std::max(lines, 1u);
    const uint32_t down = s.resolution ? std::clamp(s.resolution, 1u, 4u)
                                       : uint32_t(std::clamp<uint64_t>((uint64_t(shown_lines) + lines / 2) / lines, 1, 4));
    // Across: as many as the picture is wider than 4:3, so its pixels stay
    // about square on screen (the game's columns are stretched to it).
    *y = down;
    if (!std::isfinite(aspect) || aspect <= 0) aspect = 4.0f / 3.0f;
    const float across = std::clamp(float(down) * aspect * 0.75f, 1.0f, 8.0f);
    *x = uint32_t(std::lround(across));
}

// fsr3_mode's word for each (native for off: what antialiasing = fsr3 starts with).
static const char* fsr3_mode_name(Settings::Fsr3 f) {
    switch (f) {
        case Settings::Fsr3::Quality: return "quality";
        case Settings::Fsr3::Balanced: return "balanced";
        case Settings::Fsr3::Performance: return "performance";
        default: return "native";
    }
}

Settings default_settings() {
    Settings s;
    default_keys(s);
    return s;
}

void set_original_display(Settings& s, bool original) {
    if (original == bool(s.enhanced_display)) return;
    if (original) {
        s.enhanced_display = std::make_shared<Settings>(s);
        s.smooth = false;
        s.fsr = false;
        s.smaa = false;
        s.fsr3 = Settings::Fsr3::Off;
        s.fsr3_fg = false;
        s.look = Settings::Look::Plain;
        s.brightness = s.contrast = s.gamma = s.saturation = 100;  // (not colour_aid: a player who needs it needs it here too)
        s.frame_rate = Settings::FrameRate::Original;
        s.anisotropy = 1;
        s.texture_levels = false;
        s.corner_shade = s.glow = 0;
        s.fine_colours = false;  // (not screen_colours: that is the screen's)
        s.films = Settings::Films::Original;
        s.texture_detail = 0;
        s.texture_enlarging = Settings::TextureEnlarging::Off;
        s.warmth = 0;
        s.sepia = s.sharpening = 0;
        s.texture_packs = false;
        s.aspect_w = 4;
        s.aspect_h = 3;
        s.resolution = 1;
        s.hud_placement = Settings::HudPlacement::Original;
        return;
    }
    const auto enhanced = std::move(s.enhanced_display);
    s.smooth = enhanced->smooth;
    s.fsr = enhanced->fsr;
    s.smaa = enhanced->smaa;
    s.fsr3 = enhanced->fsr3;
    s.fsr3_fg = enhanced->fsr3_fg;
    s.look = enhanced->look;
    s.brightness = enhanced->brightness;
    s.contrast = enhanced->contrast;
    s.gamma = enhanced->gamma;
    s.saturation = enhanced->saturation;
    s.frame_rate = enhanced->frame_rate;
    s.anisotropy = enhanced->anisotropy;
    s.texture_levels = enhanced->texture_levels;
    s.corner_shade = enhanced->corner_shade;
    s.glow = enhanced->glow;
    s.fine_colours = enhanced->fine_colours;
    s.films = enhanced->films;
    s.texture_detail = enhanced->texture_detail;
    s.texture_enlarging = enhanced->texture_enlarging;
    s.warmth = enhanced->warmth;
    s.sepia = enhanced->sepia;
    s.sharpening = enhanced->sharpening;
    s.texture_packs = enhanced->texture_packs;
    s.aspect_w = enhanced->aspect_w;
    s.aspect_h = enhanced->aspect_h;
    s.resolution = enhanced->resolution;
    s.hud_placement = enhanced->hud_placement;
}

std::string settings_text(const Settings& s) {
    if (s.enhanced_display) {
        Settings saved = s;
        set_original_display(saved, false);
        return settings_text(saved);
    }
    std::ostringstream o;
    // The lines kept from the file read (Settings::unknown) at their section's end.
    const auto kept = [&](std::string_view section) {
        for (const auto& [where, line] : s.unknown)
            if (where == section) o << line << "\n";
    };
    o << "# Sid Meier's Pirates! QilinRecomp: settings. The settings menu (F1 in the\n"
         "# game, or Back and Start together on a controller) changes them and writes\n"
         "# them here; this file can be edited by hand too.\n\n";
    o << "[display]\n"
         "# Borderless, at the desktop's mode (F11 or Alt+Enter switch it).\n"
         "fullscreen = " << on(s.fullscreen) << "\n"
         "# integer: whole multiples of the picture (the sharpest); fit: the largest\n"
         "# that keeps its shape; stretch: the whole window.\n"
         "scaling = " << (s.scaling == Settings::Scaling::Integer ? "integer" : s.scaling == Settings::Scaling::Stretch ? "stretch" : "fit") << "\n"
         "# on: bilinear; off: sharp pixels (each of the game's pixels a solid block).\n"
         "smooth = " << on(s.smooth) << "\n"
         "# AMD FidelityFX Super Resolution 1 where the picture is shown larger than\n"
         "# the render resolution (not at whole multiples), and its sharpening, 0-100.\n"
         "fsr = " << on(s.fsr) << "\n"
         "sharpness = " << s.sharpness << "\n"
         "# Anti-aliasing: off, smaa (SMAA 1x: jagged edges smoothed, at the\n"
         "# render resolution, before any upscaling), or fsr3 (AMD FidelityFX Super\n"
         "# Resolution 3: the 3D scene smoothed over frames, and drawn smaller and\n"
         "# upscaled by fsr3_mode).\n"
         "antialiasing = " << (s.fsr3 != Settings::Fsr3::Off ? "fsr3" : s.smaa ? "smaa" : "off") << "\n"
         "# FSR 3: native (at the render resolution), or quality, balanced or\n"
         "# performance (drawn 1.5, 1.7 or 2 times smaller).\n"
         "fsr3_mode = " << fsr3_mode_name(s.fsr3) << "\n"
         "# With FSR 3, its frame generation: a frame made halfway between each two\n"
         "# of the game's and shown between them (best with vsync).\n"
         "fsr3_frame_generation = " << on(s.fsr3_fg) << "\n"
         "# plain, or crt: a television's raster lines and phosphor stripes.\n"
         "look = " << (s.look == Settings::Look::Crt ? "crt" : "plain") << "\n"
         "# CRT: how dark the gaps between lines are, and the stripes' strength, 0-100.\n"
         "scanlines = " << s.scanlines << "\n"
         "mask = " << s.mask << "\n"
         "# The picture's colours, in percent of the game's own: brightness and\n"
         "# contrast 50-150, gamma 50-200 (above 100 the dark parts are lighter),\n"
         "# saturation 0 (black and white) to 200.\n"
         "brightness = " << s.brightness << "\n"
         "contrast = " << s.contrast << "\n"
         "gamma = " << s.gamma << "\n"
         "saturation = " << s.saturation << "\n"
         "# Colours that a kind of colour blindness confuses, moved apart: off,\n"
         "# protanopia, deuteranopia or tritanopia.\n"
         "colour_aid = " << kColourAids[size_t(s.colour_aid)] << "\n"
         "# How far apart, 0-100 percent.\n"
         "colour_aid_strength = " << s.colour_aid_strength << "\n"
         "# -100 (bluer) to 100 (redder), and an old print's brown, 0-100.\n"
         "warmth = " << s.warmth << "\n"
         "sepia = " << s.sepia << "\n"
         "# The picture sharpened where FSR 1 or 3 doesn't do it, 0-100.\n"
         "sharpening = " << s.sharpening << "\n"
         "# Screenshots (F12): on: drawn anew at four times the game's own size; off:\n"
         "# as the window shows it. And with the game's own 2D over the scene or without.\n"
         "screenshot_large = " << on(s.screenshot_large) << "\n"
         "screenshot_hud = " << on(s.screenshot_hud) << "\n"
         "# on: at the display's refresh, no tearing; off: the lowest latency.\n"
         "vsync = " << on(s.vsync) << "\n"
         "# Frames per second: original (the game's own), 60, display (the\n"
         "# screen's refresh rate), unlimited (capped at the refresh rate with vsync),\n"
         "# limit: frame_rate_limit's number, 30-500, or under: a little below the screen's\n"
         "# rate, for a screen that follows the game (G-Sync, FreeSync).\n"
         "frame_rate = " << (s.frame_rate == Settings::FrameRate::Original ? "original"
                             : s.frame_rate == Settings::FrameRate::Sixty  ? "60"
                             : s.frame_rate == Settings::FrameRate::Display ? "display"
                             : s.frame_rate == Settings::FrameRate::Limit   ? "limit"
                             : s.frame_rate == Settings::FrameRate::Under   ? "under"
                                                                            : "unlimited") << "\n"
         "frame_rate_limit = " << s.frame_rate_limit << "\n"
         "# on: full screen at a multiple of 60 Hz where the desktop's rate isn't one\n"
         "# (a 144 Hz screen at 120), for the frame rates original and 60 with vsync.\n"
         "match_refresh = " << on(s.match_refresh) << "\n"
         "# on: with vsync, at most one frame waiting for the screen (the least lag).\n"
         "low_latency = " << on(s.low_latency) << "\n"
         "# on: the frame rate counter, top left (F3 switches it).\n"
         "performance_overlay = " << on(s.performance_overlay) << "\n"
         "# Its corner: top_left, top_right, bottom_left or bottom_right; and on: the\n"
         "# frames a second alone.\n"
         "overlay_corner = " << kCorners[size_t(s.overlay_corner)] << "\n"
         "overlay_short = " << on(s.overlay_short) << "\n"
         "# The time and the battery's charge in a corner: off, top_left, top_right,\n"
         "# bottom_left or bottom_right.\n"
         "clock = " << kClocks[size_t(s.clock)] << "\n"
         "# A computer or phone on its battery, on: it is spared as battery_way says.\n"
         "spare_battery = " << on(s.spare_battery) << "\n"
         "# How, then and while the system saves it: 60 (pictures a second at most),\n"
         "# lower (and a lower render resolution) or 30 (that, and 30 at most).\n"
         "battery_way = " << kBatteryWays[size_t(s.battery_way)] << "\n"
         "# on: 30 pictures a second at most while another window has the focus.\n"
         "rest_away = " << on(s.rest_away) << "\n"
         "# A controller's button for a screenshot, by the names mute_button has; empty: none.\n"
         "screenshot_button = " << s.screenshot_button << "\n"
         "# The settings menu's size, 75-200 percent (as far as the window has room).\n"
         "menu_size = " << s.menu_size << "\n"
         "# on: the settings menu in black, white and yellow, with nothing showing through.\n"
         "menu_contrast = " << on(s.menu_contrast) << "\n"
         "# The settings menu read aloud by the system's voice: reader (while a screen reader runs), always or never.\n"
         "read_aloud = " << (s.read_aloud == Settings::ReadAloud::Always ? "always" : s.read_aloud == Settings::ReadAloud::Never ? "never" : "reader") << "\n"
         "# The settings menu's own language: system, english, german, french, spanish or italian.\n"
         "menu_language = " << (s.menu_language >= 1 && s.menu_language <= std::size(kMenuLanguages) ? kMenuLanguages[s.menu_language - 1] : "system") << "\n"
         "# Texture filtering: 1 (the game's own), 2, 4, 8 or 16.\n"
         "anisotropy = " << s.anisotropy << "\n"
         "# Soft shade in the 3D world's corners and under things: off, light or strong.\n"
         "corner_shade = " << kCornerShades[std::min<size_t>(s.corner_shade, 2)] << "\n"
         "# A glow around what is bright in the 3D world, 0-100.\n"
         "glow = " << s.glow << "\n"
         "# on: the picture has 10 bits a colour, and no steps in the sky and the haze.\n"
         "fine_colours = " << on(s.fine_colours) << "\n"
         "# on: for a screen that shows every colour too strong (a wide-gamut one, by its\n"
         "# own colour profile).\n"
         "screen_colours = " << on(s.screen_colours) << "\n"
         "# The films: original, finer (a better filter enlarges them) or cleaner (with\n"
         "# the blocks and the grain smoothed too).\n"
         "enlarged_films = " << kEnlargedFilms[size_t(s.films)] << "\n"
         "# on: smaller sizes are made for textures that have none: less glitter far away.\n"
         "texture_levels = " << on(s.texture_levels) << "\n"
         "# The 3D world's textures: original, sharper or sharpest (finer far away).\n"
         "texture_detail = " << kTextureDetails[std::min<size_t>(s.texture_detail, 2)] << "\n"
         "# Textures shown larger than they are, by a wider filter: off, flat (letters,\n"
         "# pages, the map) or all.\n"
         "texture_enlarging = " << kTextureEnlargings[size_t(s.texture_enlarging)] << "\n"
         "# texture_packs: PNG or DDS files named <width>x<height>_<hash>.png (or .dds) in\n"
         "# textures/load in the data folder (or in folders in it) are drawn in\n"
         "# their textures' place, at any size. dump_textures: every texture drawn\n"
         "# is saved there, so named, to textures/dump, once.\n"
         "texture_packs = " << on(s.texture_packs) << "\n"
         "dump_textures = " << on(s.dump_textures) << "\n"
         "# The picture's shape, width:height: auto (the screen's own, or the window's),\n"
         "# 4:3 (the original), 16:10, 16:9, 21:9, 32:9, or any other from 2:5 to\n"
         "# 6:1. Wider than 4:3, the game's cameras see more at the sides; narrower, more\n"
         "# above and below.\n"
         "aspect = ";
    if (s.aspect_w && s.aspect_h) o << s.aspect_w << ":" << s.aspect_h;
    else o << "auto";
    o << "\n"
         "# The render resolution: auto (the window's size), or 1 (the\n"
         "# original) to 4 times the game's own, its width following the picture's shape.\n"
         "resolution = ";
    if (s.resolution) o << s.resolution;
    else o << "auto";
    o << "\n"
         "# The HUD on pictures wider than 4:3, at its own shape: edges (each part at\n"
         "# the screen's edge it's nearest), middle (the 4:3 area, as on a 4:3 TV), or\n"
         "# stretched (as the game draws it).\n"
         "hud = " << (s.hud == Settings::Hud::Middle ? "middle" : s.hud == Settings::Hud::Stretched ? "stretched" : "edges") << "\n"
         "# How much is seen at once while sailing and in battles at sea and on land:\n"
         "# 100-150 percent of what the game shows.\n"
         "open_view = " << s.open_view << "\n"
         "# Beside the pages and films that keep their own shape: black, or blurred (the\n"
         "# page itself, blurred and darker).\n"
         "beside_pages = " << (s.beside_pages == Settings::BesidePages::Blurred ? "blurred" : "black") << "\n"
         "# The HUD's corners: original (where the game puts them) or custom (moved,\n"
         "# their size kept, to the insets below: 0-25 percent of the picture from\n"
         "# its edges, 0 against them).\n"
         "hud_placement = " << (s.hud_placement == Settings::HudPlacement::Custom ? "custom" : "original") << "\n"
         "hud_inset_x = " << s.hud_inset_x << "\n"
         "hud_inset_y = " << s.hud_inset_y << "\n"
         "# How large the HUD's parts at the sides and in the corners are: 50-150 percent\n"
         "# of the game's own size.\n"
         "hud_size = " << s.hud_size << "\n";
    o << "# The graphics card that draws, by its name as the settings menu lists it; empty:\n"
         "# the best one. From the next start.\n"
         "graphics_card = " << write_string(s.graphics_card) << "\n";
    kept("display");
    o << "\n[controls]\n"
         "# The controllers' rumble: on or off.\n"
         "rumble = " << on(s.rumble) << "\n"
         "# The rumble's strength: 0-100 percent of what the game asks for.\n"
         "rumble_strength = " << s.rumble_strength << "\n"
         "# How much of each stick's travel from the centre reads as the centre,\n"
         "# 0-50 percent (the rest stretched over the whole range); 0: the game's own only.\n"
         "stick_deadzone = " << s.stick_deadzone << "\n"
         "# How fast the sticks answer: 100 as they are, up to 200 sooner, down to 50\n"
         "# later (finer steering). Pushed fully they always read fully.\n"
         "stick_sensitivity = " << s.stick_sensitivity << "\n"
         "# How fast a stick moves the mouse's pointer, 10-400 percent.\n"
         "pointer_speed = " << s.pointer_speed << "\n"
         "# The game's pointer: 1 as large as the picture has it, 2 to 4 that many times larger.\n"
         "pointer_size = " << s.pointer_size << "\n"
         "# on: the mouse's pointer can't leave the window while the game plays.\n"
         "hold_pointer = " << on(s.hold_pointer) << "\n"
         "# on: a control of the controller's that is left at its default below presses what\n"
         "# the scene has for it (the pause, the zoom, the run).\n"
         "scene_buttons = " << on(s.scene_buttons) << "\n"
         "# on: at sea and in ship battles the left stick is the helm: pushed half way\n"
         "# the ship turns gently, as no key turns it\n"
         "stick_helm = " << on(s.stick_helm) << "\n"
         "# on: 1 to 9 are the number pad wherever the game is played, and so are Q W E, A S D and\n"
         "# Z X C in duels, dances and towns to sneak through, for a keyboard without one.\n"
         "letter_keypad = " << on(s.letter_keypad) << "\n"
         "# on: in full screen the mouse's pointer stays on the game's screen while it is played.\n"
         "keep_pointer = " << on(s.keep_pointer) << "\n"
         "# on: the left mouse button held at sea, or a finger, has the ship follow it, and in a town\n"
         "# to sneak through the captain walks to it.\n"
         "follow_pointer = " << on(s.follow_pointer) << "\n"
         "# on: in menus the mouse's wheel goes up and down.\n"
         "wheel_chooses = " << on(s.wheel_chooses) << "\n"
         "# on: one press starts a turn of the helm or a run, and the next ends it.\n"
         "taps_hold = " << on(s.taps_hold) << "\n"
         "# on: a controller's button held strikes or fires again and again.\n"
         "strike_again = " << on(s.strike_again) << "\n"
         "# A key or mouse button pressed again sooner than this isn't a press, for keys that\n"
         "# chatter and hands that tremble: 0-500 milliseconds.\n"
         "key_bounce = " << s.key_bounce << "\n"
         "# Windows, on: Sticky Keys, Filter Keys and Toggle Keys don't ask to be turned on by\n"
         "# Shift or Num Lock while the game is played. Put back as the game closes or is left.\n"
         "quiet_sticky = " << on(s.quiet_sticky) << "\n"
         "# on: the Windows key doesn't leave the game while it is played (Alt+Tab does).\n"
         "keep_system_keys = " << on(s.keep_system_keys) << "\n"
         "# What the keys or the controller's buttons do, over the picture: off, start (for a\n"
         "# while as each part of the game begins) or always.\n"
         "key_help = " << kKeyHelps[size_t(s.key_help)] << "\n"
         "# How far a trigger is pressed for a press, 10-90 percent of its way.\n"
         "trigger_point = " << s.trigger_point << "\n"
         "# on: while Back is held at sea, A is back to the ship, X the quick save, Y the quick\n"
         "# load and B the quest log.\n"
         "back_layer = " << on(s.back_layer) << "\n"
         "# A controller turned in the hand moves the mouse's pointer: off, screens (in menus\n"
         "# and battles on land) or always. And on: a controller or a phone tilted steers the ship.\n"
         "gyro = " << kGyros[size_t(s.gyro)] << "\n"
         "tilt_steers = " << on(s.tilt_steers) << "\n"
         "# on: the controller also rumbles with the game's loud sounds.\n"
         "rumble_more = " << on(s.rumble_more) << "\n"
         "# on: the controls on the screen are fainter while nobody touches them.\n"
         "touch_idle_fades = " << on(s.touch_idle_fades) << "\n"
         "# on: the game pauses, with the settings menu up, when another window takes\n"
         "# the focus or the controller in use goes.\n"
         "auto_pause = " << on(s.auto_pause) << "\n"
         "# on: the same once the computer is awake again after it slept.\n"
         "pause_asleep = " << on(s.pause_asleep) << "\n"
         "# The keyboard drawn on the screen for a captain's or a ship's name: automatic (with\n"
         "# a controller, and where the system has none to show), always, or never.\n"
         "name_keyboard = " << kNameKeyboards[size_t(s.name_keyboard)] << "\n"
         "# The controller drawn on the screen, for fingers: auto (on a phone or tablet,\n"
         "# once it is touched with no controller connected), always, or off. Its size,\n"
         "# 50-150 percent, how solid it is, 10-100, and on: its sides swapped.\n"
         "touch_controls = " << kTouch[size_t(s.touch)] << "\n"
         "touch_size = " << s.touch_size << "\n"
         "touch_opacity = " << s.touch_opacity << "\n"
         "touch_left_handed = " << on(s.touch_left_handed) << "\n"
         "# Its buttons put elsewhere (the menu's \"Move the buttons\"): face, left_trigger,\n"
         "# right_trigger, left_shoulder, right_shoulder or pad, each with how far in and up;\n"
         "# empty: none.\n"
         "touch_moved = " << touch_moves_text(s.touch_moved) << "\n"
         "# Android, on or off: the phone's own motor plays the rumble while no controller\n"
         "# is connected; and it ticks under each button pressed on the screen.\n"
         "phone_rumble = " << on(s.phone_rumble) << "\n"
         "touch_feel = " << on(s.touch_feel) << "\n"
         "# What each of the controller's controls presses in the game: keys by SDL's names\n"
         "# (\"Keypad 8\", \"Space\"), Mouse left, Mouse right, Mouse middle, Mouse button 4,\n"
         "# Mouse button 5, Wheel up, Wheel down, or Pointer up, down, left or right (the\n"
         "# mouse's pointer moved); several separated by commas, empty for none. The keyboard\n"
         "# and the mouse themselves play as in the original game.\n";
    for (uint32_t c = 0; c < kControlCount; ++c) {
        o << control_name(Control(c)) << " = ";
        for (size_t k = 0; k < s.keys[c].size(); ++k) o << (k ? ", " : "") << write_string(s.keys[c][k]);
        o << "\n";
    }
    o << "# The same for buttons only some controllers have.\n";
    for (size_t k = 0; k < std::size(s.extra_keys); ++k) {
        o << pad_input_name(Control(kExtraPaddle1 + k)) << "_keys = ";
        for (size_t n = 0; n < s.extra_keys[k].size(); ++n) o << (n ? ", " : "") << write_string(s.extra_keys[k][n]);
        o << "\n";
    }
    o << "# The controllers' button (or stick direction, or trigger) for each control:\n"
         "# one of the names above (the controller's own, in the Xbox layout), or none, or a\n"
         "# button only some controllers have: paddle1 to paddle4, touchpad, misc (share).\n";
    for (uint32_t c = 0; c < kControlCount; ++c)
        o << "pad_" << control_name(Control(c)) << " = " << pad_input_name(s.pad[c]) << "\n";
    kept("controls");
    o << "\n[keyboard]\n"
         "# Keys of your own for what is done in each part of the game, beside the game's:\n"
         "# the names of keys or of the mouse's buttons and wheel as above, several separated by\n"
         "# commas; empty: none.\n";
    for (const SceneAction& action : kSceneActions) {
        o << action.name << " = ";
        if (const auto at = s.own_keys.find(action.name); at != s.own_keys.end())
            for (size_t k = 0; k < at->second.size(); ++k) o << (k ? ", " : "") << write_string(at->second[k]);
        o << "\n";
    }
    kept("keyboard");
    o << "\n[sound]\n"
         "# 0-200; above 100: louder than the game.\n"
         "volume = " << s.volume << "\n"
         "# on: no sound at all; the volume stays as it is.\n"
         "muted = " << on(s.muted) << "\n"
         "# What turns that on and off in play: a key, by its name (\"M\"), and a button only\n"
         "# some controllers have: misc1 (share), touchpad, paddle1 to paddle4, or leftstick or\n"
         "# rightstick (the sticks pressed in). Empty: none.\n"
         "mute_key = " << write_string(s.mute_key) << "\n"
         "mute_button = " << s.mute_button << "\n"
         "# on: quiet sounds louder and loud ones quieter, for the evening.\n"
         "night_mode = " << on(s.night_mode) << "\n"
         "# on: when the scene changes, its music fades out; the game breaks it off.\n"
         "soft_music = " << on(s.soft_music) << "\n"
         "# on: music that comes again goes on where it was left; in the game it begins anew.\n"
         "music_goes_on = " << on(s.music_goes_on) << "\n"
         "# on: the ports' pieces of music are all as loud as each other.\n"
         "music_even = " << on(s.music_even) << "\n"
         "# Music at sea, where the game has none: off, ports (the pieces the game has for its\n"
         "# ports) or own (the .mp3, .flac and .wav files in the folder \"music\" beside this file).\n"
         "sea_music = " << kSeaMusic[size_t(s.sea_music)] << "\n"
         "# Sounds of a kind beside the others, 0-200 percent: voices, the surroundings (the sea,\n"
         "# the wind, crowds), signals (menus, buttons) and films.\n"
         "voices_volume = " << s.voices_volume << "\n"
         "surroundings_volume = " << s.around_volume << "\n"
         "signals_volume = " << s.signs_volume << "\n"
         "films_volume = " << s.films_volume << "\n"
         "# Low and high notes louder or quieter, -12 to 12 decibels.\n"
         "bass = " << s.bass << "\n"
         "treble = " << s.treble << "\n"
         "# on: left and right the other way round.\n"
         "swap_sides = " << on(s.swap_sides) << "\n"
         "# Keys that make the sound louder and quieter in play, by their names. Empty: none.\n"
         "louder_key = " << write_string(s.louder_key) << "\n"
         "quieter_key = " << write_string(s.quieter_key) << "\n"
         "# Silent while another window has the focus: on or off.\n"
         "mute_unfocused = " << on(s.mute_unfocused) << "\n"
         "# on: both sides play the same (for one ear, or a single speaker).\n"
         "mono = " << on(s.mono) << "\n"
         "# on, for headphones: a little of each side is heard on the other too, as from speakers.\n"
         "headphones = " << on(s.headphones) << "\n"
         "# How long a film's pictures wait for its sound, 0-500 milliseconds: for a wireless\n"
         "# headset or a television whose sound comes late.\n"
         "film_delay = " << s.film_delay << "\n"
         "# -100 (the left side alone) to 100 (the right side alone).\n"
         "balance = " << s.balance << "\n"
         "# How much sound is kept queued ahead of the device, 20-200 milliseconds:\n"
         "# less is closer to the picture, too little for the computer makes gaps.\n"
         "latency = " << s.sound_latency << "\n"
         "# The playback device, by its name as the settings menu lists it; empty: the\n"
         "# system's default, followed when that changes.\n"
         "device = " << write_string(s.sound_device) << "\n";
    kept("sound");
    o << "\n[game]\n"
         "# The game's own language: original (as it is installed), english, german, french,\n"
         "# spanish or italian, where this copy of the game has it. From the next start.\n"
         "language = " << (s.language >= 1 && s.language <= std::size(kMenuLanguages) ? kMenuLanguages[s.language - 1] : "original") << "\n";
    kept("game");
    const Settings::Play& play = s.play;
    o << "\n[play]\n"
         "# How fast each part of the game goes, in percent: 25 to 400.\n"
         "sailing_speed = " << play.sail_speed << "\n"
         "sea_battle_speed = " << play.battle_speed << "\n"
         "duel_speed = " << play.duel_speed << "\n"
         "land_battle_speed = " << play.land_speed << "\n"
         "sneaking_speed = " << play.sneak_speed << "\n"
         "# Sailing at the game's own speed, if faster, while another ship is near.\n"
         "slow_near_ships = " << on(play.slow_near_ships) << "\n"
         "# A key that makes these three times as fast while it is held, and one that pauses\n"
         "# the game. Empty: none.\n"
         "hurry_key = " << write_string(play.hurry_key) << "\n"
         "pause_key = " << write_string(play.pause_key) << "\n"
         "# The difficulty of each part: career, or 0 (Apprentice) to 4 (Swashbuckler).\n"
         "sea_battle_level = " << level_text(play.battle_level) << "\n"
         "duel_level = " << level_text(play.duel_level) << "\n"
         "land_battle_level = " << level_text(play.land_level) << "\n"
         "sneaking_level = " << level_text(play.sneak_level) << "\n"
         "dance_level = " << level_text(play.dance_level) << "\n"
         "# The films: all, story (without the makers' at the start) or none.\n"
         "films = " << kFilms[size_t(play.films)] << "\n"
         "# Saved by itself in slots 13 to 15: as a port is left, and after so many minutes at\n"
         "# sea (0: not, to 60). Saves of your own there are left alone.\n"
         "autosave_ports = " << on(play.autosave_ports) << "\n"
         "autosave_minutes = " << play.autosave_minutes << "\n"
         "autosave_quit = " << on(play.autosave_quit) << "\n"
         "# At sea, the crew's mood, their gold and how well the ship uses the wind.\n"
         "status_line = " << on(play.status) << "\n"
         "# Warnings: food for fewer months than this (0: none, to 12), and a crew less happy than before.\n"
         "warn_food = " << play.warn_food << "\n"
         "warn_mood = " << on(play.warn_mood) << "\n"
         "# At each month's end, the game's own message about the food, which it never showed.\n"
         "tell_food = " << on(play.tell_food) << "\n"
         "# How long a message at sea stays, in percent: 100 to 250.\n"
         "message_time = " << play.message_time << "\n"
         "# Dolphins far out and parrots near land, which the game has and never lets come.\n"
         "sea_life = " << on(play.sea_life) << "\n"
         "# Dances: the steps shown at any difficulty, this step and the next in large letters, and\n"
         "# whether a step pressed before its beat counts.\n"
         "dance_steps = " << on(play.dance_steps) << "\n"
         "dance_words = " << on(play.dance_words) << "\n"
         "dance_early = " << on(play.dance_early) << "\n"
         "# Duels: what answers the opponent's move, in large letters.\n"
         "duel_hints = " << on(play.duel_hints) << "\n"
         "# A battle at sea: my guns and the wind, the enemy's ship, the two crews, and how near the battle is to its end.\n"
         "battle_guns_line = " << on(play.battle_mine) << "\n"
         "battle_enemy_line = " << on(play.battle_foe) << "\n"
         "battle_boarding_line = " << on(play.battle_odds) << "\n"
         "battle_away_line = " << on(play.battle_away) << "\n"
         "# A broadside ordered too early is fired once the guns are loaded.\n"
         "fire_waits = " << on(play.fire_waits) << "\n"
         "# With no ship in reach of a gun, in percent of the battle's speed: 100 to 400.\n"
         "chase_speed = " << play.chase_speed << "\n"
         "# A battle on land: my companies, whom the chosen one aims at, and the speed of the enemy's turn (100 to 400).\n"
         "land_units = " << on(play.land_units) << "\n"
         "land_target = " << on(play.land_target) << "\n"
         "enemy_turn_speed = " << play.enemy_turn_speed << "\n"
         "# The key that gives a battle on land up has to be pressed twice.\n"
         "ask_withdraw = " << on(play.ask_withdraw) << "\n"
         "# A town at night: who has noticed me, and the nearest guard.\n"
         "sneaking_line = " << on(play.sneak_line) << "\n"
         "# At sea: the ship I could attack, and whether her nation is a friend.\n"
         "tell_ship = " << on(play.tell_ship) << "\n"
         "# Battles, duels and towns at night begin once a key is pressed.\n"
         "wait_start = " << on(play.wait_start) << "\n"
         "# The controller tells of loaded guns, a guard that looks and a blow that comes.\n"
         "rumble_cues = " << on(play.rumble_cues) << "\n"
         "# How many steps of a dance were right.\n"
         "dance_count = " << on(play.dance_count) << "\n"
         "# The views before and after duels and dances pass in a moment.\n"
         "quick_scenes = " << on(play.quick_scenes) << "\n"
         "# At sea, Shift+L and Shift+A load a save only when pressed twice.\n"
         "ask_load = " << on(play.ask_load) << "\n"
         "# A question that comes up in play takes no key or click in its first half second.\n"
         "calm_questions = " << on(play.calm_questions) << "\n"
         "# The game's small writing larger.\n"
         "large_text = " << on(play.large_text) << "\n"
         "# Faults of the original game's rules put right: a crew is at its happiest right after the\n"
         "# plunder is divided, and an escort carries half the gold of the ship it guards.\n"
         "glad_crew = " << on(play.glad_crew) << "\n"
         "escort_gold = " << on(play.escort_gold) << "\n"
         "# The last career's difficulty, skill and time are chosen on a new one's page.\n"
         "keep_career = " << on(play.keep_career) << "\n"
         "# With a course set in the menu: near its port no faster than the game's own speed.\n"
         "slow_near_course = " << on(play.slow_near_course) << "\n"
         "# More warnings: a hull or sails half gone, too few hands for the fleet, and so many\n"
         "# months since the plunder was divided (0: none, to 60).\n"
         "warn_damage = " << on(play.warn_damage) << "\n"
         "warn_hands = " << on(play.warn_hands) << "\n"
         "warn_undivided = " << play.warn_undivided << "\n"
         "# Told near a port where somebody sought was last seen.\n"
         "tell_people = " << on(play.tell_people) << "\n"
         "# At the merchant's: what the ports you know pay, and a key that sells or buys all of\n"
         "# the good under the pointer. Empty: none.\n"
         "trade_hint = " << on(play.trade_hint) << "\n"
         "trade_key = " << write_string(play.trade_key) << "\n"
         "# There, Shift with the left and right arrow keys trades ten at a time.\n"
         "trade_tens = " << on(play.trade_tens) << "\n"
         "# Of a tavern's men who want to join: all, needed (no more than the fleet needs) or\n"
         "# room (no more than it has room for).\n"
         "hire_most = " << kHire[size_t(play.hire_most)] << "\n"
         "# A port is left by Escape only when it is pressed twice.\n"
         "ask_leave = " << on(play.ask_leave) << "\n"
         "# The game's own Load and Save pages also tell your own name of a save, your note and\n"
         "# when it was written.\n"
         "save_names = " << on(play.save_names) << "\n"
         "# The menu's Captain page also shows what your captain can't know.\n"
         "know_all = " << on(play.know_all) << "\n";
    kept("play");
    const Settings::Access& access = s.access;
    o << "\n[access]\n"
         "# Read aloud by the system's voice: the game's stories, questions and answers; what\n"
         "# of its writing the resting pointer is on; and this\n"
         "# program's notices. Its speed (-10 to 10) and loudness (0-100), and the game quieter then.\n"
         "read_game = " << on(access.read_game) << "\n"
         "read_pointed = " << on(access.read_pointed) << "\n"
         "read_notices = " << on(access.read_notices) << "\n"
         "read_speed = " << access.read_speed << "\n"
         "read_volume = " << access.read_volume << "\n"
         "read_quiets_game = " << on(access.read_quiets) << "\n"
         "# Keys, by their names, that read the last text again, say where the ship is, and show\n"
         "# where the pointer is. Empty: none.\n"
         "again_key = " << write_string(access.again_key) << "\n"
         "where_key = " << write_string(access.where_key) << "\n"
         "find_key = " << write_string(access.find_key) << "\n"
         "# on: what is heard in words, on the side it comes from; the dance's beat to see.\n"
         "captions = " << on(access.captions) << "\n"
         "show_beat = " << on(access.beat) << "\n"
         "# on: notes for the dance's next step and the opponent's move in a duel; and at sea from\n"
         "# where the port of the course lies.\n"
         "step_notes = " << on(access.tones) << "\n"
         "course_notes = " << on(access.beacon) << "\n"
         "# on: a large compass at sea; a dark edge around the game's writing.\n"
         "compass = " << on(access.compass) << "\n"
         "dark_edge = " << on(access.dark_edge) << "\n"
         "# The pointer in one strong colour: off, yellow, green or pink.\n"
         "pointer_colour = " << kPointers[size_t(access.pointer)] << "\n"
         "# This program's signs over the game, 100-250 percent, and how long its notices stay,\n"
         "# 100-400 percent.\n"
         "sign_size = " << access.sign_size << "\n"
         "sign_time = " << access.sign_time << "\n"
         "# A pointer that rests so many milliseconds clicks: 0 (never), or 300 to 5000.\n"
         "rest_clicks = " << access.dwell << "\n"
         "# on: the pointer held in the top left corner opens the menu.\n"
         "corner_menu = " << on(access.corner_menu) << "\n";
    kept("access");
    const Settings::Pictures& pics = s.pictures;
    o << "\n[pictures]\n"
         "# Screenshots and photos as JPEG files, and how good those are (50 to 100); films too.\n"
         "jpeg = " << on(pics.jpeg) << "\n"
         "quality = " << pics.quality << "\n"
         "# The captain, the place and the date in the files' names.\n"
         "names = " << on(pics.names) << "\n"
         "# A copy of each goes to the clipboard.\n"
         "clipboard = " << on(pics.clipboard) << "\n"
         "# A picture by itself as something great is done.\n"
         "moments = " << on(pics.moments) << "\n"
         "# The photo mode: its key by its name (\"P\"; \"\" for none), its photos' size (1, 2, 4 or 8 times\n"
         "# the game's picture), the line under them, and lines to compose by.\n"
         "photo_key = " << write_string(pics.photo_key) << "\n"
         "photo_size = " << pics.photo_size << "\n"
         "photo_caption = " << on(pics.photo_caption) << "\n"
         "photo_thirds = " << on(pics.photo_thirds) << "\n"
         "# The last seconds of the game kept (5 to 60) for film_key to save as a film: its pictures a\n"
         "# second (15, 30 or 60), its lines (480, 720 or 1080) and its sound. record_key begins and ends one.\n"
         "film = " << on(pics.film) << "\n"
         "film_seconds = " << pics.film_seconds << "\n"
         "film_rate = " << pics.film_rate << "\n"
         "film_lines = " << pics.film_lines << "\n"
         "film_sound = " << on(pics.film_sound) << "\n"
         "film_key = " << write_string(pics.film_key) << "\n"
         "record_key = " << write_string(pics.record_key) << "\n"
         "# A goal of the menu's Captain page reached, and a record of all your careers broken, are said.\n"
         "tell_goals = " << on(pics.tell_goals) << "\n"
         "tell_records = " << on(pics.tell_records) << "\n";
    kept("pictures");
    // Sections this version doesn't have, in the order the file had them.
    std::vector<std::string_view> others;
    for (const auto& [where, line] : s.unknown)
        if (!known_section(where) && std::ranges::find(others, std::string_view(where)) == others.end()) others.push_back(where);
    for (const std::string_view section : others) {
        o << "\n[" << section << "]\n";
        kept(section);
    }
    return o.str();
}

Settings parse_settings(const std::string& text, std::vector<std::string>& warnings) {
    Settings s = default_settings();
    std::istringstream in(normalized_text(text));  // UTF-16, a byte-order mark, CR line ends
    std::string line, section;
    bool fsr3_on = false;  // antialiasing = fsr3, in fsr3_mode
    Settings::Fsr3 fsr3_mode = Settings::Fsr3::Native;
    for (int n = 1; std::getline(in, line); ++n) {
        line = trim(line.substr(0, separator(line, '#')));
        // Empty, or a whole-line comment in the other INI convention (';'),
        // which a hand edit may use: neither is a setting.
        if (line.empty() || line.front() == ';') continue;
        if (line.front() == '[') {
            // ("[display] ; the picture" was "not a setting", and what
            // followed was read in the section before.)
            const size_t end = line.find(']');
            const std::string rest = end == std::string::npos ? std::string("?") : trim(line.substr(end + 1));
            if (rest.empty() || rest.front() == ';') {
                section = lower(trim(line.substr(1, end - 1)));
                continue;
            }
        }
        const size_t eq = line.find('=');
        auto warn = [&](const std::string& why) { warnings.push_back("line " + std::to_string(n) + ": " + why + " (ignored)"); };
        if (eq == std::string::npos) {
            warn("not a setting");
            s.dropped_lines = true, ++s.dropped;
            continue;
        }
        // Names and words are read whatever their case ("Scaling = Fit", as a
        // hand edit may have it); the keyboard keys and the sound device keep theirs.
        const std::string key = lower(trim(line.substr(0, eq))), written = trim(line.substr(eq + 1));
        const bool text_value = (section == "sound" && (key == "device" || key == "mute_key")) || (section == "play" && (key == "hurry_key" || key == "pause_key" || key == "trade_key")) || (section == "display" && key == "graphics_card") || (section == "pictures" && key.ends_with("_key")) ||
                                (section == "controls" && std::ranges::any_of(std::views::iota(0u, uint32_t(kControlCount)), [&](uint32_t c) {
                                     return key == control_name(Control(c));
                                 })) || (section == "controls" && key.ends_with("_keys")) || section == "keyboard";
        const std::string v = text_value ? written : without_semicolon_comment(written), lv = lower(v);
        bool ok = true, known = true;
        // What a refused value should have been, for the warning ("0-100", "on or off").
        std::string expect;
        const auto flag = [&](bool* out) {
            expect = "on or off";
            return read_bool(v, out);
        };
        const auto number = [&](uint32_t lo, uint32_t hi, uint32_t* out) {
            expect = std::to_string(lo) + "-" + std::to_string(hi);
            return read_uint(v, lo, hi, out);
        };
        const auto key_list = [&](std::vector<std::string>* out) {
            expect = "key names separated by commas, any quotes closed";
            std::vector<std::string> keys;
            for (size_t start = 0; start < v.size();) {
                const size_t size = separator(std::string_view(v).substr(start), ',');
                std::string k;
                if (!read_string(trim(v.substr(start, size)), k)) return false;
                if (!k.empty() && std::ranges::none_of(keys, [&](const std::string& existing) { return same_key(k, existing); }))
                    keys.push_back(std::move(k));
                if (size == std::string::npos) break;
                start += size + 1;
            }
            *out = std::move(keys);
            return true;
        };
        if (section == "display") {
            if (key == "fullscreen") ok = flag(&s.fullscreen);
            else if (key == "scaling") {
                expect = "integer, fit or stretch";
                if (lv == "integer") s.scaling = Settings::Scaling::Integer;
                else if (lv == "fit") s.scaling = Settings::Scaling::Fit;
                else if (lv == "stretch") s.scaling = Settings::Scaling::Stretch;
                else ok = false;
            } else if (key == "smooth") ok = flag(&s.smooth);
            else if (key == "fsr") ok = flag(&s.fsr);
            else if (key == "sharpness") ok = number(0, 100, &s.sharpness);
            else if (key == "antialiasing") {
                expect = "off, smaa or fsr3";
                ok = lv == "smaa" || lv == "off" || lv == "fsr3";
                if (ok) s.smaa = lv == "smaa", fsr3_on = lv == "fsr3";
            } else if (key == "fsr3_frame_generation") {
                ok = flag(&s.fsr3_fg);
            } else if (key == "fsr3_mode") {
                expect = "native, quality, balanced or performance";
                ok = true;
                if (lv == "native") fsr3_mode = Settings::Fsr3::Native;
                else if (lv == "quality") fsr3_mode = Settings::Fsr3::Quality;
                else if (lv == "balanced") fsr3_mode = Settings::Fsr3::Balanced;
                else if (lv == "performance") fsr3_mode = Settings::Fsr3::Performance;
                else ok = false;
            }
            else if (key == "look") {
                expect = "plain or crt";
                if (lv == "plain") s.look = Settings::Look::Plain;
                else if (lv == "crt") s.look = Settings::Look::Crt;
                else ok = false;
            } else if (key == "scanlines") ok = number(0, 100, &s.scanlines);
            else if (key == "mask") ok = number(0, 100, &s.mask);
            else if (key == "brightness") ok = number(50, 150, &s.brightness);
            else if (key == "contrast") ok = number(50, 150, &s.contrast);
            else if (key == "gamma") ok = number(50, 200, &s.gamma);
            else if (key == "saturation") ok = number(0, 200, &s.saturation);
            else if (key == "colour_aid") {
                const auto at = std::ranges::find(kColourAids, std::string_view(lv));
                ok = at != std::end(kColourAids);
                if (ok) s.colour_aid = Settings::ColourAid(at - std::begin(kColourAids));
                expect = "off, protanopia, deuteranopia or tritanopia";
            }
            else if (key == "colour_aid_strength") ok = number(0, 100, &s.colour_aid_strength);
            else if (key == "warmth") ok = read_int(v, -100, 100, &s.warmth), expect = "-100 to 100";
            else if (key == "sepia") ok = number(0, 100, &s.sepia);
            else if (key == "sharpening") ok = number(0, 100, &s.sharpening);
            else if (key == "screenshot_large") ok = flag(&s.screenshot_large);
            else if (key == "screenshot_hud") ok = flag(&s.screenshot_hud);
            else if (key == "vsync") ok = flag(&s.vsync);
            else if (key == "frame_rate") {
                expect = "original, 60, display, unlimited, limit or under";
                if (lv == "original") s.frame_rate = Settings::FrameRate::Original;
                else if (lv == "60") s.frame_rate = Settings::FrameRate::Sixty;
                else if (lv == "display") s.frame_rate = Settings::FrameRate::Display;
                else if (lv == "unlimited") s.frame_rate = Settings::FrameRate::Unlimited;
                else if (lv == "limit") s.frame_rate = Settings::FrameRate::Limit;
                else if (lv == "under") s.frame_rate = Settings::FrameRate::Under;
                else ok = false;
            } else if (key == "frame_rate_limit") ok = number(Settings::kLeastFrameRate, Settings::kMostFrameRate, &s.frame_rate_limit);
            else if (key == "match_refresh") ok = flag(&s.match_refresh);
            else if (key == "menu_size") ok = number(75, 200, &s.menu_size);
            else if (key == "menu_language") {
                const auto at = std::ranges::find(kMenuLanguages, std::string_view(lv), [](const char* name) { return std::string_view(name); });
                ok = lv == "system" || at != std::end(kMenuLanguages);
                if (ok) s.menu_language = lv == "system" ? 0 : uint32_t(at - std::begin(kMenuLanguages)) + 1;
            }
            else if (key == "low_latency") ok = flag(&s.low_latency);
            else if (key == "performance_overlay") ok = flag(&s.performance_overlay);
            else if (key == "overlay_corner") {
                const auto at = std::ranges::find(kCorners, std::string_view(lv));
                ok = at != std::end(kCorners);
                if (ok) s.overlay_corner = Settings::Corner(at - std::begin(kCorners));
                expect = "top_left, top_right, bottom_left or bottom_right";
            }
            else if (key == "overlay_short") ok = flag(&s.overlay_short);
            else if (key == "menu_contrast") ok = flag(&s.menu_contrast);
            else if (key == "read_aloud") {
                ok = lv == "reader" || lv == "always" || lv == "never";
                if (ok) s.read_aloud = lv == "always" ? Settings::ReadAloud::Always : lv == "never" ? Settings::ReadAloud::Never : Settings::ReadAloud::WithReader;
            }
            else if (key == "spare_battery") ok = flag(&s.spare_battery);
            else if (key == "clock") {
                const auto at = std::ranges::find(kClocks, std::string_view(lv));
                ok = at != std::end(kClocks);
                if (ok) s.clock = Settings::Clock(at - std::begin(kClocks));
                expect = "off, top_left, top_right, bottom_left or bottom_right";
            }
            else if (key == "battery_way") {
                const auto at = std::ranges::find(kBatteryWays, std::string_view(lv));
                ok = at != std::end(kBatteryWays);
                if (ok) s.battery_way = Settings::BatteryWay(at - std::begin(kBatteryWays));
                expect = "60, lower or 30";
            }
            else if (key == "rest_away") ok = flag(&s.rest_away);
            else if (key == "screenshot_button") s.screenshot_button = lv;
            else if (key == "graphics_card") {
                ok = read_string(v, s.graphics_card);
                expect = "a graphics card's name, any quotes closed";
            }
            else if (key == "anisotropy") {
                uint32_t asked = 0;
                ok = read_uint(v, 1, 16, &asked) && std::has_single_bit(asked);
                if (ok) s.anisotropy = asked;
                expect = "1, 2, 4, 8 or 16";
            }
            else if (key == "corner_shade") {
                const auto at = std::ranges::find(kCornerShades, std::string_view(lv));
                ok = at != std::end(kCornerShades);
                if (ok) s.corner_shade = uint32_t(at - std::begin(kCornerShades));
                expect = "off, light or strong";
            }
            else if (key == "glow") ok = number(0, 100, &s.glow);
            else if (key == "fine_colours") ok = flag(&s.fine_colours);
            else if (key == "screen_colours") ok = flag(&s.screen_colours);
            else if (key == "enlarged_films") {
                const auto at = std::ranges::find(kEnlargedFilms, std::string_view(lv));
                ok = at != std::end(kEnlargedFilms);
                if (ok) s.films = Settings::Films(at - std::begin(kEnlargedFilms));
                expect = "original, finer or cleaner";
            }
            else if (key == "texture_levels") ok = flag(&s.texture_levels);
            else if (key == "texture_detail") {
                const auto at = std::ranges::find(kTextureDetails, std::string_view(lv));
                ok = at != std::end(kTextureDetails);
                if (ok) s.texture_detail = uint32_t(at - std::begin(kTextureDetails));
                expect = "original, sharper or sharpest";
            } else if (key == "texture_enlarging") {
                const auto at = std::ranges::find(kTextureEnlargings, std::string_view(lv));
                ok = at != std::end(kTextureEnlargings);
                if (ok) s.texture_enlarging = Settings::TextureEnlarging(at - std::begin(kTextureEnlargings));
                expect = "off, flat or all";
            }
            else if (key == "texture_packs") ok = flag(&s.texture_packs);
            else if (key == "dump_textures") ok = flag(&s.dump_textures);
            else if (key == "aspect") {
                expect = "auto or width:height from 2:5 to 6:1";
                ok = read_aspect(lv, &s.aspect_w, &s.aspect_h);
            }
            else if (key == "hud") {
                expect = "edges, middle or stretched";
                if (lv == "edges") s.hud = Settings::Hud::Edges;
                else if (lv == "middle") s.hud = Settings::Hud::Middle;
                else if (lv == "stretched") s.hud = Settings::Hud::Stretched;
                else ok = false;
            } else if (key == "beside_pages") {
                expect = "black or blurred";
                if (lv == "black") s.beside_pages = Settings::BesidePages::Black;
                else if (lv == "blurred") s.beside_pages = Settings::BesidePages::Blurred;
                else ok = false;
            } else if (key == "hud_placement") {
                expect = "original or custom";
                if (lv == "original") s.hud_placement = Settings::HudPlacement::Original;
                else if (lv == "custom") s.hud_placement = Settings::HudPlacement::Custom;
                else ok = false;
            } else if (key == "hud_inset_x") ok = number(0, 25, &s.hud_inset_x);
            else if (key == "hud_inset_y") ok = number(0, 25, &s.hud_inset_y);
            else if (key == "open_view") ok = number(100, 150, &s.open_view);
            else if (key == "hud_size") ok = number(50, 150, &s.hud_size);
            else if (key == "resolution") {
                ok = lv == "auto" ? (s.resolution = 0, true) : number(1, 4, &s.resolution);
                expect = "auto or 1-4";
            } else ok = known = false;
        } else if (section == "controls") {
            if (key == "rumble") {
                ok = flag(&s.rumble);
            } else if (key == "rumble_strength") {
                ok = number(0, 100, &s.rumble_strength);
            } else if (key == "stick_deadzone") {
                ok = number(0, 50, &s.stick_deadzone);
            } else if (key == "stick_sensitivity") {
                ok = number(50, 200, &s.stick_sensitivity);
            } else if (key == "pointer_speed") {
                ok = number(10, 400, &s.pointer_speed);
            } else if (key == "pointer_size") {
                ok = number(1, 4, &s.pointer_size);
            } else if (key == "hold_pointer") {
                ok = flag(&s.hold_pointer);
            } else if (key == "scene_buttons") {
                ok = flag(&s.scene_buttons);
            } else if (key == "stick_helm") {
                ok = flag(&s.stick_helm);
            } else if (key == "letter_keypad") {
                ok = flag(&s.letter_keypad);
            } else if (key == "keep_pointer") {
                ok = flag(&s.keep_pointer);
            } else if (key == "follow_pointer") {
                ok = flag(&s.follow_pointer);
            } else if (key == "wheel_chooses") {
                ok = flag(&s.wheel_chooses);
            } else if (key == "taps_hold") {
                ok = flag(&s.taps_hold);
            } else if (key == "strike_again") {
                ok = flag(&s.strike_again);
            } else if (key == "key_bounce") {
                ok = number(0, 500, &s.key_bounce);
            } else if (key == "quiet_sticky") {
                ok = flag(&s.quiet_sticky);
            } else if (key == "keep_system_keys") {
                ok = flag(&s.keep_system_keys);
            } else if (key == "key_help") {
                const auto at = std::ranges::find(kKeyHelps, std::string_view(lv));
                ok = at != std::end(kKeyHelps);
                if (ok) s.key_help = Settings::KeyHelp(at - std::begin(kKeyHelps));
                expect = "off, start or always";
            } else if (key == "trigger_point") {
                ok = number(10, 90, &s.trigger_point);
            } else if (key == "back_layer") {
                ok = flag(&s.back_layer);
            } else if (key == "gyro") {
                const auto at = std::ranges::find(kGyros, std::string_view(lv));
                ok = at != std::end(kGyros);
                if (ok) s.gyro = Settings::Gyro(at - std::begin(kGyros));
                expect = "off, screens or always";
            } else if (key == "tilt_steers") {
                ok = flag(&s.tilt_steers);
            } else if (key == "rumble_more") {
                ok = flag(&s.rumble_more);
            } else if (key == "touch_idle_fades") {
                ok = flag(&s.touch_idle_fades);
            } else if (key == "auto_pause") {
                ok = flag(&s.auto_pause);
            } else if (key == "pause_asleep") {
                ok = flag(&s.pause_asleep);
            } else if (key == "name_keyboard") {
                const auto at = std::ranges::find(kNameKeyboards, std::string_view(lv));
                ok = at != std::end(kNameKeyboards);
                if (ok) s.name_keyboard = Settings::NameKeyboard(at - std::begin(kNameKeyboards));
                expect = "automatic, always or never";
            } else if (key == "touch_controls") {
                const auto at = std::ranges::find(kTouch, std::string_view(lv));
                ok = at != std::end(kTouch);
                if (ok) s.touch = Settings::Touch(at - std::begin(kTouch));
                expect = "auto, always or off";
            } else if (key == "touch_size") {
                ok = number(50, 150, &s.touch_size);
            } else if (key == "touch_opacity") {
                ok = number(10, 100, &s.touch_opacity);
            } else if (key == "touch_left_handed") {
                ok = flag(&s.touch_left_handed);
            } else if (key == "touch_moved") {
                ok = read_touch_moves(lv, &s.touch_moved);
                expect = "the parts moved (face, left_trigger, right_trigger, left_shoulder, right_shoulder, pad), each with two numbers";
            } else if (key == "phone_rumble") {
                ok = flag(&s.phone_rumble);
            } else if (key == "touch_feel") {
                ok = flag(&s.touch_feel);
            } else if (key.starts_with("pad_")) {
                const auto control_named = [](std::string_view name) {
                    uint32_t c = 0;
                    while (c < kControlCount && name != control_name(Control(c))) ++c;
                    return c;
                };
                const uint32_t c = control_named(std::string_view(key).substr(4));
                uint32_t from = 0;  // (kControlCount's own name is none)
                while (from < kPadInputCount && lv != pad_input_name(Control(from))) ++from;
                known = c < kControlCount;
                expect = "a control's name (as in the key lines), paddle1-4, touchpad, misc or none";
                ok = known && from < kPadInputCount;
                if (ok) s.pad[c] = Control(from);
            } else if (key.ends_with("_keys")) {
                size_t k = 0;
                while (k < std::size(s.extra_keys) && key != std::string(pad_input_name(Control(kExtraPaddle1 + k))) + "_keys") ++k;
                known = k < std::size(s.extra_keys);
                ok = known && key_list(&s.extra_keys[k]);
            } else {
                uint32_t c = 0;
                while (c < kControlCount && key != control_name(Control(c))) ++c;
                known = c < kControlCount;
                ok = known && key_list(&s.keys[c]);
            }
        } else if (section == "keyboard") {
            const SceneAction* const action = scene_action(key);
            std::vector<std::string> keys;
            known = action != nullptr;
            ok = known && key_list(&keys);
            if (ok && !keys.empty()) s.own_keys[action->name] = std::move(keys);
        } else if (section == "sound") {
            if (key == "volume") ok = number(0, 200, &s.volume);
            else if (key == "mute_unfocused") ok = flag(&s.mute_unfocused);
            else if (key == "mono") ok = flag(&s.mono);
            else if (key == "headphones") ok = flag(&s.headphones);
            else if (key == "film_delay") ok = number(0, 500, &s.film_delay);
            else if (key == "muted") ok = flag(&s.muted);
            else if (key == "mute_key") ok = read_string(v, s.mute_key), expect = "a key's name, any quotes closed";
            else if (key == "mute_button") s.mute_button = lv, ok = true;
            else if (key == "night_mode") ok = flag(&s.night_mode);
            else if (key == "soft_music") ok = flag(&s.soft_music);
            else if (key == "music_goes_on") ok = flag(&s.music_goes_on);
            else if (key == "music_even") ok = flag(&s.music_even);
            else if (key == "sea_music") {
                const auto at = std::ranges::find(kSeaMusic, std::string_view(lv));
                if ((ok = at != std::end(kSeaMusic))) s.sea_music = Settings::SeaMusic(at - std::begin(kSeaMusic));
                expect = "off, ports or own";
            }
            else if (key == "voices_volume") ok = number(0, 200, &s.voices_volume);
            else if (key == "surroundings_volume") ok = number(0, 200, &s.around_volume);
            else if (key == "signals_volume") ok = number(0, 200, &s.signs_volume);
            else if (key == "films_volume") ok = number(0, 200, &s.films_volume);
            else if (key == "bass") ok = read_int(v, -12, 12, &s.bass), expect = "-12 to 12";
            else if (key == "treble") ok = read_int(v, -12, 12, &s.treble), expect = "-12 to 12";
            else if (key == "swap_sides") ok = flag(&s.swap_sides);
            else if (key == "louder_key") ok = read_string(v, s.louder_key), expect = "a key's name, any quotes closed";
            else if (key == "quieter_key") ok = read_string(v, s.quieter_key), expect = "a key's name, any quotes closed";
            else if (key == "balance") ok = read_int(v, -100, 100, &s.balance), expect = "-100 to 100";
            else if (key == "latency") ok = number(20, 200, &s.sound_latency);
            else if (key == "channels") {  // (of files from before: the game's sound is stereo, and nothing followed it)
            } else if (key == "device") {
                ok = read_string(v, s.sound_device);
                expect = "a device's name, any quotes closed";
            }
            else ok = known = false;
        } else if (section == "game") {
            if (key == "language") {
                const auto at = std::ranges::find(kMenuLanguages, std::string_view(lv), [](const char* name) { return std::string_view(name); });
                ok = lv == "original" || at != std::end(kMenuLanguages);
                if (ok) s.language = lv == "original" ? 0 : uint32_t(at - std::begin(kMenuLanguages)) + 1;
                expect = "original, english, german, french, spanish or italian";
            }
            else ok = known = false;
        } else if (section == "play") {
            Settings::Play& play = s.play;
            const auto speed = [&](uint32_t* out) { return number(Settings::Play::kSlowest, Settings::Play::kFastest, out); };
            const auto level = [&](int32_t* out) {
                expect = "career, or 0 to 4";
                return lv == "career" ? (*out = -1, true) : read_int(v, 0, 4, out);
            };
            if (key == "sailing_speed") ok = speed(&play.sail_speed);
            else if (key == "sea_battle_speed") ok = speed(&play.battle_speed);
            else if (key == "duel_speed") ok = speed(&play.duel_speed);
            else if (key == "land_battle_speed") ok = speed(&play.land_speed);
            else if (key == "sneaking_speed") ok = speed(&play.sneak_speed);
            else if (key == "slow_near_ships") ok = flag(&play.slow_near_ships);
            else if (key == "hurry_key") ok = read_string(v, play.hurry_key), expect = "a key's name, any quotes closed";
            else if (key == "pause_key") ok = read_string(v, play.pause_key), expect = "a key's name, any quotes closed";
            else if (key == "sea_battle_level") ok = level(&play.battle_level);
            else if (key == "duel_level") ok = level(&play.duel_level);
            else if (key == "land_battle_level") ok = level(&play.land_level);
            else if (key == "sneaking_level") ok = level(&play.sneak_level);
            else if (key == "dance_level") ok = level(&play.dance_level);
            else if (key == "films") {
                const auto at = std::ranges::find(kFilms, std::string_view(lv));
                if ((ok = at != std::end(kFilms))) play.films = Settings::Play::Films(at - std::begin(kFilms));
                expect = "all, story or none";
            }
            else if (key == "autosave_ports") ok = flag(&play.autosave_ports);
            else if (key == "autosave_minutes") ok = number(0, 60, &play.autosave_minutes);
            else if (key == "autosave_quit") ok = flag(&play.autosave_quit);
            else if (key == "status_line") ok = flag(&play.status);
            else if (key == "warn_food") ok = number(0, 12, &play.warn_food);
            else if (key == "tell_food") ok = flag(&play.tell_food);
            else if (key == "warn_mood") ok = flag(&play.warn_mood);
            else if (key == "message_time") ok = number(100, 250, &play.message_time);
            else if (key == "sea_life") ok = flag(&play.sea_life);
            else if (key == "dance_steps") ok = flag(&play.dance_steps);
            else if (key == "dance_words") ok = flag(&play.dance_words);
            else if (key == "dance_early") ok = flag(&play.dance_early);
            else if (key == "duel_hints") ok = flag(&play.duel_hints);
            else if (key == "battle_guns_line") ok = flag(&play.battle_mine);
            else if (key == "battle_enemy_line") ok = flag(&play.battle_foe);
            else if (key == "battle_boarding_line") ok = flag(&play.battle_odds);
            else if (key == "battle_away_line") ok = flag(&play.battle_away);
            else if (key == "fire_waits") ok = flag(&play.fire_waits);
            else if (key == "chase_speed") ok = number(100, 400, &play.chase_speed);
            else if (key == "land_units") ok = flag(&play.land_units);
            else if (key == "land_target") ok = flag(&play.land_target);
            else if (key == "enemy_turn_speed") ok = number(100, 400, &play.enemy_turn_speed);
            else if (key == "ask_withdraw") ok = flag(&play.ask_withdraw);
            else if (key == "sneaking_line") ok = flag(&play.sneak_line);
            else if (key == "tell_ship") ok = flag(&play.tell_ship);
            else if (key == "wait_start") ok = flag(&play.wait_start);
            else if (key == "rumble_cues") ok = flag(&play.rumble_cues);
            else if (key == "dance_count") ok = flag(&play.dance_count);
            else if (key == "quick_scenes") ok = flag(&play.quick_scenes);
            else if (key == "ask_load") ok = flag(&play.ask_load);
            else if (key == "calm_questions") ok = flag(&play.calm_questions);
            else if (key == "large_text") ok = flag(&play.large_text);
            else if (key == "glad_crew") ok = flag(&play.glad_crew);
            else if (key == "escort_gold") ok = flag(&play.escort_gold);
            else if (key == "keep_career") ok = flag(&play.keep_career);
            else if (key == "slow_near_course") ok = flag(&play.slow_near_course);
            else if (key == "warn_damage") ok = flag(&play.warn_damage);
            else if (key == "warn_hands") ok = flag(&play.warn_hands);
            else if (key == "warn_undivided") ok = number(0, 60, &play.warn_undivided);
            else if (key == "tell_people") ok = flag(&play.tell_people);
            else if (key == "trade_hint") ok = flag(&play.trade_hint);
            else if (key == "trade_key") ok = read_string(v, play.trade_key), expect = "a key's name, any quotes closed";
            else if (key == "trade_tens") ok = flag(&play.trade_tens);
            else if (key == "ask_leave") ok = flag(&play.ask_leave);
            else if (key == "save_names") ok = flag(&play.save_names);
            else if (key == "hire_most") {
                const auto which = std::ranges::find(kHire, v);
                ok = which != std::end(kHire), expect = "all, needed or room";
                if (ok) play.hire_most = Settings::Play::Hire(which - std::begin(kHire));
            } else if (key == "know_all") ok = flag(&play.know_all);
            else ok = known = false;
        } else if (section == "access") {
            Settings::Access& access = s.access;
            const auto key_name = [&](std::string* out) { return expect = "a key's name, any quotes closed", read_string(v, *out); };
            if (key == "read_game") ok = flag(&access.read_game);
            else if (key == "read_pointed") ok = flag(&access.read_pointed);
            else if (key == "read_notices") ok = flag(&access.read_notices);
            else if (key == "read_speed") ok = read_int(v, -10, 10, &access.read_speed), expect = "-10 to 10";
            else if (key == "read_volume") ok = number(0, 100, &access.read_volume);
            else if (key == "read_quiets_game") ok = flag(&access.read_quiets);
            else if (key == "again_key") ok = key_name(&access.again_key);
            else if (key == "where_key") ok = key_name(&access.where_key);
            else if (key == "find_key") ok = key_name(&access.find_key);
            else if (key == "captions") ok = flag(&access.captions);
            else if (key == "show_beat") ok = flag(&access.beat);
            else if (key == "step_notes") ok = flag(&access.tones);
            else if (key == "course_notes") ok = flag(&access.beacon);
            else if (key == "compass") ok = flag(&access.compass);
            else if (key == "dark_edge") ok = flag(&access.dark_edge);
            else if (key == "pointer_colour") {
                const auto at = std::ranges::find(kPointers, std::string_view(lv));
                if ((ok = at != std::end(kPointers))) access.pointer = Settings::Access::Pointer(at - std::begin(kPointers));
                expect = "off, yellow, green or pink";
            }
            else if (key == "sign_size") ok = number(100, 250, &access.sign_size);
            else if (key == "sign_time") ok = number(100, 400, &access.sign_time);
            else if (key == "rest_clicks") ok = number(0, 5000, &access.dwell) && (!access.dwell || access.dwell >= 300 || (access.dwell = 0, false));
            else if (key == "corner_menu") ok = flag(&access.corner_menu);
            else ok = known = false;
        } else if (section == "pictures") {
            Settings::Pictures& pics = s.pictures;
            const auto one_of = [&](std::initializer_list<uint32_t> all, const char* said, uint32_t* out) {
                uint32_t found = 0;
                expect = said;
                return std::ranges::any_of(all, [&](uint32_t each) { return lv == std::to_string(each) && (found = each, true); }) && (*out = found, true);
            };
            if (key == "jpeg") ok = flag(&pics.jpeg);
            else if (key == "quality") ok = number(50, 100, &pics.quality);
            else if (key == "names") ok = flag(&pics.names);
            else if (key == "clipboard") ok = flag(&pics.clipboard);
            else if (key == "moments") ok = flag(&pics.moments);
            else if (key == "photo_key") ok = read_string(v, pics.photo_key), expect = "a key's name, any quotes closed";
            else if (key == "photo_size") ok = one_of({1, 2, 4, 8}, "1, 2, 4 or 8", &pics.photo_size);
            else if (key == "photo_caption") ok = flag(&pics.photo_caption);
            else if (key == "photo_thirds") ok = flag(&pics.photo_thirds);
            else if (key == "film") ok = flag(&pics.film);
            else if (key == "film_seconds") ok = number(Settings::Pictures::kShortest, Settings::Pictures::kLongest, &pics.film_seconds);
            else if (key == "film_rate") ok = one_of({15, 30, 60}, "15, 30 or 60", &pics.film_rate);
            else if (key == "film_lines") ok = one_of({480, 720, 1080}, "480, 720 or 1080", &pics.film_lines);
            else if (key == "film_sound") ok = flag(&pics.film_sound);
            else if (key == "film_key") ok = read_string(v, pics.film_key), expect = "a key's name, any quotes closed";
            else if (key == "record_key") ok = read_string(v, pics.record_key), expect = "a key's name, any quotes closed";
            else if (key == "tell_goals") ok = flag(&pics.tell_goals);
            else if (key == "tell_records") ok = flag(&pics.tell_records);
            else ok = known = false;
        } else {
            ok = known = false;
        }
        if (ok) continue;
        // A name this version doesn't know, in a section: kept to be written
        // back as it is (a newer version's setting lost nothing by a save
        // here). A value that can't be read is a known setting's: written
        // back with the setting's value in effect.
        if (!known && !section.empty()) s.unknown.emplace_back(section, line);
        else s.dropped_lines = true, ++s.dropped;
        // Said so a hand edit can be put right: a name no section has, or a
        // section no file has, or the values the setting takes.
        if (!known && section.empty()) warn("\"" + line + "\" is before any [section]");
        else if (!known && !known_section(section))
            warn("[" + section + "] isn't a section of this file, so \"" + line + "\" isn't read");
        else if (!known) warn("\"" + key + "\" isn't a setting in [" + section + "]");
        else warn("can't read \"" + line + "\"" + (expect.empty() ? std::string() : ": " + expect + " expected"));
    }
    s.fsr3 = fsr3_on ? fsr3_mode : Settings::Fsr3::Off;
    return s;
}

std::filesystem::path default_data_folder() {
    // Windows: the variable as UTF-16, so a user name outside the code page works.
    auto env = [](const char* n) -> std::filesystem::path {
#if defined(_WIN32)
        const std::wstring key(n, n + std::strlen(n));
        const wchar_t* v = _wgetenv(key.c_str());
#else
        const char* v = std::getenv(n);
#endif
        return v && *v ? std::filesystem::path(v) : std::filesystem::path();
    };
    if (const auto managed = env("QILIN_SAVE_DIR"); !managed.empty()) return managed;
#if defined(_WIN32)
    std::filesystem::path base = env("LOCALAPPDATA");
#elif defined(QILIN_IOS)
    // iPadOS and iOS: in the app's Documents (its HOME is its container),
    // which the Files app shows (On My iPad, the game), so players can see
    // and copy their saves, and backups take them.
    std::filesystem::path base = env("HOME");
    if (!base.empty()) base /= "Documents";
#elif defined(__APPLE__)
    std::filesystem::path base = env("HOME");
    if (!base.empty()) base /= "Library/Application Support";
#else
    std::filesystem::path base = env("XDG_DATA_HOME");
    if (base.empty() && !env("HOME").empty()) base = env("HOME") / ".local/share";
#endif
    if (base.empty()) base = ".";
    return base / "qilin" / "pirates";
}

std::filesystem::path settings_file(const std::filesystem::path& folder) { return folder / "pirates.ini"; }

namespace {
// The text of each settings file as last read or written here: what is
// found there instead at a save was written by someone else.
std::map<std::filesystem::path, std::string>& last_seen() {
    static std::map<std::filesystem::path, std::string> texts;
    return texts;
}
std::mutex g_seen_mutex;  // (the menu saves on the game's thread, a test may load on another)
void seen(const std::filesystem::path& path, const std::string& text) {
    const std::lock_guard lock(g_seen_mutex);
    last_seen()[path] = text;
}

// Zeros in it, or nothing but blanks: no hand edit makes the one and hardly
// any the other; a power cut before the bytes reached the disk makes both.
bool damaged_text(const std::string& text) {
    const std::string plain = normalized_text(text);
    return plain.find('\0') != std::string::npos || trim(plain).empty();
}

// A file's name for the log: its folder (the account's name in it) is said
// once at the start, and a log posted with a report shouldn't carry it twice.
std::string named(const std::filesystem::path& path) { return qilin::utf8_path(path.filename()); }
}  // namespace

bool frontend_settings(const std::string& text) {
    const std::string plain = normalized_text(text);
    return !damaged_text(text) && plain.find('#') == std::string::npos && plain.find("[controls]") == std::string::npos;
}

std::string joined_settings(const std::string& text, const std::string& over) {
    if (damaged_text(text)) return {};
    std::vector<std::string> warnings;
    return settings_text(parse_settings(normalized_text(text) + "\n" + normalized_text(over), warnings));  // (the later of two lines holds)
}

Settings load_settings(const std::filesystem::path& folder) {
    const std::filesystem::path path = settings_file(folder);
    std::string text;
    // (Waiting for a program that holds the file: one look, and a sync client busy with it at the start cost the
    // player every setting for the whole run, and the saving of any change.)
    if (!read_file_waiting(path, text)) {
        Settings defaults = default_settings();
        std::error_code ec;
        // Check the entry itself, including dangling links.
        const auto status = std::filesystem::symlink_status(path, ec);
        if (status.type() == std::filesystem::file_type::not_found) {
            std::filesystem::create_directories(folder, ec);
            if (text = settings_text(defaults); !ec && atomic_create(path, text)) {
                seen(path, text);
                defaults.first_start = true;
                return defaults;
            }
        }
        // Another process may have published its settings while this one started.
        if (!read_file_waiting(path, text)) {
            Settings unread = defaults;
            unread.unread = std::filesystem::symlink_status(path, ec).type() != std::filesystem::file_type::not_found;
            qilin::log_out("qilin_run: can't read or initialize the settings in %s; using defaults%s\n", named(path).c_str(),
                        unread.unread ? " (the file is left as it is: changes made in this run aren't saved to it)" : "");
            return unread;
        }
    }
    seen(path, text);
    // Damaged (a power cut as it was written: zeros, or nothing), every
    // setting was at its default, the keys and buttons too: the file as it
    // was at the last good start instead, the damaged one kept aside.
    std::filesystem::path good = path;
    good += ".last";
    const bool damaged = damaged_text(text);
    std::string trouble;
    if (std::string last; damaged && read_file(good, last) && !damaged_text(last)) {
        // (A second damaged file took the first one's place, with what could still be read in it.)
        const std::filesystem::path aside = keep_aside(path, ".damaged", text);
        qilin::log_out("qilin_run: %s was damaged%s; the settings of the last start are used\n", named(path).c_str(),
                    aside.empty() ? "" : (" (kept as " + named(aside) + ")").c_str());
        text = std::move(last);
        if (atomic_write(path, text)) seen(path, text);
        trouble = "The settings file was damaged: the settings of the last start are used.";
    } else if (damaged) {
        trouble = "The settings file was damaged, and there is no copy of it: what could still be read is used.";
    }
    std::vector<std::string> warnings;
    Settings s = parse_settings(text, warnings);
    s.trouble = std::move(trouble);
    for (const std::string& w : warnings) qilin::log_out("qilin_run: %s, %s\n", named(path).c_str(), w.c_str());
    // The lines that couldn't be read go when the menu next writes the file:
    // the file as it was is kept beside it, so a hand edit isn't lost.
    if (s.dropped_lines) {
        if (const std::filesystem::path backup = keep_aside(path, ".bak", text); !backup.empty())
            qilin::log_out("qilin_run: the settings file as it was is kept in %s\n", named(backup).c_str());
        if (s.trouble.empty() && s.dropped)
            s.trouble = "The settings file has " + std::to_string(s.dropped) + (s.dropped == 1 ? " line" : " lines") +
                        " that can't be read: what it says there is left at its default.";
    } else if (std::string last; !damaged && (!read_file(good, last) || last != text)) {
        atomic_write(good, text);  // (a good start's, for the next damaged one)
    }
    // A frontend that offers settings of its own (Recomp Launcher) wrote the
    // file before the game ever ran: a few lines, no comments, not all the
    // sections. The first start all the same: its players were never told how
    // to open the settings menu. Written in full, so the next one isn't.
    if (!damaged && !s.dropped_lines && frontend_settings(text)) {
        if (const std::string whole = settings_text(s); atomic_write(path, whole)) {
            seen(path, whole);
            s.first_start = true;
        }
    }
    return s;
}

std::filesystem::path set_file(const std::filesystem::path& folder, uint32_t set) {
    return folder / "settings-sets" / (std::to_string(set) + ".ini");
}
uint32_t menu_language_of(const std::filesystem::path& folder) {
    std::string text;
    std::vector<std::string> warnings;
    return read_file(settings_file(folder), text) && !damaged_text(text) ? parse_settings(text, warnings).menu_language : 0;
}
bool keep_set(const std::filesystem::path& folder, uint32_t set, const Settings& s) {
    const std::filesystem::path file = set_file(folder, set);
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    return !ec && atomic_write(file, settings_text(s));
}
std::optional<Settings> kept_set(const std::filesystem::path& folder, uint32_t set, const Settings& now) {
    std::string text;
    if (!read_file(set_file(folder, set), text) || damaged_text(text)) return std::nullopt;
    std::vector<std::string> warnings;
    Settings s = parse_settings(text, warnings);
    s.fullscreen = now.fullscreen;
    s.graphics_card = now.graphics_card;
    s.sound_device = now.sound_device;
    s.menu_language = now.menu_language;
    s.language = now.language;
    s.unknown = now.unknown;
    s.unread = now.unread;
    s.dropped_lines = false;
    return s;
}

std::vector<std::string> changed_settings(const Settings& s) {
    Settings shown = s;
    shown.sound_device.clear();
    shown.trouble.clear();
    shown.unknown.clear();
    const auto lines = [](const Settings& of) {
        std::vector<std::string> found;
        std::string section;
        std::istringstream in(settings_text(of));
        for (std::string line; std::getline(in, line);) {
            if (line.starts_with('[')) section = line;
            else if (!line.empty() && !line.starts_with('#')) found.push_back(section + line);
        }
        return found;
    };
    const std::vector<std::string> usual = lines(default_settings());
    std::vector<std::string> changed;
    for (const std::string& line : lines(shown))
        if (std::ranges::find(usual, line) == usual.end()) changed.push_back(line.substr(line.find(']') + 1));
    return changed;
}

bool save_settings(const std::filesystem::path& folder, const Settings& s) {
    // The defaults in place of a file that couldn't be read: written, they
    // replaced the player's settings (the menu saves as it closes, F3 and
    // F11 at once).
    if (s.unread) return false;
    const std::filesystem::path file = settings_file(folder);
    const std::string text = settings_text(s);
    if (std::string there; read_file_waiting(file, there)) {
        // Nothing changed: not written again each time the menu closes (a
        // synced folder sent it anew, and a read-only file was reported as
        // unsaved with nothing to save).
        if (there == text) {
            seen(file, text);
            return true;
        }
        // Changed by someone else since it was read: a player editing the
        // file with the game open lost the edit, without a word, at the next
        // F3 or visit to the menu. It is kept beside it.
        bool edited = false;
        {
            const std::lock_guard lock(g_seen_mutex);
            const auto at = last_seen().find(file);
            edited = at != last_seen().end() && at->second != there;
        }
        if (edited) {
            std::filesystem::path aside = file;
            aside += ".edited";
            if (atomic_write(aside, there))
                qilin::log_out("qilin_run: %s was changed while the game ran; that copy is kept as %s\n", named(file).c_str(), named(aside).c_str());
        }
    }
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    if (ec) return false;
    // A settings file that is a link (to a copy kept in a synced or shared
    // folder) is written where it points: replacing the link itself with a
    // file cut the player's copy off without a word.
    std::filesystem::path path = file;
    if (std::filesystem::is_symlink(std::filesystem::symlink_status(path, ec)) && !ec) {
        const std::filesystem::path target = std::filesystem::canonical(path, ec);
        if (!ec) path = target;
    }
    // Replaced whole through a checked, synced temporary (file_store.hpp): a
    // full disk or a crash leaves the settings that were there.
    if (!atomic_write(path, text)) return false;
    seen(file, text);
    return true;
}

}  // namespace qilin::platform
