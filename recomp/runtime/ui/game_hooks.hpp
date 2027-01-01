// What the settings menu needs the game for, in one place: the host gives a
// function for each thing it can do, as it learns to. Until then the menu
// shows the setting greyed out, with a word that the game isn't connected to
// it: nothing here seems to work that doesn't.
//
// The host fills in a GameHooks before it makes the menu, and calls
// apply_settings from the menu's `apply` (and once at the start, and when the
// window's size or screen changes). Everything runs on the game's thread,
// between two frames. What needs no game (the window, scaling, SMAA, FSR 1,
// the CRT look, the colours, vsync, the sound) goes by picture_of and the
// platform's own classes.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "captains_book.hpp"
#include "careers.hpp"
#include "gfx.hpp"
#include "land.hpp"
#include "port_desk.hpp"
#include "photo_sight.hpp"
#include "settings.hpp"

namespace qilin::ui {

struct GameHooks {
    // The size of the game's picture at 1x, as the game has chosen it (its own options' resolution).
    uint32_t width = 640, height = 480;

    // The picture's shape, width over height: the cameras see as much more at the sides (4:3: the original).
    std::function<void(float aspect)> aspect;
    // The render resolution in multiples of width and height. What the card refuses goes to Presenter::refuse_scale.
    std::function<void(uint32_t x, uint32_t y)> resolution;
    // The HUD on a picture wider than 4:3.
    std::function<void(platform::Settings::Hud)> hud;
    // The HUD's corners moved: inset_x and inset_y percent of the picture from its edges; not custom: where the game puts them.
    std::function<void(bool custom, uint32_t inset_x, uint32_t inset_y)> hud_placement;
    // How much of the world the cameras see while sailing and in battles at sea and on land, in percent of the game's own.
    std::function<void(uint32_t percent)> open_view;
    // What is beside a page or a film that doesn't fill the picture.
    std::function<void(platform::Settings::BesidePages)> beside_pages;
    // How large the HUD's parts at the sides and corners are, in percent of the game's own size.
    std::function<void(uint32_t percent)> hud_size;
    // How much of the picture at each side is under a phone's camera or its rounded corners, fractions of it.
    std::function<void(float left, float top, float right, float bottom)> hud_clear;
    // Pictures a second, the game's own speed unchanged: 0 as the game paces itself, below 0 as many as can be.
    std::function<void(float rate)> frame_rate;
    std::string computer;  // "Windows 11, <processor>, 16 threads, 32768 MB of memory", for a report
    bool eased_processor = false;                 // and the rate for a slow processor (processor_ease.hpp)
    float eased_to = 60;                          // the rate then
    bool spared_size = false;                     // the resolution lowered for the battery or the heat
    bool eased_rate = false, eased_size = false;  // lowered for a slow graphics card (card_ease.hpp): the menu says so
    // The samplers' anisotropy, 1 (the game's own) to 16.
    std::function<void(uint32_t most)> anisotropy;
    // The textures: smaller sizes made where there are none; finer ones far away by that many sizes; and a wider filter
    // where they are shown larger than they are.
    std::function<void(bool levels, float finer, platform::Settings::TextureEnlarging)> texture_filter;
    // Over the 3D scene: soft shade in its corners, and a glow around what is bright. 0 none, about 1.5 the most.
    std::function<void(float shade, float glow)> scene_effects;
    // What the game draws into has 10 bits a colour where it asked for 8 or fewer.
    std::function<void(bool)> fine_colours;
    // How its films are enlarged over the picture.
    std::function<void(platform::Settings::Films)> films;
    // The window's screen (Picture::screen); none: an ordinary one, or not known.
    std::optional<std::array<float, 9>> screen;
    // The game's own 2D (the HUD, signs, texts) left out over a 3D scene, until told otherwise.
    std::function<void(bool)> hide_2d;
    // The 3D scene drawn for FSR 3 (Presenter::scene and end_scene): its size, jitter, depth and the camera's motion.
    std::function<void(platform::Settings::Fsr3)> scene;
    // The photo mode: the next steps of the game are kept, for no sooner than so many milliseconds on; whether there is
    // one to turn the camera in, asked after each; that step drawn from there, and shown or not; and all over.
    std::function<void(uint32_t later)> photo;
    std::function<bool()> photo_ready;
    std::function<bool(gfx::Presenter& presenter, const PhotoSight& sight, bool shown)> photo_draw;
    std::function<void()> photo_over;
    // How films and pictures are kept (Settings::Pictures); the last seconds into a file (false: there are none); one
    // recorded into a file, until it is given none; each picture shown, and that none was for a while.
    std::function<void(const platform::Settings::Pictures&)> pictures;
    std::function<bool(const std::filesystem::path& file)> film_save;
    std::function<void(const std::filesystem::path& file)> film_record;
    std::function<bool()> film_records;
    std::function<void(gfx::Presenter& presenter)> shown;
    std::function<void()> stood_still;
    // Something great was done just now, in the game's words; empty: nothing. And what is kept of the career under way.
    std::function<std::string()> moment;
    std::function<const Career*()> career;
    std::function<Land()> land;  // of the game's map; empty without a career
    // PNG files in the textures' place, and the textures drawn saved; and the folder read again.
    std::function<void(bool use, bool save)> textures;
    std::function<void()> reload_textures;
    // The system is short of memory: what the textures only keep for later goes.
    std::function<void()> spare_memory;
    // F9: the next frames captured for a report.
    std::function<void()> capture;
    // The languages this copy of the game has (1 + their place in platform::kMenuLanguages). Two or more, and the menu
    // offers them; the host reads Settings::language at the next start.
    std::vector<uint32_t> languages;
    // What makes playing easier (Settings::Play), and its key held that hurries the game.
    std::function<void(const platform::Settings::Play&)> play;
    std::function<void(bool held)> hurry;
    // For a player who sees or hears little (Settings::Access); the language of the game's texts, its place in kMenuLanguages.
    std::function<void(const platform::Settings::Access&, size_t language)> access;
    // For the line at sea: the crew and the stores, in English; empty anywhere else.
    std::function<std::string()> status;
    // What to press now and next in a dance or a duel, a line each; empty: nothing.
    std::function<std::string()> hint;
    // The dance's beat: of so many in a measure, the first being the one its step is made on.
    struct Beat {
        uint32_t beats = 0, now = 0;
    };
    std::function<std::optional<Beat>()> beat;
    // At sea: where the ship heads, where the wind comes from and where the course's port lies, clockwise from north.
    struct Compass {
        float heading = 0, wind = 0;
        std::optional<float> course;
    };
    std::function<std::optional<Compass>()> compass;
    // What is heard just now, in English, and on which side: -1 left, 1 right. So often in a row.
    struct Heard {
        std::string words;
        int side = 0;
        uint32_t count = 1;
    };
    std::function<std::vector<Heard>()> heard;
    std::function<void(float x, float y, float rested)> pointer;  // on the game's picture, 0 to 1; and for how many seconds there
    std::function<void()> read_again;      // the game's last text, aloud
    std::function<std::string()> where;    // the ship's place and way, in English; empty: not at sea
    // The same crew's prospects, a line each; empty without a career.
    std::function<std::vector<std::string>()> crew;
    // What the captain knows of the world and has done in it; a course set for one of its ports (-1: none).
    std::function<const CaptainsBook&()> book;
    std::function<void(int32_t place)> course;
    // What the player wants to be told after so many months at sea, and what of it is still to come.
    struct Reminder {
        int32_t months = 0;  // from now
        std::string text;
    };
    std::function<void(int32_t months, const std::string& text)> remind;
    std::function<std::vector<Reminder>()> reminders;
    std::function<void(size_t which)> forget;
    // At the merchant's: what the known ports pay, in English; and all of the good under the pointer traded (false: not there).
    std::function<std::string()> trade_hint;
    std::function<bool()> trade_all;
    // The merchant's or the shipwright's page that is up, and what can be done there for all at once (host/port_desk.hpp).
    std::function<PortDesk()> port;
    std::function<bool(int32_t good, int32_t amount)> trade;  // above 0 bought, below 0 sold
    std::function<void()> untrade;
    std::function<void(int32_t months)> provision;
    std::function<void(PortOrder what, uint32_t ships)> order;  // done once the menu is closed
    // A port on the game's own map, from a page that leads there; and the one it shows (-1: none).
    std::function<bool(uint32_t place)> can_show;
    std::function<void(uint32_t place)> show_port;
    std::function<int32_t()> shown_port;
    // The messages the game has shown this captain at sea, the newest last, each with its month.
    std::function<const std::vector<std::string>&()> sea_log;
    std::function<const std::vector<std::string>&()> talk_log;  // and what the captain was told in taverns and elsewhere
    // The game's own texts in other words: the files with them read again; and each text it shows written down for one.
    std::function<void()> reload_texts;
    std::function<void(bool on)> list_texts;
    // Seconds played in this career since it was last saved; 0: nothing to lose.
    std::function<uint32_t()> unsaved;
    // At sea: an autosave at the game's next step; false where there can be none now. And whether it is still to come.
    std::function<bool()> save_now;
    std::function<bool()> saves_soon;
    // The settings that suit this computer are looked for while the game goes on (auto_choice.hpp).
    std::function<void()> find_settings;
    // A player's first start: the menu opens with the few things that matter.
    bool welcome = false;
    // The game drives a controller's motors (in its ship battles: win::motors).
    bool rumble = false;
};

// Settings that wait for the game are left as the original has them while it isn't connected.
inline gfx::Picture picture_of(const platform::Settings& s, const GameHooks& hooks, float screen_aspect) {
    gfx::Picture p;
    p.scaling = gfx::Picture::Scaling(uint8_t(s.scaling));
    p.smooth = s.smooth;
    p.fsr = s.fsr;
    p.sharpness = float(s.sharpness) / 100.0f;
    p.smaa = s.smaa;
    p.fsr3 = hooks.scene && s.fsr3 != platform::Settings::Fsr3::Off;
    p.fsr3_ratio = platform::fsr3_ratio(s.fsr3);
    p.fsr3_fg = p.fsr3 && s.fsr3_fg;
    p.look = gfx::Picture::Look(uint8_t(s.look));
    p.scanlines = float(s.scanlines) / 100.0f;
    p.mask = float(s.mask) / 100.0f;
    p.vsync = s.vsync;
    p.low_latency = s.low_latency;
    p.brightness = float(s.brightness) / 100.0f;
    p.contrast = float(s.contrast) / 100.0f;
    p.gamma = float(s.gamma) / 100.0f;
    p.saturation = float(s.saturation) / 100.0f;
    p.colour_aid = gfx::Picture::ColourAid(uint8_t(s.colour_aid));
    p.colour_aid_strength = float(s.colour_aid_strength) / 100.0f;
    p.warmth = float(s.warmth) / 100.0f;
    p.sepia = float(s.sepia) / 100.0f;
    p.sharpening = float(s.sharpening) / 100.0f;
    p.fine_colours = hooks.fine_colours && s.fine_colours;
    if (s.screen_colours && hooks.screen) p.screen = *hooks.screen;
    const float own = float(std::max(hooks.width, 1u)) / float(std::max(hooks.height, 1u));
    p.aspect = hooks.aspect ? std::clamp(platform::aspect_ratio(s, screen_aspect > 0 ? screen_aspect : own), platform::kNarrowestAspect, platform::kWidestAspect) : own;
    return p;
}

// Everything connected told what the settings ask of it. `shown_lines`: how high the picture is in the window, in
// pixels; `refresh`: the display's, in Hz (0: not known); `saving`: a phone saves its battery or has to cool down.
inline void apply_settings(const platform::Settings& s, const GameHooks& hooks, gfx::Presenter& presenter, float screen_aspect,
                           uint32_t shown_lines, float refresh, bool saving = false) {
    const gfx::Picture picture = picture_of(s, hooks, screen_aspect);
    presenter.set_picture(picture);
    if (hooks.aspect) hooks.aspect(picture.aspect);
    if (hooks.resolution) {
        uint32_t x = 1, y = 1;
        platform::resolution_scale(s, picture.aspect, shown_lines, &x, &y, hooks.height);
        hooks.resolution(x, y);
    }
    if (hooks.hud) hooks.hud(s.hud);
    if (hooks.hud_placement) hooks.hud_placement(s.hud_placement == platform::Settings::HudPlacement::Custom, s.hud_inset_x, s.hud_inset_y);
    if (hooks.open_view) hooks.open_view(s.open_view);
    if (hooks.beside_pages) hooks.beside_pages(s.beside_pages);
    if (hooks.hud_size) hooks.hud_size(s.hud_size);
    if (hooks.frame_rate) {
        using Rate = platform::Settings::FrameRate;
        const Rate rate = saving ? platform::Settings::saving_rate(s.frame_rate, s.frame_rate_limit) : s.frame_rate;
        hooks.frame_rate(rate == Rate::Original ? 0.0f : rate == Rate::Sixty ? 60.0f : rate == Rate::Limit ? float(s.frame_rate_limit)
                         : rate == Rate::Under && refresh > 0 ? float(platform::Settings::rate_under(double(refresh)))
                         : rate == Rate::Display && refresh > 0 ? refresh : -1.0f);
    }
    if (hooks.anisotropy) hooks.anisotropy(std::min(s.anisotropy, presenter.max_anisotropy()));
    if (hooks.texture_filter) hooks.texture_filter(s.texture_levels, float(s.texture_detail) * 0.5f, s.texture_enlarging);
    if (hooks.scene_effects) hooks.scene_effects(s.corner_shade == 0 ? 0.0f : s.corner_shade == 1 ? 0.8f : 1.6f, float(s.glow) * 0.015f);
    if (hooks.fine_colours) hooks.fine_colours(s.fine_colours);
    if (hooks.films) hooks.films(s.films);
    if (hooks.scene) hooks.scene(s.fsr3);
    if (hooks.pictures) hooks.pictures(s.pictures);
    if (hooks.play) hooks.play(s.play);
    // (As it is installed: the only one it has, else English.)
    if (hooks.access) hooks.access(s.access, s.language ? s.language - 1 : hooks.languages.size() == 1 && hooks.languages[0] ? hooks.languages[0] - 1 : 0);
    if (hooks.textures) hooks.textures(s.texture_packs, s.dump_textures);
}

}  // namespace qilin::ui
