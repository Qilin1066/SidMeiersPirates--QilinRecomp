// The settings menu's pages drawn (nowhere: no window, no graphics card) in its five languages at a
// phone's, a tablet's and a computer's size: no row wider than the window, no window past the screen's
// edge or under a phone's cutout. A failure names the size, the language and the page. Built twice:
// qilin_menu_layout_phone_test has QILIN_MENU_HANDHELD, a phone's or tablet's pages.
#include "menu.cpp"

#include <cstring>
#include <functional>
#include <memory>

#include <imgui_internal.h>

// The window, as far as the menu asks it, in place of window.cpp's.
namespace qilin::platform {
std::unique_ptr<Window> Window::create(const std::string&, uint32_t, uint32_t, bool, std::string*, bool, const std::filesystem::path&) {
    return std::unique_ptr<Window>(new Window());
}
Window::~Window() = default;
void Window::pixel_size(uint32_t* width, uint32_t* height) const { *width = 1280, *height = 720; }
float Window::refresh_rate() const { return 60.0f; }
float Window::screen_aspect() const { return 1.6f; }
bool Window::has_focus() const { return false; }
bool Window::fullscreen_keys(const SDL_Event&) { return false; }
std::vector<std::string> Window::screens(int* current) const { return *current = 0, std::vector<std::string>{"Dell Inc. AW3423DWF (DisplayPort)", "LG TV"}; }
void Window::request_screen(int) {}
bool Window::fullscreen() const { return false; }
void Window::request_fullscreen(bool) {}
bool Window::take_fullscreen_switch(bool*) { return false; }
}  // namespace qilin::platform

namespace qilin::ui {

// The renderer, as far as the menu asks it: names, and nothing to draw on.
class NoRenderer final : public gfx::Renderer {
public:
    const std::string& device_name() const override { return name_; }
    const std::vector<std::string>& cards() const override { return cards_; }
    const std::string& card_refused() const override { return refused_; }
    const gfx::Picture& picture() const override { return picture_; }
    uint32_t max_anisotropy() const override { return 16; }
    uint32_t resolution_scale_x() const override { return 2; }
    uint32_t resolution_scale_y() const override { return 2; }
    Refusals refusals() const override { return all_refused ? Refusals{Refusals::Why::Memory, Refusals::Why::Device, Refusals::Why::Memory, Refusals::Why::Device, 4, 4, Refusals::Why::Memory} : Refusals{}; }
    bool all_refused = false;

