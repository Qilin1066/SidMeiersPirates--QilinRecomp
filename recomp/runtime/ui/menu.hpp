// The settings menu (Dear ImGui over the game's window), as ApbArcade--QilinRecomp and
// PunchOutWii--QilinRecomp have theirs: F1, or Back and Start together on a
// controller, open it (Esc is the game's own key, and closes it), and the game pauses under it. Its pages are the
// settings file's sections (platform/settings.hpp); closing it saves them.
// A hint names the keys for the first seconds of a run.
#pragma once

#include "menu_shortcut.hpp"
#include "menu_touch.hpp"
#include "menu_preview_input.hpp"
#include "name_keys.hpp"
#include "photo_dress.hpp"
#include "photo_sight.hpp"
#include "picture_words.hpp"
#include "quick_choice.hpp"

#include "frame_times.hpp"
#include <array>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <cstdint>
#include <filesystem>
#include <functional>

#include "earlier_saves.hpp"
#include "game_hooks.hpp"
#include "game_input.hpp"
#include "scene_actions.hpp"
#include "input.hpp"
#include "mods.hpp"
#include "save_shelf.hpp"
#include "saves.hpp"
#include "settings.hpp"
#include "sign_places.hpp"
#include "speech.hpp"
#include "touch_controls.hpp"

// A phone or tablet: the menu without what only a computer has (a window, screens to choose, F keys).
// Defined by hand too, to draw that menu in a test (menu_layout_test.cpp).
#if (defined(QILIN_IOS) || defined(__ANDROID__)) && !defined(QILIN_MENU_HANDHELD)
#define QILIN_MENU_HANDHELD 1
#endif

union SDL_Event;
struct ImDrawList;
struct ImVec2;
struct ImFont;

namespace qilin::platform {
class Window;
class Input;
}  // namespace qilin::platform

namespace qilin::ui {

// The language of everything shown, for a message before there is a menu: Settings::menu_language.
void choose_language(uint32_t setting);

struct Album;
struct Shown;

class Menu {
public:
    void played_by(bool controller) { controller_plays_ = controller; }
    // `apply` puts settings into effect (the renderer's picture, the sound's
    // volume, the controls); it's called whenever one changes. `input`, if
    // given, is where a controller SDL doesn't list (Windows' XInput, read
    // directly) is seen, so it opens and works the menu too. `hooks`: what the
    // game does of what is set here (game_hooks.hpp); it must outlive the
    // menu, and may be filled in later. `game`: what the game reads; it lets
    // everything go as the menu opens.
    Menu(platform::Window& window, gfx::Renderer& renderer, platform::Settings& settings, std::filesystem::path folder,
         std::function<void(const platform::Settings&)> apply, const GameHooks& hooks, platform::Input* input = nullptr,
         platform::GameInput* game = nullptr, std::string game_title = "Sid Meier's Pirates!");
    ~Menu();
    Menu(const Menu&) = delete;
    Menu& operator=(const Menu&) = delete;

    bool ok() const { return ok_; }  // the menu can draw (a window that takes a UI)
    bool open() const { return open_; }
    // Closes the menu, saving its settings, as leaving it does (for the window closing while it's open).
    void close_and_save() { close(); }
    // What was changed so far, the menu staying open: a phone may end an app that isn't in front without a word.
    void keep() {
        if (open_) save();
    }
    bool quit_requested() const { return quit_; }
    // The settings that suit this computer were found, in `settings` already: kept, and said. `load`: how much of the
    // card's time the pictures take (0: it doesn't tell); gone_over: more than there is.
    void chosen(platform::Quality quality, double load, bool gone_over);
    // The window was closed in the middle of a career: this menu opens with its question whether to quit.
    void ask_quit();

