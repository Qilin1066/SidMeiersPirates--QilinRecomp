// More of the Controls page (menu.cpp includes it): the player's own keys in each part of the game, what only some
// controllers have, and the list of a scene's keys over the picture.

namespace {
constexpr std::pair<platform::Scene, const char*> kKeyScenes[] = {
    {platform::Scene::Sailing, "Sailing"}, {platform::Scene::Battle, "Ship battle"}, {platform::Scene::Duel, "Sword fight"}, {platform::Scene::Dance, "Dances"},
    {platform::Scene::Land, "Land battle"}, {platform::Scene::Sneaking, "Sneaking"}, {platform::Scene::Screens, "Menus and stories"}};

// The game's own keys for an action: a letter is the one that types it, wherever it is.
std::string usual_key(const platform::SceneAction& action, const std::string& name) {
    return name.size() == 1 ? name : action.presses[1] ? key_label(SDL_GetScancodeName(SDL_Scancode(action.presses[0]))) + name.substr(name.find('+')) : key_label(name);
}
std::string usual_keys(const platform::SceneAction& action) {
    std::string line;
    for (const char* const key : action.usual)
        if (key) line += (line.empty() ? "" : ", ") + usual_key(action, key);
    return line;
}
// Whether the player's `key` is the one the game has as `usual`.
bool is_usual(const char* usual, const std::string& key) {
    const uint16_t press = platform::press_named(key);
    const bool letter = usual[0] >= 'A' && usual[0] <= 'Z' && !usual[1];
    if (!letter) return press && platform::press_named(usual) == press;
    return press < platform::kPressMouseLeft && SDL_GetKeyFromScancode(SDL_Scancode(press), SDL_KMOD_NONE, false) == SDL_Keycode(usual[0] + 32);
}
// What the game itself does in that scene with the key the player gave to something else.
const platform::SceneAction* usual_of(platform::Scene scene, const std::string& key) {
    for (const platform::SceneAction& a : platform::kSceneActions) {
        if (a.scene != scene) continue;
        for (const char* const usual : a.usual)
            if (usual && is_usual(usual, key)) return &a;
    }
    return nullptr;
}
}  // namespace

void Menu::own_key_row(size_t k) {
    using platform::SceneAction;
    const SceneAction& action = platform::kSceneActions[k];
    const int capture = kOwnCapture + int(k);
    ImGui::PushID(capture);
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::TextUnformatted(action.label);
    ImGui::TableSetColumnIndex(1);
    ::ImGui::TextWrapped("%s", usual_keys(action).c_str());
    ImGui::TableSetColumnIndex(2);
    const auto at = s_.own_keys.find(action.name);
    const std::vector<std::string> keys = at == s_.own_keys.end() ? std::vector<std::string>{} : at->second;
    std::string trouble;
    for (size_t n = 0; n < keys.size(); ++n) {
        ImGui::PushID(int(n));
        if (n) beside(button_width(key_label(keys[n]).c_str()));
        // (Chosen: taken away.)
        const bool remove = small_button((key_label(keys[n]) + "##key").c_str()) || ImGui::IsItemClicked(ImGuiMouseButton_Right);
        ImGui::PopID();
        if (remove) {
            auto& list = s_.own_keys[action.name];
            list.erase(list.begin() + std::ptrdiff_t(n));
            if (list.empty()) s_.own_keys.erase(action.name);
            changed();
            break;
        }
        const uint16_t press = platform::press_named(keys[n]);
        for (const SceneAction& other : platform::kSceneActions) {
            const auto its = &other == &action || other.scene != action.scene ? s_.own_keys.end() : s_.own_keys.find(other.name);
            if (its != s_.own_keys.end() && std::ranges::any_of(its->second, [&](const std::string& key) { return platform::press_named(key) == press; }))
                trouble += (trouble.empty() ? "" : "\n") + key_label(keys[n]) + ": " + qilin::text::say("also") + " " + qilin::text::say(other.label);
        }
        if (const SceneAction* const was = usual_of(action.scene, keys[n]); was && was != &action)
            trouble += (trouble.empty() ? "" : "\n") + key_label(keys[n]) + ": " + qilin::text::say("no longer") + " " + qilin::text::say(was->label);
    }
    if (!keys.empty()) beside(button_width("Add"));
    if (capture_ == capture) warn("Press a key (Esc: cancel)");
    else if (small_button("Add")) capture_ = capture, capture_pad_ = false, capture_until_ = SDL_GetTicks() + 5000, note_.clear();
    if (!trouble.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 0.85f, 0.4f, 1));
        ::ImGui::TextWrapped("%s", trouble.c_str());
        ImGui::PopStyleColor();
    }
    ImGui::PopID();
}