    gfx::Device device() const override { return {}; }
    void present(const gfx::Frame&, bool) override {}
    void present_again() override {}
    void park(bool) override {}
    bool acquire_early() override { return true; }
    void stay_close() override {}
    uint64_t frames_presented() const override { return 0; }
    void set_picture(const gfx::Picture&) override {}
    Shown shown(uint32_t width, uint32_t height) const override { return {0, 0, width, height}; }
    bool overlay(gfx::Overlay&) const override { return false; }
    uint32_t window_format() const override { return 0; }
    void set_overlay(std::function<void(void*)>) override {}
    void finish() override {}
    gfx::Image read_frame(bool) override { return {}; }
    gfx::Image read_presented(uint32_t, uint32_t, bool, int) override { return {}; }
    void set_gamma_ramp(const uint8_t[3][256]) override {}
    void pipelines_made(uint32_t) override {}
    uint32_t validation_errors() const override { return 0; }
    double take_wait_ms() override { return 0; }
    double card_ms() const override { return 0; }
    uint64_t card_memory() const override { return 0; }
    uint32_t picture_images() const override { return 0; }
    void refuse_scale(uint32_t, uint32_t, Refusals::Why) override {}
    Scene scene() const override { return {}; }
    void end_scene(const gfx::Frame&, const SceneEnd&) override {}
    bool lost() const override { return false; }
    std::string lost_why() const override { return {}; }
    bool lost_elsewhere() const override { return false; }
    void lose(const std::string&) override {}
    bool renew(bool, std::string*) override { return false; }

private:
    gfx::Picture picture_;
    std::string name_ = "NVIDIA GeForce RTX 4070 SUPER", refused_ = "it isn't there";
    std::vector<std::string> cards_{name_, "AMD Radeon RX 9070 XT"};
};

// The game's side of every setting, or of none.
// A career long under way, with the longest names.
CaptainsBook long_book() {
    CaptainsBook b;
    b.under_way = true, b.captain = "Bartholomew Roberts", b.date = "September 1684", b.first_year = 1660;
    b.hold = {40, 120, 300, 12, 800, 64}, b.crew = 1240, b.gold = 250000, b.hold_room = 12, b.hold_all = 1348, b.crew_needed = 1300, b.crew_room = 1600;
    b.wealth = 210000, b.next_wealth = 231000, b.specialists = 0x55, b.course = 1;
    for (uint32_t k = 0; k < 30; ++k) {
        CaptainsBook::Port p;
        p.place = k, p.name = k % 2 ? "Santiago de los Caballeros" : "Port Royal", p.nation = int32_t(k % 8), p.x = int32_t(10 * k);
        p.way = {1250 - int32_t(k), k % 8}, p.people = 16000, p.soldiers = 1200, p.wealth = int32_t(k % 4), p.market = p.visited = p.known = true;
        p.prices = {int32_t(k % 9) + 1, 24, 18, 46, int32_t(k % 14) + 1, 4}, p.upgrade = int32_t(k % 8), p.daughter = k % 5 ? -1 : int32_t(k % 7) + 1;
        p.merchants_gold = 5200, p.recruits = 120, p.stock = {99, 65, 99, 24, 99, 148};
        b.ports.push_back(p);
    }
    for (uint32_t k = 0; k < 8; ++k) b.fleet.push_back({"Queen Anne's Revenge", "Ship of the Line", 300, 120, 375, 180, 45, 60, 48, 8, k * 31});
    b.nations[0] = {-120, 1, {0, -1, -1, 1}}, b.nations[1] = {40, 9, {-1, 0, 1, 1}}, b.nations[2] = {2, 1, {}}, b.nations[3] = {12, 4, {}};
    b.people = {{"Baron Raymondo", "", "Santiago de los Caballeros", "Gran Granada", "Villahermosa", 4, 1, {840, 3}}, {"Blackbeard", "", "", "", "Nassau", -1, UINT32_MAX, {}}};
    b.quests = {{0, 2}, {1, 4}, {2, 0}, {3, 3}};
    b.milestones = {{"September 1684: Married Governor of Santiago de los Caballeros's beautiful daughter.", 100}};
    b.counts = {120, 30, 4, 22, 3, 2, 5, 1, 1, 3, 1, 2, 64, {40, 20, 30, 10, 20, 0, 0, 0}};
    b.upgrade_names.fill("Copper Plating"), b.upgrade_effects.fill("sail faster and turn better"), b.specialist_names.fill("Quartermaster"), b.rank_names.fill("Marquis");
    return b;
}

PortDesk g_desk;
PortDesk a_desk(PortDesk::Who who) {
    PortDesk d;
    d.who = who, d.port = "Santiago de los Caballeros", d.gold = 125000, d.hold_free = 412, d.months = 3, d.crew = 1240, d.merchants_gold = 12500;
    d.goods.fill({1250, 1250, 46, -1250});
    d.fits = "Copper Plating";
    d.fleet.assign(8, {"Queen Anne's Revenge", "Ship of the Line", 45, 60, 130, 375, 48, 8, 1250, 12500, 2400, false});
    return d;
}

GameHooks all_hooks() {
    GameHooks h;
    h.aspect = [](float) {};
    h.resolution = [](uint32_t, uint32_t) {};
    h.hud = [](platform::Settings::Hud) {};
    h.beside_pages = [](platform::Settings::BesidePages) {};
    h.open_view = [](uint32_t) {};
    h.hud_size = [](uint32_t) {};
    h.hud_placement = [](bool, uint32_t, uint32_t) {};
    h.frame_rate = [](float) {};
    h.anisotropy = [](uint32_t) {};
    h.scene = [](platform::Settings::Fsr3) {};
    h.textures = [](bool, bool) {};
    h.texture_filter = [](bool, float, platform::Settings::TextureEnlarging) {};
    h.scene_effects = [](float, float) {};
    h.fine_colours = [](bool) {};
    h.films = [](platform::Settings::Films) {};
    h.hide_2d = [](bool) {};
    h.reload_textures = h.capture = h.find_settings = [] {};
    h.unsaved = [] { return 754u; };
    h.languages = {1, 2, 3, 4, 5};
    h.rumble = true;
    h.reload_texts = [] {}, h.list_texts = [](bool) {};
    h.play = [](const platform::Settings::Play&) {};
    h.crew = [] {
        return std::vector<std::string>{"Crew: 240, unhappy", "Without more gold they stay content for months: 12",
                                        "Divided now, you keep 12500 gold and each of them has 104."};
    };
    static const std::vector<std::string> log(3, "December 24, 1660: A Spanish treasure fleet has left Cartagena for Havana.");
    h.talk_log = h.sea_log = [] -> const std::vector<std::string>& { return log; };
    static const CaptainsBook book = long_book();
    h.book = [] -> const CaptainsBook& { return book; };
    h.photo = [](uint32_t) {}, h.photo_ready = [] { return false; };
    h.photo_draw = [](gfx::Presenter&, const PhotoSight&, bool) { return true; };
    h.film_save = [](const std::filesystem::path&) { return false; };
    h.film_record = [](const std::filesystem::path&) {};
    h.moment = [] { return std::string(); };
    static const Career career = [] {
        Career c;
        c.captain = "Bartholomew Roberts", c.first_year = 1660, c.file = "Bartholomew Roberts 1660", c.kinds = 0x5A5A5, c.seconds = 200000, c.leagues = 31000;
        for (int32_t k = 0; k < 290; ++k) {
            Counted n{};
            n.fill(k * 20);
            c.count(k * kGameMonth, n), c.sail({k * kGameMonth, 10 * (k % 30), k % 40});
        }
        c.events.push_back({9000, 47, 30, 20, "January 1661: Sacked Santiago de los Caballeros."});
        (void)reach_goals(c, 9000, c.last());
        return c;
    }();
    h.career = [] { return &career; };
    h.course = [](int32_t) {};
    h.port = [] { return g_desk; };
    h.trade = [](int32_t, int32_t) { return true; };
    h.untrade = [] {};
    h.provision = [](int32_t) {};
    h.order = [](PortOrder, uint32_t) {};
    h.can_show = [](uint32_t) { return true; };
    h.show_port = [](uint32_t) {};
    h.shown_port = [] { return 3; };
    h.remind = [](int32_t, const std::string&) {};
    h.reminders = [] { return std::vector<GameHooks::Reminder>{{3, "Back to Port Royal: the governor promised a letter for the one in Santiago."}}; };
    h.forget = [](size_t) {};
    return h;
}

const Career& career_there(const GameHooks& hooks) { return *hooks.career(); }

struct Screen {
    const char* name;
    float w, h;  // what the system leaves free (a phone's cutout taken off)
    float dpi;
};

struct MenuLayoutTest {
    int failures = 0, drawn = 0;

