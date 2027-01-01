// The port's own keyboard for a name (name_keys.hpp), drawn over the game and given the window's events.
// Part of menu.cpp.

// Where it goes: clear of the name, which ends at name_foot_, and of a phone's cutout.
void Menu::place_name_keys() {
    int width = 0, height = 0;
    if (!SDL_GetWindowSize(window_.sdl(), &width, &height) || width <= 0 || height <= 0) return;
    SDL_Rect safe{};
    if (!SDL_GetWindowSafeArea(window_.sdl(), &safe) || safe.w <= 0 || safe.h <= 0) safe = {0, 0, width, height};
    name_keys_.put(NameKeys::place_in(float(safe.x), float(safe.y), float(safe.w), float(safe.h), name_foot_));
}

void Menu::name_typed(bool typed, float foot) { typing_ = typed, name_foot_ = foot; }

// A finger, the mouse or a remote on it. What isn't for it goes on to the game: a real keyboard's letters always do.
bool Menu::name_keys_event(const SDL_Event& e) {
    const uint64_t now = SDL_GetTicks();
    int width = 0, height = 0;
    switch (e.type) {
        case SDL_EVENT_FINGER_DOWN:
            if (e.tfinger.touchID == SDL_MOUSE_TOUCHID || !SDL_GetWindowSize(window_.sdl(), &width, &height)) return false;
            if (!name_keys_.down(e.tfinger.x * float(width), e.tfinger.y * float(height), now)) return false;
            name_finger_ = e.tfinger.fingerID;
            touch_last_ = true;
            return true;
        case SDL_EVENT_FINGER_MOTION:
            return name_finger_ && e.tfinger.fingerID == name_finger_;
        case SDL_EVENT_FINGER_UP:
        case SDL_EVENT_FINGER_CANCELED:
            if (!name_finger_ || e.tfinger.fingerID != name_finger_) return false;
            name_finger_ = 0;
            name_keys_.up();
            return true;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
            if (e.button.which == SDL_TOUCH_MOUSEID || e.button.button != SDL_BUTTON_LEFT) return false;
            return name_mouse_ = name_keys_.down(e.button.x, e.button.y, now);
        case SDL_EVENT_MOUSE_BUTTON_UP:
            if (e.button.which == SDL_TOUCH_MOUSEID || e.button.button != SDL_BUTTON_LEFT || !name_mouse_) return false;
            name_mouse_ = false;
            name_keys_.up();
            return true;
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP: {
            if (!touch_device_) return false;
            // A television's remote, all its player has.
            int across = 0, down = 0;
            switch (e.key.scancode) {
                case SDL_SCANCODE_LEFT: across = -1; break;
                case SDL_SCANCODE_RIGHT: across = 1; break;
                case SDL_SCANCODE_UP: down = -1; break;
                case SDL_SCANCODE_DOWN: down = 1; break;
                case SDL_SCANCODE_SELECT: break;
                case SDL_SCANCODE_RETURN:
                case SDL_SCANCODE_KP_ENTER:
                    if (!name_keys_.by_pad()) return false;  // (a real keyboard's, which ends the name)
                    break;
                default: return false;
            }
            if (e.type == SDL_EVENT_KEY_UP) return true;
            if (across || down) name_keys_.go(across, down);
            else if (!e.key.repeat) name_keys_.press_chosen(now);
            return true;
        }
        default: return false;
    }
}

