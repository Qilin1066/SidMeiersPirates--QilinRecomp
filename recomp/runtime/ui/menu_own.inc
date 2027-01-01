// Parts of the settings menu that only this project has: an option put back by itself, the player's own sets of
// settings, the window's size, the saves at a glance, what the frame times show. Included by menu.cpp, in its namespace.

// --------------------------------------------------- one option back to its default
const platform::Settings& Menu::usual() {
    static const platform::Settings all = platform::default_settings();
    return all;
}
bool Menu::wants_reset() const {
    if (nav_busy_) return false;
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
void Menu::mark_changed() const {
    const ImVec2 least = ImGui::GetItemRectMin(), most = ImGui::GetItemRectMax();
    const float x = ImGui::GetCursorScreenPos().x, pad = ImGui::GetStyle().WindowPadding.x;
    ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(x - 0.5f * pad, least.y), ImVec2(x - 0.2f * pad, most.y), IM_COL32(255, 217, 102, 255));
    if (!finger_menu_ && !::ImGui::GetCurrentContext()->NavHighlightItemUnderNav && ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
        ImGui::SetTooltip("Not at its default: a right-click or Delete puts it back.");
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
    if (confirmed_button("All pages back to the defaults", "Every setting on the three pages but full screen goes back to its default.", "Reset")) {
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
void Menu::overlay_options() {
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

// --------------------------------------------------------------------- saves
void Menu::saves_list() {
    if (saves_.empty()) return;
    const std::string head = (saves_.size() == 1 ? std::string("1 saved game") : std::to_string(saves_.size()) + " saved games") + "##saves";
    if (ImGui::TreeNode(head.c_str())) {
        for (const platform::saves::Listed& each : saves_) {
            ::ImGui::Bullet();
            if (!each.damage.empty()) {
                warn(each.name + " (" + each.when + "): damaged, " + each.damage + ". An earlier state of it may be in the list below.");
                continue;
            }
            std::string line = each.name + " (" + each.when + ")";
            for (const std::string* part : {&each.title.captain, &each.title.place, &each.title.date})
                if (!part->empty()) line += (part == &each.title.captain ? ": " : ", ") + *part;
            ::ImGui::TextWrapped("%s", line.c_str());
        }
        ImGui::TreePop();
    }
    if (ImGui::Button("Back up the saves now")) {
        std::vector<platform::saves::File> files;
        std::string why;
        std::filesystem::path made;
        if (!platform::saves::collect(platform::saves::game_folder(folder_), files, &why) ||
            !platform::saves::back_up(platform::saves::backup_folder(folder_), files, platform::saves::kKeepBackups, &made, &why))
            saves_note_ = "The saves couldn't be copied to save-backups: " + why;
        else if (made.empty()) saves_note_ = "The newest backup in save-backups has them as they are already.";
        else saves_note_ = "The saves are in " + qilin::utf8_path(made.filename()) + " in save-backups, in the data folder.";
    }
    if (!saves_note_.empty()) warn(saves_note_);
}