    void run(const Screen& screen, unsigned language) {
        NoRenderer renderer;
        GameHooks hooks = all_hooks();
        platform::Input input;
        std::string error;
        const auto window = platform::Window::create("", 0, 0, false, &error);
        platform::Settings settings;
        platform::default_controls(settings);
        settings.menu_language = language;
        Menu menu(*window, renderer, settings, "C:/Users/Player/Saved Games/pirates", {}, hooks, &input);
#if defined(QILIN_MENU_HANDHELD)
        menu.finger_menu_ = true;  // (laid out for fingers)
#endif
        IMGUI_CHECKVERSION();
        ::ImGui::CreateContext();
        ImGuiIO& io = ::ImGui::GetIO();
        io.IniFilename = nullptr, io.LogFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        io.DisplaySize = ImVec2(screen.w, screen.h);
        set_menu_scale(menu_scale(int(screen.w), int(screen.h), screen.dpi, 100), menu.finger_menu_);
        // A few frames (a window's size settles over two), then every window's.
        bool trees = false;
        const auto page = [&](const char* name, const std::function<void()>& before, void (Menu::*draw)() = &Menu::draw_menu) {
            for (int frame = 0; frame < 6; ++frame) {
                io.DeltaTime = 1.0f / 60;
                ::ImGui::NewFrame();
                if (frame == 1 && before) before();
                if (trees) ::ImGui::LogToBuffer(9);  // (which opens every tree)
                (menu.*draw)();
                if (trees) ::ImGui::LogFinish();
                ::ImGui::Render();
                if (auto* textures = ::ImGui::GetDrawData()->Textures)
                    for (ImTextureData* t : *textures)
                        if (t->Status != ImTextureStatus_OK) t->SetTexID(ImTextureID(1)), t->SetStatus(t->Status == ImTextureStatus_WantDestroy ? ImTextureStatus_Destroyed : ImTextureStatus_OK);
            }
            ++drawn;
            const auto fail = [&](const ImGuiWindow& w, const char* what, float is, float room) {
                std::printf("FAIL %s, %s, %s: %s %s (%.0f of %.0f)\n", screen.name, qilin::text::kLanguages[language - 1].name, name, w.Name, what, double(is), double(room));
                ++failures;
            };
            for (const ImGuiWindow* w : ::ImGui::GetCurrentContext()->Windows) {
                if (!w->Active || w->Hidden) continue;
                if (w->ContentSize.x > w->WorkRect.GetWidth() + 1) fail(*w, "has a row wider than it", w->ContentSize.x, w->WorkRect.GetWidth());
                if (w->Flags & ImGuiWindowFlags_ChildWindow || w->Size.x < 60) continue;
                if (w->Pos.x < -0.5f || w->Pos.x + w->Size.x > screen.w + 0.5f) fail(*w, "is past the screen's side", w->Pos.x + w->Size.x, screen.w);
                if (w->Pos.y < -0.5f || w->Pos.y + w->Size.y > screen.h + 0.5f) fail(*w, "is past the screen's top or foot", w->Pos.y + w->Size.y, screen.h);
            }
        };
        const auto tab = [](int index) {
            return [index] {
                auto& bars = ::ImGui::GetCurrentContext()->TabBars;
                for (int b = 0; b < bars.GetMapSize(); ++b)
                    if (auto* bar = bars.TryGetMapData(b); bar && index < bar->Tabs.Size) ::ImGui::TabBarQueueFocus(bar, &bar->Tabs[index]);
            };
        };
        // Pressed as by a click: `label` on the menu, or on page `index`.
        const auto press = [](const char* label) {
            return [label] { ::ImGui::ActivateItemByID(::ImGui::FindWindowByName("Settings")->GetID(qilin::widgets::named(label).c_str())); };
        };
        const auto press_on = [](int index, const char* label) {
            return [index, label] {
                // (A page is a window of its own in the menu, but in a very small one.)
                for (ImGuiWindow* w : ::ImGui::GetCurrentContext()->Windows)
                    if (w->WasActive && (w->Flags & ImGuiWindowFlags_ChildWindow) && w->ParentWindow && !std::strcmp(w->ParentWindow->Name, "Settings"))
                        return ::ImGui::ActivateItemByID(w->GetID(qilin::widgets::named(label).c_str()));
                auto& bars = ::ImGui::GetCurrentContext()->TabBars;
                for (int b = 0; b < bars.GetMapSize(); ++b)
                    if (auto* bar = bars.TryGetMapData(b); bar && index < bar->Tabs.Size)
                        ::ImGui::ActivateItemByID(ImHashStr(qilin::widgets::named(label).c_str(), 0, bar->Tabs[index].ID));
            };
        };
        const auto asked = [&](const char* what) {
            if (::ImGui::GetCurrentContext()->OpenPopupStack.Size != 1) std::printf("FAIL the question didn't open: %s\n", what), ++failures;
            else ::ImGui::ClosePopupToLevel(0, false);
        };
        menu.hint_until_ = SDL_GetTicks() + 60000;
        page("the hint", {}, &Menu::draw_hint);
        menu.banner("SAVE0.dat is being used by another program (a virus scanner, a cloud folder or a backup, say) and can't be read.\n"
                    "Your save is kept as it is. Close that program and start the game again.");
        page("a notice", {}, &Menu::draw_hint);
        page("frame times", {}, &Menu::draw_frame_times);
        menu.frame_shown(16.7, {});
        page("frame times, counted", {}, &Menu::draw_frame_times);
        menu.open_ = true;
        menu.pause_why_ = "The graphics card stopped and was started again: the game goes on where it was. If it happens often, update its driver.";
        page("Controls", tab(0));
        // A controller tried out: a virtual one, its stick pushed.
        (void)SDL_InitSubSystem(SDL_INIT_GAMEPAD);
        SDL_VirtualJoystickDesc desc;
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_GAMEPAD, desc.naxes = SDL_GAMEPAD_AXIS_COUNT, desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        desc.name = "A controller with quite a long name of its own (Bluetooth)";
        const SDL_JoystickID virtual_pad = SDL_AttachVirtualJoystick(&desc);
        SDL_Gamepad* const tried = virtual_pad ? SDL_OpenGamepad(virtual_pad) : nullptr;
        if (!tried) std::printf("FAIL no virtual controller: %s\n", SDL_GetError()), ++failures;
        SDL_SetJoystickVirtualAxis(SDL_GetGamepadJoystick(tried), SDL_GAMEPAD_AXIS_LEFTX, 20000);
        for (int b = 0; b < SDL_GAMEPAD_BUTTON_DPAD_RIGHT; ++b) SDL_SetJoystickVirtualButton(SDL_GetGamepadJoystick(tried), b, true);
        SDL_UpdateGamepads();
        page("Controls, a controller there", {});
        page("Controls, a controller tried", press_on(0, "Try the controllers"));
        if (!menu.trying_pads_) std::printf("FAIL the controllers' page didn't open\n"), ++failures;
        // However the menu is closed, the controllers are its own again.
        menu.stop_trying();
        if (menu.trying_pads_ || !menu.end_trying_) std::printf("FAIL the controllers' test outlived the menu\n"), ++failures;
        // Nothing going on: drawn four times a second only; an event draws at once. (A pushed stick is something going on.)
        SDL_CloseGamepad(tried);
        SDL_DetachVirtualJoystick(virtual_pad);
        menu.used_at_ = 0, menu.drawn_at_ = 0;
        const auto expect = [&](bool ok, const char* what) {
            if (!ok) std::printf("FAIL %s\n", what), ++failures;
        };
        const uint64_t started = SDL_GetTicks();
        if (started < 2500) SDL_Delay(Uint32(2500 - started));  // (SDL's clock past the time the menu counts as just used)
        expect(menu.wants_frame() && !menu.wants_frame(), "a menu at rest is drawn once, then not again at once");
        menu.used_at_ = SDL_GetTicks();
        expect(menu.wants_frame() && menu.wants_frame(), "a menu in use is drawn each time");
        // The buttons on the screen moved with the mouse, over the game.
        menu.arranging_ = true;
        page("Controls, being moved", {}, &Menu::draw_arranging);
        menu.arranging_ = false;
        // The mute's key: awaited, given, and taken by a control later.
        settings.mute_key = "M";
        settings.touch = platform::Settings::Touch::Always, settings.pointer_speed = 400;
        page("Controls, on the screen", {});
        page("Controls, back to the defaults", press_on(0, "This page back to the defaults"));
        asked("the controls");
        settings.keys[1] = settings.keys[0] = {"Left Shift", "Keypad Enter", "Mouse middle", "Pointer left", "Page Down"};
        menu.capture_ = 1, menu.capture_until_ = SDL_GetTicks() + 60000;
        menu.note_ = "Start now has Right stick click.";
        page("Controls, a key awaited", {});
        menu.capture_pad_ = true;
        page("Controls, a button awaited", {});
        menu.capture_ = -1, menu.capture_pad_ = false, menu.note_.clear();
        page("Display", tab(1));
        platform::choose_quality(settings, platform::Quality::Light);
        page("Display, light", {});
        page("Display, back to the defaults", press_on(1, "This page back to the defaults"));
        asked("the display");
        settings.fsr = true, settings.fsr3 = platform::Settings::Fsr3::Balanced, settings.fsr3_fg = true;
        settings.look = platform::Settings::Look::Crt, settings.hud_placement = platform::Settings::HudPlacement::Custom;
        settings.frame_rate = platform::Settings::FrameRate::Limit, settings.resolution = 4;
        settings.graphics_card = "AMD Radeon RX 7900 XT";
        settings.clock = platform::Settings::Clock::TopLeft, settings.performance_overlay = settings.spare_battery = settings.rest_away = true;
        settings.screenshot_button = settings.mute_button = "misc1";
        renderer.all_refused = true;
        page("Display, all chosen and refused", {});
        page("Display, the colours", press_on(1, "Colours"));
        settings.fsr3 = platform::Settings::Fsr3::Off, settings.smaa = true;
        page("Display, SMAA refused", {});
        set_original_display(settings, true);
        page("Display, the original", {});
        set_original_display(settings, false);
        hooks = {};
        page("Display, the game not connected", {});
        hooks = all_hooks();
        menu.earlier_listed_ = true;
        page("Game", tab(2));
        menu.earlier_ = {{"SAVE0", "Barbie", 1, "2026-12-24 18:03"}, {"SAVE1", "", 2, "2026-12-23 21:15"}}, menu.earlier_listed_ = true;
        menu.restore_ = menu.earlier_[0];
        menu.about_note_ = "This can't be kept for the next start: the data folder can't be written to.";
        menu.saves_ = {{"Port Royal", {"Anne Bonny", "near San Juan", "23 January, 1660"}, 2, "2026-12-24 18:03", ""}, {"SAVE2", {}, 1, "2026-12-23 21:15", "a part of it is missing"}};
        menu.sets_ = {"2026-12-24 18:03", "", "2026-12-23 21:15"};
        settings.sound_device = "Speakers (Realtek High Definition Audio)", settings.balance = -40;
        page("Game, with saves", {});
        menu.save_notes_ = {{"Port Royal", {"Before the siege of Cartagena de Indias", "The Marquis de Montalban is at San Juan, and the governor's daughter waits for a ring.", {"New sails"}}}};
        menu.binned_ = {{"D:/SAVE7.pst", "SAVE7", "2026-12-24 18:03"}};
        trees = true;
        page("Game, every save open", {});
        trees = false;
        page("Game, back to the defaults", press_on(2, "This page back to the defaults"));
        asked("the game");
        page("Play", tab(3));
        page("Captain", tab(4));
        menu.chosen_port_ = 1, settings.play.know_all = true;
        static const char* const kParts[] = {"Captain, prices", "Captain, ports", "Captain, nations", "Captain, fleet", "Captain, quests", "Captain, career"};
        for (int part = 0; part < 6; ++part) page(kParts[part], [&] { menu.book_part_ = part; });
        g_desk = a_desk(PortDesk::Who::Merchant);
        page("Captain, at a merchant's", [&] { menu.book_part_ = 10; });
        g_desk = a_desk(PortDesk::Who::Shipwright), menu.desk_ships_ = 0xFE;
        page("Captain, at a shipwright's", [&] { menu.book_part_ = 10, menu.desk_ships_ = 0xFE; });
        g_desk = {};
        page("Captain, the voyage", [&] { menu.book_part_ = 6; });
        page("Captain, goals", [&] { menu.book_part_ = 7; });
        menu.careers_read_ = true, menu.careers_ = {career_there(hooks), career_there(hooks)}, menu.careers_[1].file = "another";
        page("Captain, all careers", [&] { menu.book_part_ = 8; });
        menu.album_ = std::make_shared<Album>("no such folder");
        menu.album_->listed = true, menu.album_->in_bin = 2, menu.album_->binned = "2026-12-24 18-03-22.png", menu.album_->films = {"2026-12-24 18-03-22 Bartholomew Roberts, Santiago de los Caballeros.avi"};
        for (int k = 0; k < 30; ++k) menu.album_->files.push_back("2026-12-24 18-03-22 Bartholomew Roberts, near Santiago de los Caballeros (" + std::to_string(k) + ").png");
        menu.album_->want_page();
        page("Captain, pictures", [&] { menu.book_part_ = 9; });
        menu.album_->open = menu.album_->files[3];
        page("Captain, one picture", {});
        menu.album_.reset(), menu.book_part_ = 0;
        settings.pictures.photo_caption = settings.pictures.photo_thirds = settings.pictures.film = settings.pictures.jpeg = true;
        settings.pictures.photo_key = settings.pictures.film_key = "Keypad Enter";
        page("Display, films and photos", tab(1));
        menu.photo_ = true, menu.photo_note_ = "Photo: screenshots/2026-12-24 18-03-22 Bartholomew Roberts, near Santiago de los Caballeros.png";
        for (int k = 0; k < PhotoDress::kFrames; ++k) {
            menu.dress_ = {PhotoDress::Shape(k), PhotoDress::Frame(k), uint32_t(20 * k)};
            page("the photo mode", {}, &Menu::draw_photo);
        }
        menu.photo_ = false;
        settings.pictures = {};
        page("Captain", tab(4));
        page("Journal", tab(5));
        menu.mods_listed_ = true;
        page("Mods, none", tab(6));
        platform::mods::Mod mod;
        mod.name = "sails", mod.title = "New sails for every nation of the Caribbean", mod.version = "2.1", mod.author = "Anne Bonny", mod.about = "Sails with the colours of the time.";
        mod.on = true, mod.kinds = {12, 3, 1, 2, 1, 40, 5}, mod.texts = true;
        mod.faults = {"flag_england_large.dds isn't used: its DDS format is newer than the game: save it as DXT1, DXT3 or DXT5"};
        mod.lost = {{"flags", "flag_spain.dds", 1}, {"other sails", "sail_main.dds", 12}};
        menu.mods_.mods = {mod, mod}, menu.mods_.mods[1].name = "flags", menu.mods_.loose = {"flag_dutch.dds"}, menu.mods_.paused = true;
        trees = true;
        page("Mods", {});
        trees = false;
        page("Search", tab(7));
        expect(menu.index_.size() > 80 && std::ranges::any_of(menu.index_, &Menu::Indexed::changed), "the search knows the options of every page");
        std::strcpy(menu.find_.data(), "a");
        page("Search, much found", {});
        menu.select_page_ = 1, menu.find_target_ = "Scanlines";
        page("Search, gone to", {});
        expect(menu.page_ == 1 && menu.find_target_.empty(), "an option found is gone to");
        menu.welcome_ = true;
        page("The first start", {});
        menu.welcome_ = false;
        page("Quit?", press("Quit the game"));
        asked("quit");
        ::ImGui::DestroyContext();
    }