    // An event from the window, first: true if the menu takes it (the game
    // doesn't see keys and buttons while the menu is up).
    bool handle(const SDL_Event& e);
    // With the menu open, before tick: whether the picture is worth drawing
    // again now (nothing going on in the menu: four times a second).
    bool wants_frame();
    // Builds what's drawn over the next frame shown (the menu, or the hint),
    // or nothing.
    void tick();
    // A frame reached the screen, this long after the last (the counter's);
    // `details` are lines the counter shows under its numbers.
    void frame_shown(double ms, std::vector<std::string> details);
    // Frames between these two aren't counted (the menu's pause).
    void restart_frame_times() { frame_times_.clear(); }
    // The computer slept in the middle of the game: this menu opens, if
    // the player has asked for that.
    void computer_slept();
    // A renderer was made in a lost one's place (gfx::Renderer::renew). Before
    // it, on the lost device still: what the menu has there is given up, and
    // it draws nothing. After it, once the window has shown a frame: made
    // again; false where it can't be yet. Then said to the player, the game
    // paused as after the computer's sleep.
    void let_go();
    bool take_up();
    bool let_go_of() const { return gone_; }
    void card_back(bool another);
    void card_changed();  // (nothing failed: the window went to a screen another card shows)
    // A line shown bottom left for a few seconds (where the hint goes).
    // Several wait for one another, each there for as long as it takes to read while the menu is shut; a later one
    // `about` the same thing takes the earlier's place.
    void banner(std::string text, std::string_view about = {});
    // For the preview's pictures of the pages: the page to open at, how far
    // down it is scrolled (0 to 1), and the screen's scale to lay it out for
    // in place of the window's own (0: that).
    void preview_view(int page, float scroll, float screen_scale, int part = 0) {
        select_page_ = page, preview_scroll_ = scroll, screen_scale_ = screen_scale, book_part_ = part;  // (the Captain page's part)
    }
    // The port's own keyboard for a name (name_keys.hpp), shown while its shown() says so and the menu is shut.
    NameKeys& name_keys() { return name_keys_; }
    // Each frame: whether the game waits for a name, and where on the window that ends. The controls on the screen are
    // away meanwhile, and a touch is the picture's.
    void name_typed(bool typed, float foot);
    // Opens the menu for the phone's sake (a call, the headphones unplugged), if the player has it pause by itself.
    void pause_for_phone();
    // The pause for another app in front waits (true): the game saves first, which it can't under the menu.
    void hold_pause(bool on) { pause_held_ = on; }
    void reopen() { if (ok_ && !open_) toggle(); }
    // The game's pointer, drawn here while a controller moves it: the system's stands where the mouse left it, and a phone
    // or a television has none. Pixels across, four bytes each; its point at x, y of the window, `size` units a pixel.
    struct Pointer {
        uint32_t width = 0, height = 0;
        std::shared_ptr<const std::vector<uint8_t>> pixels;
        float x = 0, y = 0, size = 1;
    };
    void show_pointer(Pointer p) { pointer_ = std::move(p); }
    void show_menu() { if (!open_) toggle(); }
    // The photo mode (menu_photo.inc): after each of the game's steps, whether the one asked for is there; and the
    // picture under its panel, in place of the last one again (false: there is none).
    void look_for_photo();
    bool show_photo();
    // A phone or tablet: the controls on the screen come up as it is touched (or the preview's --phone).
    void phone();

private:
    friend struct MenuLayoutTest;
    qilin::MenuShortcut menu_shortcut_;
    qilin::MenuPreviewInput preview_input_;
    mutable std::mutex shortcut_mutex_;  // menu_shortcut_: the window's events, and the game's look at a controller
    bool shortcut(uint32_t id, bool start, bool down, bool allowed);
    unsigned game_buttons(uint32_t id, unsigned physical);  // platform::Input::ChordFilter
    void toggle();
    void close();
    void save();  // the settings to the file (on a thread of its own), or why not in the log
    void saves_section();
    std::vector<platform::EarlierSave> earlier_;  // as listed when the page was opened
    std::optional<platform::EarlierSave> restore_;
    bool earlier_listed_ = false;
    void about_section();
    std::string pause_why_;  // why the menu opened by itself, on its top line
    std::string about_note_, saves_note_, sets_note_;
    bool told_unread_ = false;
    // A button that asks first, in a popup saying `what`: true when it's confirmed.
    bool confirmed_button(const char* label, const char* what, const char* yes);
    void draw_menu();
    void draw_hint();
    void draw_frame_times();
    void controls_page();
    void scene_buttons_list();
    void add_press(uint32_t control, const std::string& name);
    void touch_settings();
    // name_keys.inc:
    void place_name_keys();
    bool name_keys_event(const SDL_Event& e);
    void draw_name_keys(ImDrawList* to) const;
    void name_keys_setting();
    NameKeys name_keys_;
    bool typing_ = false, name_mouse_ = false;  // a name is asked for; the mouse's button went down on a key of it
    uint64_t name_finger_ = 0;                  // the finger on it
    float name_foot_ = 0;
    // menu_more.inc:
    static constexpr int kMuteCapture = 1000;  // capture_ while the mute's key is awaited (past every control)
    void mute(bool off);
    bool mute_pressed(const SDL_Event& e) const;
    void mute_settings();
    void quick_choices();
    // menu_photo.inc:
    void ask_photo(uint32_t later = 0);
    void open_photo();
    void photo_failed();
    void leave_photo();
    void photo_colours();
    void shoot_photo();
    void photo_taken(gfx::Image picture);
    void write_on(gfx::Image& picture, const char* words);
    void draw_photo_sheet();
    void turn_photo();
    void draw_photo();
    void photo_options();
    uint64_t photo_wait_ = 0;  // until when a step for it is waited for; 0: none is
    bool photo_ = false, photo_panel_ = true, photo_shoot_ = false, photo_drag_ = false;
    bool photo_goes_on_ = false, photo_later_ = false;  // the same camera once more, in a moment of the game's
    uint32_t photo_left_ = 0;                           // pictures still to be drawn, for what smooths over several
    PhotoSight sight_, sight_drawn_;
    PhotoDress dress_;
    PhotoLook look_;
    std::string photo_note_, photo_words_;
    std::array<char, 160> photo_line_{};
    // menu_pictures.inc:
    std::map<std::string, std::string> album_words() const;
    void keep_album_words(const std::map<std::string, std::string>& words);
    mutable std::optional<std::map<std::string, std::string>> album_known_;  // its file's, as it will be once written
    PictureWords picture_words() const;
    std::string picture_name(const std::filesystem::path& folder, const char* ending);
    std::string keep_picture(gfx::Image picture, std::string_view words);
    static void to_clipboard(const gfx::Image& picture);
    void look_for_moments(uint64_t now);
    bool picture_key(const SDL_Event& e);
    void save_film();
    void record_film();
    void picture_options();
    void list_album();
    void album_part();
    void album_picture(Album& a);
    void open_file_outside(const std::filesystem::path& file);
    std::shared_ptr<Album> album_;
    std::shared_ptr<Shown> album_small_, album_large_;  // what is seen of it
    std::string moment_;
    uint64_t moment_at_ = 0, moment_rest_ = 0;
    // menu_records.inc:
    const std::vector<Career>& careers();
    void book_voyage(const CaptainsBook& book);
    void book_goals();
    void book_kinds(const CaptainsBook& book);
    void careers_part();
    void write_story(const CaptainsBook& book);
    std::vector<Career> careers_;
    bool careers_read_ = false, voyage_year_ = false;
    std::optional<Land> land_;
    int compared_ = 0;
    // menu_play.inc:
    static constexpr int kOwnCapture = 2000, kExtraCapture = 3000;  // ... for an action of the player's own keys (scene_actions.hpp), and for a paddle
    static constexpr int kHurryCapture = 1001, kPauseCapture = 1002, kTradeCapture = 1003;  // capture_ as for the mute's key
    static constexpr int kLouderCapture = 1004, kQuieterCapture = 1005, kAgainCapture = 1006, kWhereCapture = 1007, kFindCapture = 1008;
    static constexpr int kPhotoCapture = 1009, kFilmCapture = 1010, kRecordCapture = 1011;
    std::string* play_key(int capture);
    void play_key_row(const char* label, int capture);
    void warn_twice(int capture);  // the key is another of the player's keys too
    void speed_slider(const char* label, uint32_t* percent);
    void more_slider(const char* label, uint32_t* percent);  // never slower
    void level_list(const char* label, int32_t* level);
    void play_page();
    // menu_access.inc:
    void help_choices();
    void access_section();
    bool access_pressed(const SDL_Event& e);
    void sign_font(float times);
    bool signs_wanted();
    void draw_signs(ImDrawList* to);
    void draw_heard(ImDrawList* to);
    // The next window, a sign over the game, at `to` (`part` of it left of and above that), clear of those before it.
    void place_sign(const char* name, const ImVec2& to, const ImVec2& part);
    SignPlaces places_;
    struct Signs {
        std::optional<GameHooks::Beat> beat;
        std::optional<GameHooks::Compass> compass;
        std::vector<GameHooks::Heard> heard;
        bool finding = false;
    } signs_;
    uint64_t found_from_ = 0;  // when the player asked where the pointer is
    void journal_page();
    void keep_notes();
    bool pause_pressed(const SDL_Event& e);
    void wait_for_start();
    std::string as_pressed(const std::string& hint) const;
    bool trade_pressed(const SDL_Event& e);
    void draw_status(const char* name, const std::string& text, float height, bool large = false, float across = 0.5f);  // height: 0 at the top, 1 at the foot
    void reminders();
    void read_notes(const std::string& file, std::vector<char>& into) const;
    static constexpr int kPages = 8, kModsPage = 6, kSearchPage = 7;
    static const std::pair<const char*, void (Menu::*)()>* pages();  // their names and what draws them
    // menu_find.inc:
    struct Indexed {
        std::string label, heading;  // in English
        int page = 0;
        bool changed = false;  // not at its default
    };
    void watch_options(bool page);
    void drawn(int what, const char* label, const char* value);
    void explain(std::string_view label);  // menu_help.inc
    void speak(const std::string& words);
    void speak_page(const char* name);
    std::string help_;      // the explanation shown for the option just drawn, "" for none
    std::string said_;      // the last thing said aloud, and the heading it was under
    std::string heading_name_, said_heading_, question_;
    int page_said_ = -1;
    unsigned int focus_item_ = 0;
    uint64_t focus_since_ = 0;
    void heading_keys();
    void index_pages(const std::pair<const char*, void (Menu::*)()>* pages);
    void search_page();
    void read_place();
    void keep_place();
    std::vector<Indexed> index_;
    std::string index_heading_, find_target_;  // the option to go to as its page is drawn
    std::string place_kept_;                   // what menu-place.txt has
    std::array<char, 64> find_{};
    std::array<float, kPages> scroll_{};       // how far down each page was left
    int index_page_ = 0, to_scroll_ = 0;       // to_scroll_: frames until a page just turned to is where it was left
    int heading_ = 0, focus_heading_ = 0, to_heading_ = -1;  // drawn so far; the one the player is under; the one to go to
    bool indexing_ = false, indexed_ = false, place_read_ = false;
    // menu_mods.inc:
    void mods_page();
    void save_details(const platform::saves::Listed& save);
    void keep_save_note();
    platform::mods::Found mods_;
    std::pair<std::string, std::string> mod_readme_;  // the mod it is of, and its text
    std::string mods_note_;
    bool mods_listed_ = false, texts_listed_ = false;  // (the texts are, in this run)
    platform::saves::Notes save_notes_;
    std::vector<platform::saves::Binned> binned_;
    std::string save_open_;  // the save whose name and note are being looked at
    std::array<char, 96> save_title_{};
    std::array<char, 2000> save_text_{};
    std::array<char, 64> saves_filter_{};
    int saves_order_ = 0;
    static constexpr size_t kNotes = 16384;
    std::vector<char> notes_;
    bool notes_read_ = false, notes_changed_ = false;
    std::vector<char> own_notes_;  // the career's under way, and whose those are
    std::string own_notes_of_;
    bool own_notes_changed_ = false;
    std::array<char, 200> reminder_{};
    int reminder_months_ = 3;
    // menu_captain.inc:
    void captain_page();
    void port_cell(const CaptainsBook::Port& port);
    void book_prices(const CaptainsBook& book);
    void book_ports(const CaptainsBook& book);
    void book_port(const CaptainsBook& book);
    void book_nations(const CaptainsBook& book);
    void book_fleet(const CaptainsBook& book);
    void book_quests(const CaptainsBook& book);
    const Land& land();  // read once for each time the menu is open
    void book_career(const CaptainsBook& book);
    static std::string book_text(const CaptainsBook& book);
    bool named_so(const CaptainsBook::Port& port) const;  // the letters looked for are in its name
    static constexpr int kInPort = 10;  // (the last of the Captain page's parts)
    int book_part_ = 0, ports_of_ = 0;
    std::array<char, 32> find_port_{};
    // menu_port.inc:
    void look_at_port(const PortDesk& desk);
    void book_desk(const CaptainsBook& book, const PortDesk& desk);
    void desk_goods(const CaptainsBook& book, const PortDesk& desk);
    void desk_ships(const PortDesk& desk);
    PortDesk::Who desk_was_ = PortDesk::Who::Nobody;
    uint32_t desk_ships_ = 0;  // marked, a bit for each
    int desk_months_ = 6;
    bool desk_ordered_ = false;  // the menu closes for it
    int32_t map_port_ = -1;      // the one the game's map showed last
    int32_t chosen_port_ = -1;
    platform::Scene start_scene_ = platform::Scene::Any;  // the last that was played
    uint64_t start_seen_ = 0;
    bool paused_ = false;  // the menu is open in place of a pause, and isn't shown
    // A controller as the controls page shows it: its sticks (x, y positive up, left then right), its triggers from 0 to 1.
    struct PadView {
        std::string name, pressed;
        std::array<int16_t, 4> sticks{};
        std::array<float, 2> triggers{};
        int battery = -1;  // percent, -1: unknown or on a cable
        bool charging = false, b = false;  // b: held
    };
    void controller_view();
    void stop_trying() {  // however the menu is closed: the controllers are its own again
        if (trying_pads_) end_trying_ = true;
        trying_pads_ = false, try_b_from_ = 0;
    }
    void more_pad_views(std::vector<PadView>* to) const;  // those SDL doesn't list
    void as_the_game_reads(int16_t* x, int16_t* y) const;  // a stick with the settings' dead zone (and sensitivity)
    bool direct_pads_there() const;
    bool arrange(const SDL_Event& e);  // the controls on the screen being moved: an event of it
    void draw_arranging();
    void touch_more();
    void draw_clock();
    platform::TouchLayout touch_layout_now(bool moved) const;
    bool arranging_ = false;        // ... over the game, in place of the menu
    int arranged_ = -1;             // the part held (platform::TouchPart), or -1
    float arranged_x_ = 0, arranged_y_ = 0;  // from the finger to its middle
    uint64_t arranging_finger_ = 0;
    uint32_t touch_felt_ = 0;       // the buttons on the screen that have had their tick (touch_feel)
    bool trying_pads_ = false;      // the controls page shows the sticks: the menu leaves the controllers alone meanwhile
    bool end_trying_ = false;       // ... to be closed as the page is drawn next
    uint64_t try_b_from_ = 0;       // since when B is held in it (0: it isn't)
    uint64_t used_at_ = 0, drawn_at_ = 0;  // wants_frame: when the menu was last used, and drawn
    uint64_t pad_quiet_from_ = 0;   // when pad_quiet_ began (0: it's off)
    // menu_own.inc:
    // The option just drawn stands for these settings: where they aren't at their defaults it is marked at the left,
    // and Delete, a controller's Y or a right-click puts them back. An option of several parts: part() after each.
    template <class... T>
    void resets(T platform::Settings::*... of);
    template <class... T>
    void resets(T platform::Settings::Play::*... of);
    static const platform::Settings& usual();  // every setting at its default
    bool wants_reset() const;
    void part() { part_ |= wants_reset(); }
    void mark_changed();
    void reset_help();
    void take(platform::Settings to);  // all settings at once; what is the window's and the file's stays
    void sets_section();
    void window_size();
    void overlay_options();
    void screenshot_options();
    void saves_list();
    void open_folder(const std::filesystem::path& folder);
    bool screenshot_pressed(const SDL_Event& e) const;
    void controller_news(const SDL_Event& e);
    bool part_ = false;     // one part of the option was asked back
    bool seeing_ = false;   // a slider of the picture's look is held: the menu lets the picture through
    bool was_seeing_ = false;
    std::optional<platform::Settings> before_;  // as the menu was opened
    std::string before_text_;
    std::vector<std::string> sets_;             // when each of the player's own was kept; empty: it isn't there
    std::vector<platform::saves::Listed> saves_;
    std::vector<std::string> sound_devices_;
    std::vector<uint32_t> low_pads_;            // the controllers whose low battery was told
    void display_page();
    void aspect_combo();
    bool waits(bool connected);   // greys what follows out where the game isn't connected to it; gives `connected` back
    void waited(bool connected);  // ... up to here, with a word why
    void game_page();
    void changed();
    void take_screenshot();  // at once, or when a picture drawn for it has been shown
    void hide_hud(bool hide);
    void save_screenshot(bool drawn_for_it = false);  // the last frame shown, as the window shows it but without the menu
    void bind_pad(platform::Control bound);  // capture_ takes the controller's `bound` (a control taken by it swaps)
    // Controllers read through Windows' XInput directly (Input::direct_pad):
    // Back and Start, a press while the picture is looked at, or the input
    // being set, from what changed since the last look; direct_nav gives
    // ImGui their buttons and sticks, as SDL's backend does SDL's.
    void direct_pads();
    void direct_nav();
    bool direct_held() const;  // a direct controller has a button held, or a stick or trigger pushed

