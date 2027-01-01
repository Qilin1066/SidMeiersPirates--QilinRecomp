// Parts of the settings menu that only this project has: an option put back by itself, the player's own sets of
// settings, the window's size, what the frame times show. Included by menu.cpp, in its namespace.

// --------------------------------------------------- one option back to its default
const platform::Settings& Menu::usual() {
    static const platform::Settings all = platform::default_settings();
    return all;
}
bool Menu::wants_reset() const {
    if (nav_busy_ || indexing_) return false;
    return ImGui::IsItemClicked(ImGuiMouseButton_Right) ||
           (ImGui::IsItemFocused() && (ImGui::IsKeyPressed(ImGuiKey_Delete, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceUp, false)));
}
template <class... T>
void Menu::resets(T platform::Settings::*... of) {
    part();
    const bool asked = std::exchange(part_, false);
    if (((s_.*of == usual().*of) && ...)) return;
    if (asked) {
        ((s_.*of = usual().*of), ...);
        changed();
        return;
    }
    mark_changed();
}
template <class... T>
void Menu::resets(T platform::Settings::Play::*... of) {
    part();
    const bool asked = std::exchange(part_, false);
    const platform::Settings::Play& own = usual().play;
    if (((s_.play.*of == own.*of) && ...)) return;
    if (!asked) return mark_changed();
    ((s_.play.*of = own.*of), ...);
    changed();
}
void Menu::mark_changed() {
    if (indexing_) {
        if (!index_.empty()) index_.back().changed = true;
        return;
    }
    const ImVec2 least = ImGui::GetItemRectMin(), most = ImGui::GetItemRectMax();
    const float x = ImGui::GetCursorScreenPos().x, pad = ImGui::GetStyle().WindowPadding.x;
    ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(x - 0.5f * pad, least.y), ImVec2(x - 0.2f * pad, most.y), IM_COL32(255, 217, 102, 255));
    if (!finger_menu_ && !::ImGui::GetCurrentContext()->NavHighlightItemUnderNav && ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
        ImGui::SetTooltip("%s", (help_ + (help_.empty() ? "" : " ") + "Not at its default: a right-click or Delete puts it back.").c_str());
}
void Menu::reset_help() {
    dim(finger_menu_ ? "(a yellow bar at an option's left: it isn't at its default)"
                     : "(a yellow bar at an option's left: it isn't at its default; Delete, Pad Y or a right-click puts it back)");
}

// --------------------------------------------------------- all settings at once
void Menu::take(platform::Settings to) {
    to.fullscreen = s_.fullscreen, to.first_start = s_.first_start, to.trouble.clear();
    to.unread = s_.unread, to.unknown = s_.unknown, to.dropped_lines = s_.dropped_lines;
    s_ = std::move(to);
    qilin::text::choose_language(s_.menu_language);
    menu_size_ = s_.menu_size;
    capture_ = -1, note_.clear();
    changed();
}

void Menu::sets_section() {
    ImGui::SeparatorText("All settings");
    ImGui::BeginDisabled(!before_ || platform::settings_text(s_) == before_text_);
    if (ImGui::Button("Undo what I changed since opening this menu") && before_) take(*before_);
    ImGui::EndDisabled();
    beside(button_width("All pages back to the defaults"));
    if (confirmed_button("All pages back to the defaults", "Every setting of this menu but full screen goes back to its default.", "Reset")) {
        platform::Settings all = s_;
        platform::set_original_display(all, false);
        platform::default_all(all);
        take(std::move(all));
    }
    if (sets_.empty())
        for (uint32_t k = 1; k <= platform::kSettingsSets; ++k) {
            std::error_code ec;
            const auto written = std::filesystem::last_write_time(platform::set_file(folder_, k), ec);
            SDL_DateTime at{};
            char when[32] = "";
            if (!ec && SDL_TimeToDateTime(SDL_Time(std::chrono::duration_cast<std::chrono::nanoseconds>(qilin::unix_time(written)).count()), &at, true))
                std::snprintf(when, sizeof when, "%04d-%02d-%02d %02d:%02d", at.year, at.month, at.day, at.hour, at.minute);
            sets_.emplace_back(ec ? "" : when);
        }
    dim("Sets of settings of your own, for a television, a battery or another player, say. Full screen, the languages, the graphics card and the sound device aren't part of them.");
    for (uint32_t k = 1; k <= platform::kSettingsSets && k <= sets_.size(); ++k) {
        ImGui::PushID(int(k));
        const std::string& when = sets_[k - 1];
        ImGui::AlignTextToFramePadding();
        if (when.empty()) ImGui::Text("Set %u: empty", k);
        else ImGui::Text("Set %u: kept %s", k, when.c_str());
        bool keep = false;
        if (when.empty()) {
            beside(button_width("Keep these settings"));
            keep = ImGui::Button("Keep these settings");
        } else {
            beside(button_width("Use it"));
            if (ImGui::Button("Use it")) {
                if (auto set = platform::kept_set(folder_, k, s_)) take(std::move(*set));
                else sets_note_ = "That set can't be read any more.";
            }
            beside(button_width("Keep these settings"));
            keep = confirmed_button("Keep these settings", "The settings as they are now take the place of this set's.", "Keep them");
        }
        ImGui::PopID();
        if (!keep) continue;
        if (!platform::keep_set(folder_, k, s_)) sets_note_ = "The set couldn't be written: is the disk full, or the data folder read-only?";
        sets_.clear();
        break;
    }
    if (!sets_note_.empty()) warn(sets_note_);
}