    // What is drawn over the picture turns with it, its clip rectangles too.
    void turning() {
        const auto expect = [&](bool ok) { if (!ok) std::printf("FAIL what is drawn over a turned picture\n"), ++failures; };
        ImDrawData data;
        ImDrawList list(nullptr);
        ImDrawVert v{};
        v.pos = ImVec2(10, 20);
        list.VtxBuffer.push_back(v);
        ImDrawCmd c;
        c.ClipRect = ImVec4(5, 10, 50, 40);
        list.CmdBuffer.push_back(c);
        data.CmdLists.push_back(&list);
        data.DisplaySize = ImVec2(300, 100), data.FramebufferScale = ImVec2(1, 1);
        qilin::ui::turn_draw(data, 1);
        const ImVec4 clip = list.CmdBuffer.back().ClipRect;
        expect(list.VtxBuffer[0].pos.x == 80 && list.VtxBuffer[0].pos.y == 10 && data.DisplaySize.x == 100 && data.DisplaySize.y == 300);
        expect(clip.x == 60 && clip.y == 5 && clip.z == 90 && clip.w == 50);
        qilin::ui::turn_draw(data, -1);
        expect(list.VtxBuffer[0].pos.x == 10 && list.VtxBuffer[0].pos.y == 20 && list.CmdBuffer.back().ClipRect.z == 50 && data.DisplaySize.x == 300);
        data.CmdLists.clear();
    }