    // Fingers: the controller drawn on the screen (touch_controls.hpp), and
    // the menu itself (menu_touch.hpp).
    bool finger(const SDL_Event& e);
    void touch_picture(uint64_t now);  // what the fingers beside the controls do, to the game
    // The controls on the screen are the Android app's own (TouchControls.java), and so is their arranging.
#if defined(__ANDROID__)
    static constexpr bool kAppsControls = true;
#else
    static constexpr bool kAppsControls = false;
#endif
    void place_touch();             // the layout for the window as it is now
    float touch_unit() const;       // a 160th of an inch, in the window's units
    void menu_finger_input();       // the menu's finger to ImGui, before its frame
    void menu_finger_scroll();      // and what it scrolls, in it
    void draw_touch(ImDrawList* to, const platform::TouchLayout& l, bool whole) const;
    // The page's lists and the tables' buttons, larger where a finger works the menu (finger_menu_).
    bool small_button(const char* label);
    bool list(const char* label, int* value, const char* const names[], int count);
    bool begin_list(const char* label, const char* shown);
    void end_list();
    void finger_rows(bool begin) const;
    // What was last drawn while nothing but the controls was: the same again isn't.
    struct TouchPicture {
        platform::TouchLayout layout;
        platform::TouchControls::Show show = platform::TouchControls::Show::None;
        platform::TouchControls::Stick left, right;
        uint32_t pressed = 0, opacity = 0;
        uint16_t pad = 0;
        bool operator==(const TouchPicture&) const = default;
    };
    Pointer pointer_;
#if defined(__ANDROID__)
    std::string words_said_;  // the captions the app's controls have
#endif
    void draw_pointer(ImDrawList* to) const;
    platform::TouchControls touch_;
    ImFont* touch_font_ = nullptr;  // one that is sharp at any size (ImGui's own is made of pixels in a small window)
    TouchPicture touch_drawn_;
    qilin::MenuTouch menu_touch_;
    qilin::MenuTouch::Step menu_step_;
    unsigned scroll_window_ = 0;    // the ImGui window the finger scrolls (its id; 0: none yet)
#if defined(QILIN_MENU_HANDHELD)
    bool touch_device_ = true;
#else
    bool touch_device_ = false;
#endif
    bool touch_last_ = false;       // the player's last input was a finger's, not a controller's
    bool finger_menu_ = false;      // the menu was opened by one: laid out for fingers until it closes
    uint64_t touch_try_until_ = 0;  // the controls shown over the menu while their settings change