// ------------------------------------------------------------------ the window
void Menu::window_size() {
#if !defined(QILIN_MENU_HANDHELD)
    if (window_.fullscreen() || platform::Window::in_game_mode()) return;
    int w = 0, h = 0;
    SDL_Rect room{};
    if (!SDL_GetWindowSize(window_.sdl(), &w, &h) || !SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(window_.sdl()), &room)) return;
    int top = 0, left = 0, foot = 0, right = 0;
    if (SDL_GetWindowBordersSize(window_.sdl(), &top, &left, &foot, &right)) room.w -= left + right, room.h -= top + foot;
    const float shape = platform::aspect_ratio(s_, window_.screen_aspect());
    const auto size = [](int across, int down) { return std::to_string(across) + "x" + std::to_string(down); };
    if (!begin_list("Window size", size(w, h).c_str())) return;
    for (const int lines : {480, 600, 720, 768, 900, 960, 1080, 1200, 1440, 1600, 1800, 2160}) {
        const int across = int(std::lround(float(lines) * shape));
        if (across > room.w || lines > room.h) break;
        if (ImGui::Selectable(size(across, lines).c_str(), across == w && lines == h)) window_.request_size(across, lines);
    }
    end_list();
#endif
}

void Menu::open_folder(const std::filesystem::path& folder) {
#if !defined(QILIN_MENU_HANDHELD)
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    if (ec || !SDL_OpenURL(folder_url(folder).c_str())) banner("The system couldn't open the folder."), about_note_ = "The system couldn't open the folder.";
#else
    (void)folder;
#endif
}

// ------------------------------------------------------------- the frame times
std::string clock_text(int hour, int minute, bool half_days, int percent) {
    char text[32];
    const int shown = half_days ? (hour + 11) % 12 + 1 : hour;
    if (half_days) std::snprintf(text, sizeof text, "%d:%02d %cM", shown, minute, hour < 12 ? 'A' : 'P');
    else std::snprintf(text, sizeof text, "%d:%02d", shown, minute);
    return percent < 0 ? std::string(text) : std::string(text) + "  " + std::to_string(percent) + "%";
}
// (Beside the frame times, where both are to be in one corner.)
void Menu::draw_clock() {
    SDL_Time now = 0;
    SDL_DateTime local{};
    SDL_TimeFormat format = SDL_TIME_FORMAT_24HR;
    if (!SDL_GetCurrentTime(&now) || !SDL_TimeToDateTime(now, &local, true)) return;
    (void)SDL_GetDateTimeLocalePreferences(nullptr, &format);
    const int corner = int(s_.clock) - 1;
    const bool both = s_.performance_overlay && int(s_.overlay_corner) == corner;
    const bool right = ((corner & 1) != 0) != both, foot = corner > 1;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(right ? vp->WorkPos.x + vp->WorkSize.x - 8 : vp->WorkPos.x + 8, foot ? vp->WorkPos.y + vp->WorkSize.y - 8 : vp->WorkPos.y + 8),
                            ImGuiCond_Always, ImVec2(right ? 1.0f : 0.0f, foot ? 1.0f : 0.0f));
    ImGui::SetNextWindowBgAlpha(0.35f);
    ImGui::Begin("##clock", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextUnformatted(clock_text(local.hour, local.minute, format == SDL_TIME_FORMAT_12HR, window_.has_battery() ? window_.battery_percent() : -1).c_str());
    ImGui::End();
}
void Menu::overlay_options() {
    static const char* const kPlaces[] = {"Off", "Top left", "Top right", "Bottom left", "Bottom right"};
    int place = int(s_.clock);
    if (list("The time and the battery", &place, kPlaces, 5)) s_.clock = platform::Settings::Clock(place), changed();
    resets(&platform::Settings::clock);
    if (!s_.performance_overlay) return;
    static const char* const kCorners[] = {"Top left", "Top right", "Bottom left", "Bottom right"};
    int corner = int(s_.overlay_corner);
    if (list("Their corner", &corner, kCorners, 4)) s_.overlay_corner = platform::Settings::Corner(corner), changed();
    resets(&platform::Settings::overlay_corner);
    if (ImGui::Checkbox("Only the pictures a second", &s_.overlay_short)) changed();
    resets(&platform::Settings::overlay_short);
}