void Menu::own_keys_list() {
    if (ImGui::Checkbox("In menus the wheel goes up and down", &s_.wheel_chooses)) changed();
    resets(&platform::Settings::wheel_chooses);
    if (ImGui::Checkbox("The ship follows the held button", &s_.follow_pointer)) changed();
    resets(&platform::Settings::follow_pointer);
    dim_beside("(the left mouse button or a finger; in a town to sneak through the captain walks to it)");
    if (ImGui::Checkbox("One press turns, the next ends it", &s_.taps_hold)) changed();
    resets(&platform::Settings::taps_hold);
    dim_beside("(the helm, and walking and running in a town to sneak through)");
    int bounce = int(s_.key_bounce);
    if (ImGui::SliderInt("Ignore a second press within", &bounce, 0, 500, "%d ms", ImGuiSliderFlags_AlwaysClamp)) s_.key_bounce = uint32_t(bounce), changed();
    resets(&platform::Settings::key_bounce);
    dim_beside("(for keys that chatter and hands that tremble)");
#if defined(_WIN32)
    if (ImGui::Checkbox("Sticky Keys don't ask while I play", &s_.quiet_sticky)) changed();
    resets(&platform::Settings::quiet_sticky);
    dim_beside("(Windows offers them for Shift pressed five times)");
#endif
#if !defined(QILIN_MENU_HANDHELD)
    if (ImGui::Checkbox("The Windows key stays in the game", &s_.keep_system_keys)) changed();
    resets(&platform::Settings::keep_system_keys);
#endif
    static const char* const kHelps[] = {"Off", "For a while as a scene begins", "Always"};
    int help = int(s_.key_help);
    if (list("Show the keys over the picture", &help, kHelps, 3)) s_.key_help = platform::Settings::KeyHelp(help), help_scene_ = platform::Scene::Any, changed();
    resets(&platform::Settings::key_help);
    if (!ImGui::CollapsingHeader("My own keys in each part of the game")) return;
    dim("They work beside the game's own. Choose one to take it away.");
    // A set of keys made ready is added, and its keys taken from what they were for in the same scene.
    if (begin_list("Add a set", "Choose")) {
        for (const platform::KeySet& set : platform::kKeySets)
            if (ImGui::own_choice(set.name)) {
                for (size_t n = 0; n < set.count; ++n) {
                    const auto& line = set.lines[n];
                    const platform::SceneAction* const action = platform::scene_action(line.action);
                    for (const platform::SceneAction& other : platform::kSceneActions)
                        if (const auto its = s_.own_keys.find(other.name); other.scene == action->scene && its != s_.own_keys.end()) {
                            std::erase(its->second, line.key);
                            if (its->second.empty()) s_.own_keys.erase(its);
                        }
                    s_.own_keys[line.action].emplace_back(line.key);
                }
                changed();
            }
        end_list();
    }
    if (!s_.own_keys.empty()) {
        beside(button_width("Take them all away"));
        if (ImGui::Button("Take them all away")) s_.own_keys.clear(), changed();
    }
    for (const auto& [scene, name] : kKeyScenes) {
        ImGui::PushID(int(scene));
        if (ImGui::TreeNode(name)) {
            if (ImGui::BeginTable("##own", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH)) {
                for (size_t k = 0; k < platform::kSceneActionCount; ++k)
                    if (platform::kSceneActions[k].scene == scene) own_key_row(k);
                ImGui::EndTable();
            }
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
}

void Menu::more_pad_settings() {
    int point = int(s_.trigger_point);
    if (ImGui::SliderInt("Triggers press at", &point, 10, 90, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.trigger_point = uint32_t(point), changed();
    resets(&platform::Settings::trigger_point);
    if (ImGui::Checkbox("A button held strikes again and again", &s_.strike_again)) changed();
    resets(&platform::Settings::strike_again);
    dim_beside("(sword blows, broadsides and volleys)");
    if (ImGui::Checkbox("Back held gives four buttons a second use at sea", &s_.back_layer)) changed();
    resets(&platform::Settings::back_layer);
    if (s_.back_layer) dim("(A: back to the ship, X: quick save, Y: quick load, B: quest log)");
    if (hooks_.rumble && s_.rumble) {
        if (ImGui::Checkbox("Rumble with every loud sound", &s_.rumble_more)) changed();
        resets(&platform::Settings::rumble_more);
        dim_beside("(the game itself has it in ship battles alone)");
    }
    static const char* const kGyros[] = {"Off", "In menus and battles on land", "Always"};
    int gyro = int(s_.gyro);
    if (list("Turning the controller moves the pointer", &gyro, kGyros, 3)) s_.gyro = platform::Settings::Gyro(gyro), changed();
    resets(&platform::Settings::gyro);
    if (ImGui::Checkbox("Tilting steers the ship", &s_.tilt_steers)) changed();
    resets(&platform::Settings::tilt_steers);
    dim_beside("(a controller with motion sensors, or the phone itself)");
    if (!ImGui::CollapsingHeader("Paddles and other extra buttons")) return;
    for (size_t k = 0; k < std::size(s_.extra_keys); ++k) {
        const int capture = kExtraCapture + int(k);
        ImGui::PushID(capture);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(pad_label(platform::Control(platform::kExtraPaddle1 + k)));
        auto& keys = s_.extra_keys[k];
        for (size_t n = 0; n < keys.size(); ++n) {
            ImGui::PushID(int(n));
            beside(button_width(key_label(keys[n]).c_str()));
            const bool remove = small_button((key_label(keys[n]) + "##key").c_str());
            ImGui::PopID();
            if (!remove) continue;
            keys.erase(keys.begin() + std::ptrdiff_t(n));
            changed();
            break;
        }
        beside(button_width("Add"));
        if (capture_ == capture) warn("Press a key (Esc: cancel)");
        else if (small_button("Add")) capture_ = capture, capture_pad_ = false, capture_until_ = SDL_GetTicks() + 5000, note_.clear();
        ImGui::PopID();
    }
}

// What the keys do where the game is now, by the keys and buttons the player has for it. Empty: not shown.
std::string Menu::help_text() {
    using Help = platform::Settings::KeyHelp;
    if (s_.key_help == Help::Off || !game_) return {};
    const platform::Scene scene = game_->scene();
    const uint64_t now = SDL_GetTicks();
    if (std::exchange(help_scene_, scene) != scene) help_until_ = now + 12'000;
    if (scene == platform::Scene::Any || scene == platform::Scene::Screens || (s_.key_help == Help::Start && now >= help_until_)) return {};
    std::string text;
    // (A key and its word stay on one line, where the font has a blank for that.)
    const auto& fonts = ImGui::GetIO().Fonts->Fonts;
    const char* const blank = !fonts.empty() && fonts[0]->IsGlyphInFont(0xA0) ? "\u00A0" : " ";
    const auto say = [&](const std::string& key, const char* does) {
        text += text.empty() ? "" : "   ";
        for (const char ch : key + ": " + qilin::text::say(does))
            if (ch == ' ') text += blank;
            else text += ch;
    };
    if (controller_plays_) {
        for (uint32_t c = 0; c < platform::kControlCount; ++c)
            if (const char* const does = game_->does(scene, platform::Control(c)); does && s_.pad[c] != platform::kControlCount)
                say(qilin::text::say(pad_label(s_.pad[c])), does);
        if (scene == platform::Scene::Sailing)
            for (const platform::Control c : {platform::kCtlA, platform::kCtlB, platform::kCtlX, platform::kCtlY})
                if (const char* const does = game_->second(c))
                    say(qilin::text::say(pad_label(platform::kCtlBack)) + " + " + qilin::text::say(pad_label(c)), does);
        return text;
    }
    for (const platform::SceneAction& action : platform::kSceneActions) {
        if (action.scene != scene) continue;
        const auto own = s_.own_keys.find(action.name);
        if (own != s_.own_keys.end() && !own->second.empty()) {
            say(key_label(own->second.front()), action.label);
            continue;
        }
        // (The first of the game's that the player hasn't given something else to do.)
        const auto taken = [&](const char* usual) {
            return std::ranges::any_of(platform::kSceneActions, [&](const platform::SceneAction& other) {
                const auto its = other.scene == scene ? s_.own_keys.find(other.name) : s_.own_keys.end();
                return its != s_.own_keys.end() && std::ranges::any_of(its->second, [&](const std::string& key) { return is_usual(usual, key); });
            });
        };
        for (const char* const usual : action.usual)
            if (usual && !taken(usual)) {
                say(usual_key(action, usual), action.label);
                break;
            }
    }
    return text;
}
// Near the bottom, in the middle, above the line the game writes its own words on.
void Menu::draw_help(const std::string& text) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float width = vp->WorkSize.x * 0.6f;
    place_sign("##help", ImVec2(vp->WorkPos.x + vp->WorkSize.x / 2, vp->WorkPos.y + vp->WorkSize.y * 0.92f), ImVec2(0.5f, 1));
    ImGui::SetNextWindowBgAlpha(0.55f);
    ImGui::Begin("##help", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PushTextWrapPos(width);
    sign_font(1);
    ::ImGui::TextUnformatted(text.c_str());
    ::ImGui::PopFont();
    ImGui::PopTextWrapPos();
    ImGui::End();
}