    platform::Input* input_ = nullptr;
    std::array<platform::PadState, 4> direct_{};  // each port's direct controller as last seen (all released: none)
    std::array<bool, 4> direct_there_{};

    bool start_drawing(const gfx::Overlay& o);  // ImGui's part on the renderer's device
    bool gone_ = false;                         // let_go: until take_up
    platform::Window& window_;
    gfx::Renderer& renderer_;
    platform::Settings& s_;
    std::filesystem::path folder_;
    std::function<void(const platform::Settings&)> apply_;
    std::string game_title_;
    const GameHooks& hooks_;
    platform::GameInput* game_ = nullptr;
    bool controller_plays_ = false, came_for_pad_ = false;  // the latter: the menu opened as the controller went, and nothing was done in it
    platform::Scene help_scene_ = platform::Scene::Any;
    uint64_t help_until_ = 0;
    std::string help_text();
    void draw_help(const std::string& text);
    void own_keys_list();
    void own_key_row(size_t action);
    void more_pad_settings();
    bool touch_faint_ = false;
    bool ok_ = false, sdl_backend_ = false, vulkan_backend_ = false;
    bool open_ = false, quit_ = false, close_asked_ = false, peek_ = false, drawing_ = false;
    // The window's full screen as last seen: what the player changes (F11,
    // Alt+Enter, macOS's green button) is kept, a --fullscreen start alone isn't.
    bool window_full_ = false;
    void welcome_page();
    void menu_language_list();
    bool welcome_ = false, focus_welcome_ = true;  // the first start's page is up; its first button is still to be highlighted
    bool find_asked_ = false;   // the settings are to be looked for once the menu is shut
    bool quit_wanted_ = false;  // ask_quit's question is still to be opened
    bool focus_next_ = false;  // focus the settings window at the next draw (each visit's first)
    bool textures_waiting_ = false;  // the last frame's overlay uploads ImGui's textures: the next waits for it
    uint64_t hint_until_ = 0;
    FrameTimes frame_times_;
    std::vector<std::string> frame_details_;
    int capture_ = -1;            // the control waiting for a key (or a controller's button), or -1
    bool capture_pad_ = false;    // capture_ waits for a controller's button, stick direction or trigger
    bool pad_quiet_ = false;      // the menu ignores the controllers until the button just bound is let go
    uint32_t axes_pushed_ = 0;    // bit 2a: axis a pushed past half way positive, 2a+1 negative
    uint64_t capture_until_ = 0;  // when waiting gives up
    std::string note_;
    uint32_t menu_size_ = 100;  // the size the menu is drawn at (Settings::menu_size)
    // What the last frame's menu was doing with the controller: a value being
    // changed or a list or popup up, so B and the shoulder buttons are its.
    bool nav_busy_ = false;
    int select_page_ = -1, page_ = 0;  // the page to turn to, and the one shown
    bool pause_held_ = false;  // (hold_pause)
    bool away_ = false, away_seen_ = false;  // the window without the focus, by its events and as tick last saw it
    bool pad_there_ = false;                 // the controller in the hand is connected, as tick last saw it
    bool screenshot_wanted_ = false;  // F12, or the display page's button
    uint64_t screenshot_at_ = 0;      // when the picture drawn for it is there (SDL's ticks; 0: none)
    bool hud_hidden_ = false;         // by the player, until the game is closed
    std::string last_screenshot_;     // its file's name
    std::string screenshot_note_;     // what became of it, for the page
    float preview_scroll_ = -1, screen_scale_ = 0;  // preview_view's
    struct Notice {
        std::string text, about;
        uint64_t left = 0;  // milliseconds it is still to be seen
    };
    std::vector<Notice> notices_;  // the first is shown
    uint64_t notice_seen_ = 0;     // when its time was last taken off; 0: it isn't on the screen
};

}  // namespace qilin::ui