    // The menu, just opened, and its question answer the first press of a key or of a controller's button, the question
    // with its first answer, whatever opened it and whatever the mouse did before; what was held as the menu came up
    // presses nothing.
    void first_press() {
        NoRenderer renderer;
        GameHooks hooks = all_hooks();
        platform::Input input;
        std::string error;
        const auto window = platform::Window::create("", 0, 0, false, &error);
        platform::Settings settings;
        platform::default_controls(settings);
        settings.menu_language = 1;
        Menu menu(*window, renderer, settings, "C:/Users/Player/Saved Games/pirates", {}, hooks, &input);
#if defined(QILIN_MENU_HANDHELD)
        menu.finger_menu_ = true;  // (laid out for fingers)
#endif
        IMGUI_CHECKVERSION();
        ::ImGui::CreateContext();
        ImGuiIO& io = ::ImGui::GetIO();
        io.IniFilename = nullptr, io.LogFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_HasGamepad;
        io.DisplaySize = ImVec2(1280, 800);
        set_menu_scale(menu_scale(1280, 800, 1.0f, 100), menu.finger_menu_);

        const ImGuiContext& g = *::ImGui::GetCurrentContext();
        const auto frames = [&](int count) {
            for (; count; --count) {
                io.DeltaTime = 1.0f / 60;
                ::ImGui::NewFrame();
                menu.draw_menu();
                ::ImGui::Render();
                if (auto* textures = ::ImGui::GetDrawData()->Textures)
                    for (ImTextureData* t : *textures)
                        if (t->Status != ImTextureStatus_OK) t->SetTexID(ImTextureID(1)), t->SetStatus(t->Status == ImTextureStatus_WantDestroy ? ImTextureStatus_Destroyed : ImTextureStatus_OK);
            }
        };
        const auto tap = [&](ImGuiKey key) {
            io.AddKeyEvent(key, true), frames(2);
            io.AddKeyEvent(key, false), frames(2);
        };
        const auto click = [&](float x, float y) {
            io.AddMousePosEvent(x, y), frames(2);
            io.AddMouseButtonEvent(0, true), frames(2);
            io.AddMouseButtonEvent(0, false), frames(2);
        };
        const auto visit = [&] {  // as tick() and close() begin and end one
            menu.close_asked_ = menu.quit_ = false;
            ::ImGui::SetWindowFocus(nullptr);
            io.ClearInputKeys(), io.ClearInputMouse();
            menu.focus_next_ = true;
        };
        // The keys on a long page: from heading to heading, to the search, and its first find. (A phone with a controller:
        // laid out for fingers the menu has neither.)
        {
            const bool fingers = std::exchange(menu.finger_menu_, false);
            const auto chord = [&](ImGuiKey key) {
                io.AddKeyEvent(ImGuiMod_Ctrl, true), io.AddKeyEvent(key, true), frames(2);
                io.AddKeyEvent(key, false), io.AddKeyEvent(ImGuiMod_Ctrl, false), frames(2);
            };
            const auto expect = [&](bool ok, const char* what) {
                if (!ok) std::printf("FAIL %s (page %d, heading %d)\n", what, menu.page_, menu.focus_heading_), ++failures;
            };
            visit(), menu.select_page_ = 1, frames(6);
            chord(ImGuiKey_DownArrow);
            const ImGuiID first = g.NavId;
            const int one = menu.focus_heading_;
            chord(ImGuiKey_DownArrow), chord(ImGuiKey_DownArrow);
            expect(one == 1 && menu.focus_heading_ == 3 && g.NavId != first && g.NavCursorVisible, "Ctrl+Down goes from heading to heading");
            tap(ImGuiKey_GamepadL2), tap(ImGuiKey_GamepadL2);
            expect(menu.focus_heading_ == one && g.NavId == first, "the left trigger goes back");
            for (const bool mac : {!io.ConfigMacOSXBehaviors, io.ConfigMacOSXBehaviors}) {  // (this computer's own way last)
                const bool own = std::exchange(io.ConfigMacOSXBehaviors, mac);
                menu.select_page_ = 1, frames(4);
                chord(ImGuiKey_F);
                expect(menu.page_ == 7, mac ? "Ctrl+F opens the search on a Mac" : "Ctrl+F opens the search");
                io.ConfigMacOSXBehaviors = own;
            }
            io.AddInputCharactersUTF8("vsync"), frames(3);
            expect(std::string(menu.find_.data()) == "vsync", "the search's field takes what is typed at once");
            tap(ImGuiKey_Enter);
#if defined(QILIN_MENU_HANDHELD)
            constexpr int kVsyncHeading = 2;  // (there is no "Window" above it)
#else
            constexpr int kVsyncHeading = 3;
#endif
            expect(menu.page_ == 1 && menu.focus_heading_ == kVsyncHeading, "Enter goes to the first option found");
            menu.select_page_ = 0, frames(4);
            menu.finger_menu_ = fingers;
        }
        const char* const kWays[] = {"the mouse", "the mouse, then moved", "the mouse, then clicked beside", "a key"};
        for (const ImGuiKey press : {ImGuiKey_Enter, ImGuiKey_GamepadFaceDown}) {
            const auto fail = [&](const char* where, const char* what) { std::printf("FAIL %s, %s: %s\n", where, ::ImGui::GetKeyName(press), what), ++failures; };
            for (int way = 0; way < 4; ++way) {
                visit(), frames(4);
                const ImGuiID quit = ::ImGui::FindWindowByName("Settings")->GetID(qilin::widgets::named("Quit the game").c_str());
                if (way == 3) {
                    for (int k = 0; k < 6 && g.NavId != quit; ++k) tap(k % 3 == 2 ? ImGuiKey_UpArrow : ImGuiKey_RightArrow);
                    if (g.NavId == quit) tap(ImGuiKey_Enter);
                } else {
                    bool found = false;  // (its place on the page's first lines)
                    for (float y = 14; y < 120 && !found; y += 14)
                        for (float x = 1270; x > 10 && !found; x -= 24) io.AddMousePosEvent(x, y), frames(1), found = g.HoveredId == quit;
                    click(io.MousePos.x, io.MousePos.y);
                }
                frames(3);
                if (g.OpenPopupStack.Size != 1) {
                    fail(kWays[way], "the question isn't there");
                    continue;
                }
                if (way == 1) io.AddMousePosEvent(300, 500), frames(2), io.AddMousePosEvent(320, 510), frames(2);
                if (way == 2) {
                    const ImGuiWindow& w = *g.OpenPopupStack[0].Window;
                    click(w.Pos.x + w.Size.x / 2, w.Pos.y + 4), click(5, 795);
                    if (!g.OpenPopupStack.Size && !menu.quit_) continue;  // (a click beside takes this question away: nothing was lost)
                }
                if (!g.NavCursorVisible) fail(kWays[way], "no answer is highlighted");
                tap(press);
                if (menu.quit_) fail(kWays[way], "the first press quits");
                if (g.OpenPopupStack.Size) fail(kWays[way], "the first press does nothing"), ::ImGui::ClosePopupToLevel(0, false);
            }
            click(640, 790);  // (no highlight, as a mouse leaves it)
            visit(), io.AddKeyEvent(press, true), frames(30);
            if (menu.close_asked_ || menu.quit_ || g.OpenPopupStack.Size) fail("held as the menu opens", "it presses something");
            io.AddKeyEvent(press, false), frames(2);
            if (!g.NavCursorVisible || !g.NavId) fail("the menu opened", "nothing is highlighted");
        }
        ++drawn;
    }
};

}  // namespace qilin::ui

int main() {
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");  // (no sound device is asked for)
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    using qilin::ui::Screen;
#if defined(QILIN_MENU_HANDHELD)
    // A 2400x1080 phone with its cutout at the left, a 4:3 tablet with its bar at the top, a small tablet.
    constexpr Screen kScreens[] = {{"phone", 2280, 1080, 2.75f}, {"tablet", 2048, 1488, 2.0f}, {"small tablet", 1280, 800, 1.33f}};
#else
    // The smallest window, a handheld computer, a large monitor at 150%.
    constexpr Screen kScreens[] = {{"640x480", 640, 480, 1.0f}, {"1280x800", 1280, 800, 1.0f}, {"4K", 3840, 2160, 1.5f}};
#endif
    qilin::ui::MenuLayoutTest test;
    for (const Screen& screen : kScreens)
        for (unsigned language = 1; language <= qilin::text::kLanguages.size(); ++language) test.run(screen, language);
    test.turning();
    test.first_press();
    std::printf("%s: %d pages drawn\n", test.failures ? "FAILED" : "ok", test.drawn);
    return test.failures ? 1 : 0;
}