// --------------------------------------------------------------- screenshots
void Menu::screenshot_options() {
#if !defined(QILIN_MENU_HANDHELD)
    if (ImGui::Button("Open the screenshots folder")) open_folder(folder_ / "screenshots");
#endif
    const MuteButton* const now = mute_button(std::string_view(s_.screenshot_button));
    if (begin_list("Screenshot with a controller button", now ? now->label : "No button")) {
        if (ImGui::Selectable("No button", !now)) s_.screenshot_button.clear(), changed();
        for (const MuteButton& b : kMuteButtons)
            if (ImGui::Selectable(b.label, now == &b)) s_.screenshot_button = b.name, changed();
        end_list();
    }
    resets(&platform::Settings::screenshot_button);
    if (now && s_.screenshot_button == s_.mute_button) warn("This button mutes the sound: choose another one here or on the Game page.");
    else if (now && (now->button == SDL_GAMEPAD_BUTTON_LEFT_STICK || now->button == SDL_GAMEPAD_BUTTON_RIGHT_STICK)) dim("(the game sees this button too)");
}
bool Menu::screenshot_pressed(const SDL_Event& e) const {
    if (open_ || capture_ >= 0 || s_.screenshot_button.empty() || e.type != SDL_EVENT_GAMEPAD_BUTTON_DOWN || (input_ && !input_->focused())) return false;
    const MuteButton* const b = mute_button(std::string_view(s_.screenshot_button));
    return b && int(b->button) == int(e.gbutton.button);
}

// --------------------------------------------------------------- controllers
// What a player in the middle of the game wants to know of the one in their hands.
void Menu::controller_news(const SDL_Event& e) {
    if (e.type == SDL_EVENT_JOYSTICK_BATTERY_UPDATED) {
        const auto told = std::ranges::find(low_pads_, uint32_t(e.jbattery.which));
        if (e.jbattery.state != SDL_POWERSTATE_ON_BATTERY || e.jbattery.percent > 25) {
            if (told != low_pads_.end()) low_pads_.erase(told);
        } else if (e.jbattery.percent >= 0 && e.jbattery.percent <= 15 && told == low_pads_.end()) {
            low_pads_.push_back(uint32_t(e.jbattery.which));
            banner("The controller's battery is low: " + std::to_string(e.jbattery.percent) + "%.", "battery");
        }
    } else if (e.type == SDL_EVENT_GAMEPAD_REMOVED && !s_.auto_pause && !touch_device_) {
        banner("A controller is gone.", "controller");  // (with auto_pause the menu opens instead)
    }
}

// --------------------------------------------------- the first start
// What matters before the game begins, on one page; the rest keeps its defaults.
void Menu::welcome_page() {
    ImGui::TextWrapped("Welcome aboard! A few things before the game begins. F1 (controller: Back + Start) opens the settings at any time to change them.");
    ImGui::Spacing();
    menu_language_list();
    {
        int size = int(s_.menu_size);
        if (ImGui::SliderInt("Size of this menu", &size, 75, 200, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.menu_size = uint32_t(size), changed();
        if (!ImGui::IsItemActive()) menu_size_ = s_.menu_size;
    }
    if (!platform::Window::in_game_mode()) {
        bool full = window_.fullscreen();
        if (ImGui::Checkbox("Full screen (F11 or Alt+Enter)", &full)) window_.request_fullscreen(full);
    }
    ImGui::SeparatorText("The picture");
    const bool original = s_.aspect_w == 4 && s_.aspect_h == 3;
    if (ImGui::RadioButton("It fills the screen and shows more at the sides", !original)) s_.aspect_w = s_.aspect_h = 0, changed();
    if (ImGui::RadioButton("4:3, as in the original game", original)) s_.aspect_w = 4, s_.aspect_h = 3, changed();
    ImGui::SeparatorText("Autosave");
    auto& play = s_.play;
    bool saves = play.autosave_ports && play.autosave_quit;
    if (ImGui::Checkbox("When I leave a port, and when I close the game at sea", &saves)) play.autosave_ports = play.autosave_quit = saves, changed();
    play_note("In slots 13 to 15 of the game's Load page, one after the other. A save of your own there is left alone.");
    ImGui::Spacing();
    help_choices();
    ImGui::Spacing();
    if (ImGui::Button("Play")) close_asked_ = true;
    if (focus_welcome_) ImGui::SetKeyboardFocusHere(-1), focus_welcome_ = false;
    ImGui::SameLine();
    if (ImGui::Button("All settings")) welcome_ = false, focus_next_ = true;
}