void Menu::draw_name_keys(ImDrawList* to) const {
    using Kind = NameKeys::Kind;
    const NameKeys::Place& at = name_keys_.place();
    const uint64_t now = SDL_GetTicks();
    const float gap = std::max(1.0f, at.key_h * 0.05f), round = at.key_h * 0.14f;
    ImFont* const font = touch_font_ ? touch_font_ : ImGui::GetFont();
    const auto text = [&](float x, float y, float size, ImU32 colour, const char* words, float room) {
        ImVec2 box = font->CalcTextSizeA(size, FLT_MAX, 0.0f, words);
        if (box.x > room) size *= room / box.x, box = font->CalcTextSizeA(size, FLT_MAX, 0.0f, words);
        to->AddText(font, size, ImVec2(std::round(x - box.x / 2), std::round(y - box.y / 2)), colour, words);
    };
    to->AddRectFilled(ImVec2(at.x - 3 * gap, at.y - 3 * gap), ImVec2(at.x + at.key_w * NameKeys::kAcross + 3 * gap, at.y + at.key_h * NameKeys::kDown + 3 * gap),
                      ImGui::GetColorU32(ImGuiCol_WindowBg), round * 1.6f);
    to->AddRect(ImVec2(at.x - 3 * gap, at.y - 3 * gap), ImVec2(at.x + at.key_w * NameKeys::kAcross + 3 * gap, at.y + at.key_h * NameKeys::kDown + 3 * gap),
                ImGui::GetColorU32(ImGuiCol_Border), round * 1.6f, gap / 2);
    const auto keys = name_keys_.keys();
    const ImU32 ink = ImGui::GetColorU32(ImGuiCol_Text), faint = ImGui::GetColorU32(ImGuiCol_Text, 0.6f);
    for (std::size_t k = 0; k < keys.size(); ++k) {
        const NameKeys::Key& key = keys[k];
        const ImVec2 a(at.x + key.x * at.key_w + gap, at.y + key.y * at.key_h + gap);
        const ImVec2 b(at.x + (key.x + key.w) * at.key_w - gap, at.y + (key.y + 1) * at.key_h - gap);
        const ImVec2 mid((a.x + b.x) / 2, (a.y + b.y) / 2);
        const bool on = (key.kind == Kind::Shift && name_keys_.capitals()) || (key.kind == Kind::Accents && name_keys_.accents());
        to->AddRectFilled(a, b, ImGui::GetColorU32(name_keys_.pressed(k, now) ? ImGuiCol_ButtonActive : on ? ImGuiCol_HeaderActive : ImGuiCol_Button), round);
        if (name_keys_.by_pad() && k == name_keys_.chosen())
            to->AddRect(a, b, ImGui::GetColorU32(ImGuiCol_NavCursor), round, std::max(2.0f, gap));
        const float size = at.key_h * 0.52f, u = at.key_h * 0.16f;
        const char* button = nullptr;  // the controller's own for it
        switch (key.kind) {
            case Kind::Letter: {
                char utf8[5] = {};
                ImTextCharToUtf8(utf8, unsigned(name_keys_.letter_on(key)));
                text(mid.x, mid.y, size, ink, utf8, b.x - a.x);
                break;
            }
            case Kind::Shift:
                to->AddTriangleFilled(ImVec2(mid.x, mid.y - 1.4f * u), ImVec2(mid.x + 1.4f * u, mid.y), ImVec2(mid.x - 1.4f * u, mid.y), ink);
                to->AddRectFilled(ImVec2(mid.x - 0.6f * u, mid.y), ImVec2(mid.x + 0.6f * u, mid.y + 1.3f * u), ink);
                button = "Y";
                break;
            case Kind::Delete:
                to->AddTriangleFilled(ImVec2(mid.x - 1.6f * u, mid.y), ImVec2(mid.x - 0.1f * u, mid.y - 1.3f * u), ImVec2(mid.x - 0.1f * u, mid.y + 1.3f * u), ink);
                to->AddRectFilled(ImVec2(mid.x - 0.1f * u, mid.y - 0.5f * u), ImVec2(mid.x + 1.6f * u, mid.y + 0.5f * u), ink);
                button = "B";
                break;
            case Kind::Accents:
                text(mid.x, mid.y, size * 0.8f, ink, name_keys_.accents() ? "a b" : "\u00E1 \u00F1", b.x - a.x);
                button = "LB";
                break;
            case Kind::Space:
                text(mid.x, mid.y, size * 0.8f, ink, qilin::text::say("Space").c_str(), b.x - a.x);
                button = "X";
                break;
            case Kind::Done:
                text(mid.x, mid.y, size * 0.8f, ink, qilin::text::say("Done").c_str(), b.x - a.x);
                button = "START";
                break;
        }
        if (button && name_keys_.by_pad()) {
            const float small = at.key_h * 0.26f;
            to->AddText(font, small, ImVec2(a.x + 2 * gap, a.y + gap), faint, button);
        }
    }
}

void Menu::name_keys_setting() {
    using Show = platform::Settings::NameKeyboard;
    static const char* const kShow[] = {"When there is no other", "Always", "Off"};
    int show = int(s_.name_keyboard);
    if (list("Keyboard for names", &show, kShow, 3)) s_.name_keyboard = Show(show), changed();
    if (s_.name_keyboard == Show::Auto) dim("(on the screen, for a captain's or a ship's name: with a controller, or where the system has none)");
}
