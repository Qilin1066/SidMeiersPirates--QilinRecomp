// The photo mode: the game stands still, and its last picture is seen from elsewhere (host/photo.hpp), with colours, a
// shape, a frame and a line of writing of the player's choice. Nothing of it reaches the game. Included by menu.cpp, in
// its namespace.

namespace {
const char* const kPhotoShapes[PhotoDress::kShapes] = {"The whole picture", "16:9", "21:9", "3:2", "4:3", "Square", "4:5, upright", "9:16, upright"};
const char* const kPhotoFrames[PhotoDress::kFrames] = {"No frame", "White rim", "Black rim", "Postcard", "Parchment", "Film bars"};
ImU32 colour_of(const PhotoColour& c, uint32_t alpha = 255) { return IM_COL32(c[0], c[1], c[2], alpha); }
}  // namespace

// The photo mode as the player asks for it: the game goes on for the few steps it takes, and open_photo comes.
void Menu::ask_photo(uint32_t later) {
    if (!hooks_.photo || !hooks_.photo_draw) return;
    if (open_) return void(photo_later_ = close_asked_ = true);  // (and then)
    photo_wait_ = SDL_GetTicks() + 3000 + later;
    hooks_.photo(later);
}

void Menu::open_photo() {
    photo_wait_ = 0;
    if (!ok_ || gone_) return;
    if (!hooks_.photo_draw(renderer_, {}, false)) return photo_failed();
    if (!open_) toggle();
    photo_ = true, photo_panel_ = true, photo_left_ = 3, photo_note_.clear();
    if (!std::exchange(photo_goes_on_, false)) sight_ = {};
    photo_words_ = s_.pictures.photo_caption || photo_words_.empty() ? picture_words().line() : photo_words_;
    std::snprintf(photo_line_.data(), photo_line_.size(), "%s", photo_words_.c_str());
    photo_colours();
}

void Menu::look_for_photo() {
    if (!photo_wait_ || open_) return;
    if (hooks_.photo_ready && hooks_.photo_ready()) return open_photo();
    if (SDL_GetTicks() > photo_wait_) photo_failed();
}

void Menu::photo_failed() {
    photo_wait_ = 0, photo_goes_on_ = false;
    if (hooks_.photo_over) hooks_.photo_over();
    banner("The photo mode needs a scene of the game's world: there is none to turn to here.", "photo");
}

// However the menu is closed.
void Menu::leave_photo() {
    if (!std::exchange(photo_, false)) return;
    if (hooks_.photo_over) hooks_.photo_over();
    changed();  // (the picture's own colours again)
}

void Menu::photo_colours() {
    if (!photo_) return;
    gfx::Picture p = renderer_.picture();
    const auto with = [](uint32_t own, int32_t look) { return float(own) / 100 * float(look) / 100; };
    p.brightness = with(s_.brightness, look_.brightness), p.contrast = with(s_.contrast, look_.contrast), p.saturation = with(s_.saturation, look_.saturation);
    p.warmth = std::clamp(float(s_.warmth + look_.warmth) / 100, -1.0f, 1.0f), p.sepia = std::clamp(float(int32_t(s_.sepia) + look_.sepia) / 100, 0.0f, 1.0f);
    renderer_.set_picture(p);
}

// The picture under the panel, in place of the last one shown again. False: the menu is open as ever.
bool Menu::show_photo() {
    if (!photo_ || !open_) return false;
    if (std::exchange(photo_shoot_, false)) shoot_photo();
    if (sight_ != sight_drawn_) photo_left_ = renderer_.picture().fsr3 ? 24 : 2, sight_drawn_ = sight_;
    if (!photo_left_) return false;
    --photo_left_;
    return hooks_.photo_draw(renderer_, sight_, true);
}

// The photo at the size asked for: drawn so for a moment, in pieces where that is more than a picture can be.
void Menu::shoot_photo() {
    const uint32_t size = s_.pictures.photo_size, parts = size == 8 ? 2 : 1, times = size / parts;
    const gfx::Picture& p = renderer_.picture();
    const uint32_t rounds = p.fsr3 ? 24 : 3;
    uint32_t window_w = 0, window_h = 0;
    window_.pixel_size(&window_w, &window_h);
    if (size > 1 && hooks_.resolution) {
        platform::Settings larger = s_;
        larger.resolution = times;
        uint32_t x = 1, y = 1;
        platform::resolution_scale(larger, p.aspect, hooks_.height * times, &x, &y, hooks_.height);
        hooks_.resolution(x, y);
    }
    gfx::Image whole;
    for (uint32_t part = 0; part < parts * parts; ++part) {
        PhotoSight sight = sight_;
        sight.parts = parts, sight.part_x = part % parts, sight.part_y = part / parts;
        if (parts > 1) sight.signs = false;
        bool drawn = true;
        for (uint32_t k = 0; k < rounds && drawn; ++k) drawn = hooks_.photo_draw(renderer_, sight, false);
        if (!drawn) break;
        const uint32_t lines = std::max(hooks_.height * renderer_.resolution_scale_y(), size > 1 ? 1u : window_h);
        const uint32_t across = uint32_t(std::lround(float(lines) * p.aspect));
        gfx::Image piece = renderer_.read_presented(across, lines);
        if (piece.rgba.empty()) break;
        if (parts == 1) {
            whole = std::move(piece);
            break;
        }
        if (!part) whole.width = piece.width * parts, whole.height = piece.height * parts, whole.rgba.resize(size_t(whole.width) * whole.height * 4);
        if (piece.width * parts != whole.width || piece.height * parts != whole.height) return photo_taken({});
        for (uint32_t y = 0; y < piece.height; ++y)
            std::copy_n(piece.rgba.begin() + std::ptrdiff_t(size_t(y) * piece.width * 4), size_t(piece.width) * 4,
                        whole.rgba.begin() + std::ptrdiff_t(((size_t(sight.part_y) * piece.height + y) * whole.width + size_t(sight.part_x) * piece.width) * 4));
    }
    if (size > 1) changed(), photo_colours();  // (the size as it was)
    photo_left_ = 3;
    photo_taken(std::move(whole));
}

void Menu::photo_taken(gfx::Image picture) {
    for (size_t k = 3; k < picture.rgba.size(); k += 4) picture.rgba[k] = 255;
    if (!picture.rgba.empty()) {
        dress_photo(picture, dress_);
        if (s_.pictures.photo_caption) write_on(picture, photo_line_.data());
    }
    const std::string file = keep_picture(std::move(picture), photo_line_.data());
    photo_note_ = file.empty() ? "The photo couldn't be saved." : "Photo: screenshots/" + file;
}

// A line of writing on a photo, in the menu's letters.
void Menu::write_on(gfx::Image& picture, const char* words) {
    const PhotoBox whole{0, 0, float(picture.width), float(picture.height)};
    const PhotoWriting to = photo_writing(photo_frame(dress_.frame, whole), whole);
    ImFont* const font = touch_font_ ? touch_font_ : ::ImGui::GetFont();
    if (!font || !words[0]) return;
    float size = std::clamp(to.size, 8.0f, 256.0f);
    const float wide = font->CalcTextSizeA(size, FLT_MAX, 0, words).x, room = 0.92f * whole.width();
    if (wide > room) size *= room / wide;
    ImFontBaked* const baked = font->GetFontBaked(size);
    if (!baked) return;
    const std::string line(words);
    for (const char* at = line.c_str(); *at;)
        if (const Uint32 c = SDL_StepUTF8(&at, nullptr)) (void)baked->FindGlyph(ImWchar(c));  // (the letters' picture may be another after each)
    const ImTextureData* const letters = font->OwnerAtlas->TexData;
    if (!letters || !letters->Pixels) return;
    const float scale = size / baked->Size;
    for (const int layer : {0, 1}) {
        if (!layer && !to.shadow) continue;
        const float off = layer ? 0 : std::max(size / 16, 1.0f);
        float x = to.middle ? to.x - font->CalcTextSizeA(size, FLT_MAX, 0, words).x / 2 : to.x;
        for (const char* at = line.c_str(); *at;) {
            const Uint32 c = SDL_StepUTF8(&at, nullptr);
            if (!c) break;
            const ImFontGlyph* const glyph = baked->FindGlyph(ImWchar(c));
            if (!glyph) continue;
            if (glyph->Visible) {
                const auto place = [](float part, int of) { return int(std::lround(part * float(of))); };
                const int left = place(glyph->U0, letters->Width), top = place(glyph->V0, letters->Height);
                const int across = place(glyph->U1, letters->Width) - left, down = place(glyph->V1, letters->Height) - top;
                std::vector<uint8_t> cover;
                for (int py = 0; py < down; ++py)
                    for (int px = 0; px < across; ++px) {
                        const unsigned char* const pixel = letters->Pixels + (size_t(top + py) * size_t(letters->Width) + size_t(left + px)) * size_t(letters->BytesPerPixel);
                        cover.push_back(pixel[letters->BytesPerPixel - 1]);
                    }
                if (across > 0 && down > 0)
                    print_letter(picture, cover, uint32_t(across), uint32_t(down), x + glyph->X0 * scale + off, to.y + glyph->Y0 * scale + off, layer ? to.colour : PhotoColour{0, 0, 0});
            }
            x += glyph->AdvanceX * scale;
        }
    }
}

// The photo as it will be, over the window: what is cut off is dark.
void Menu::draw_photo_sheet() {
    const ImGuiViewport* const vp = ::ImGui::GetMainViewport();
    ImDrawList* const dl = ::ImGui::GetBackgroundDrawList();
    const auto shown = renderer_.shown(uint32_t(vp->Size.x), uint32_t(vp->Size.y));
    const float w = shown.width ? float(shown.width) : vp->Size.x, h = shown.height ? float(shown.height) : vp->Size.y;
    const ImVec2 from(vp->Pos.x + float(shown.x), vp->Pos.y + float(shown.y));
    const PhotoBox cut = photo_cut(dress_.shape, w, h);
    const auto box = [&](float l, float t, float r, float b, ImU32 colour) {
        if (r > l && b > t) dl->AddRectFilled(ImVec2(from.x + l, from.y + t), ImVec2(from.x + r, from.y + b), colour);
    };
    const auto around = [&](const PhotoBox& outer, const PhotoBox& inner, ImU32 colour) {
        box(outer.left, outer.top, outer.right, inner.top, colour), box(outer.left, inner.bottom, outer.right, outer.bottom, colour);
        box(outer.left, inner.top, inner.left, inner.bottom, colour), box(inner.right, inner.top, outer.right, inner.bottom, colour);
    };
    if (dress_.corners) {  // (squares, each as dark as its corners are)
        constexpr int kSteps = 24;
        const auto dark = [&](int x, int y) {
            return IM_COL32(0, 0, 0, int(255 * (1 - photo_light(dress_.corners, float(x) / kSteps * 2 - 1, float(y) / kSteps * 2 - 1))));
        };
        for (int y = 0; y < kSteps; ++y)
            for (int x = 0; x < kSteps; ++x)
                dl->AddRectFilledMultiColor(ImVec2(from.x + cut.left + cut.width() * float(x) / kSteps, from.y + cut.top + cut.height() * float(y) / kSteps),
                                            ImVec2(from.x + cut.left + cut.width() * float(x + 1) / kSteps, from.y + cut.top + cut.height() * float(y + 1) / kSteps),
                                            dark(x, y), dark(x + 1, y), dark(x + 1, y + 1), dark(x, y + 1));
    }
    const PhotoFrame frame = photo_frame(dress_.frame, cut);
    if (dress_.frame != PhotoDress::Frame::None) {
        around(cut, frame.inner, colour_of(frame.colour));
        if (frame.line > 0)
            dl->AddRect(ImVec2(from.x + cut.left + frame.line, from.y + cut.top + frame.line), ImVec2(from.x + cut.right - frame.line, from.y + cut.bottom - frame.line),
                        colour_of(frame.line_colour), 0, std::max(frame.line / 8, 1.0f));
    }
    if (s_.pictures.photo_caption && photo_line_[0]) {
        const PhotoWriting to = photo_writing(frame, cut);
        ImFont* const font = touch_font_ ? touch_font_ : ::ImGui::GetFont();
        float size = to.size;
        const float wide = font->CalcTextSizeA(size, FLT_MAX, 0, photo_line_.data()).x;
        if (wide > 0.92f * cut.width()) size *= 0.92f * cut.width() / wide;
        const ImVec2 at(from.x + to.x - (to.middle ? font->CalcTextSizeA(size, FLT_MAX, 0, photo_line_.data()).x / 2 : 0), from.y + to.y);
        if (to.shadow) dl->AddText(font, size, ImVec2(at.x + size / 16, at.y + size / 16), IM_COL32(0, 0, 0, 255), photo_line_.data());
        dl->AddText(font, size, at, colour_of(to.colour), photo_line_.data());
    }
    if (dress_.shape != PhotoDress::Shape::Whole) around({0, 0, w, h}, cut, IM_COL32(0, 0, 0, 190));
    if (s_.pictures.photo_thirds)
        for (const float k : {1.0f / 3, 2.0f / 3}) {
            const float x = from.x + cut.left + cut.width() * k, y = from.y + cut.top + cut.height() * k;
            dl->AddLine(ImVec2(x, from.y + cut.top), ImVec2(x, from.y + cut.bottom), IM_COL32(255, 255, 255, 110));
            dl->AddLine(ImVec2(from.x + cut.left, y), ImVec2(from.x + cut.right, y), IM_COL32(255, 255, 255, 110));
        }
}

// The camera by the mouse, a finger, the keys or a controller's right stick and triggers, outside the panel.
void Menu::turn_photo() {
    const ImGuiIO& io = ::ImGui::GetIO();
    const ImGuiViewport* const vp = ::ImGui::GetMainViewport();
    const float a_screen = 1 / std::max(vp->Size.y, 1.0f), slow = 1 / sight_.zoom;
    PhotoSight to = sight_;
    if (!io.WantCaptureMouse || photo_drag_) {
        const bool left = ::ImGui::IsMouseDown(ImGuiMouseButton_Left), right = ::ImGui::IsMouseDown(ImGuiMouseButton_Right) || ::ImGui::IsMouseDown(ImGuiMouseButton_Middle);
        photo_drag_ = (left || right) && (photo_drag_ || ::ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ::ImGui::IsMouseClicked(ImGuiMouseButton_Right) ||
                                          ::ImGui::IsMouseClicked(ImGuiMouseButton_Middle));
        if (photo_drag_ && left) to.turn -= 60 * slow * io.MouseDelta.x * a_screen, to.tilt += 60 * slow * io.MouseDelta.y * a_screen;
        else if (photo_drag_) to.move(-slow * io.MouseDelta.x * a_screen, slow * io.MouseDelta.y * a_screen, 0);
        if (io.MouseWheel != 0 && !io.WantCaptureMouse) to.zoom *= std::pow(1.1f, io.MouseWheel);
    }
    const float step = std::min(io.DeltaTime, 0.1f);
    if (!io.WantTextInput) {
        const auto held = [](ImGuiKey less, ImGuiKey more) { return float(::ImGui::IsKeyDown(more)) - float(::ImGui::IsKeyDown(less)); };
        const float quick = io.KeyShift ? 3.0f : 1.0f;
        to.move(0.3f * quick * step * held(ImGuiKey_A, ImGuiKey_D), 0.3f * quick * step * held(ImGuiKey_F, ImGuiKey_R), 0.3f * quick * step * held(ImGuiKey_S, ImGuiKey_W));
        to.lean += 30 * quick * step * held(ImGuiKey_Q, ImGuiKey_E);
        if (::ImGui::IsKeyPressed(ImGuiKey_H, false)) photo_panel_ = !photo_panel_;
    }
    const auto pad = [&](ImGuiKey key) { return (io.BackendFlags & ImGuiBackendFlags_HasGamepad) ? ::ImGui::GetKeyData(key)->AnalogValue : 0.0f; };
    to.turn += 45 * slow * step * (pad(ImGuiKey_GamepadRStickRight) - pad(ImGuiKey_GamepadRStickLeft));
    to.tilt += 45 * slow * step * (pad(ImGuiKey_GamepadRStickUp) - pad(ImGuiKey_GamepadRStickDown));
    to.zoom *= std::pow(2.0f, step * (pad(ImGuiKey_GamepadR2) - pad(ImGuiKey_GamepadL2)));
    if (!nav_busy_) {
        if (::ImGui::IsKeyPressed(ImGuiKey_GamepadFaceLeft, false)) photo_shoot_ = true;
        if (::ImGui::IsKeyPressed(ImGuiKey_GamepadFaceUp, false)) photo_panel_ = !photo_panel_;
        if (::ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) close_asked_ = true;
    }
    to.keep_within();
    if (to != sight_) used_at_ = SDL_GetTicks();
    sight_ = to;
}

void Menu::draw_photo() {
    draw_photo_sheet();
    turn_photo();
    if (!photo_panel_) {
        nav_busy_ = false;
        if (finger_menu_ && ::ImGui::IsMouseClicked(ImGuiMouseButton_Left)) photo_panel_ = true;  // (a finger has no H)
        return;
    }
    const ImGuiViewport* const vp = ::ImGui::GetMainViewport();
    const float em = ::ImGui::GetFontSize(), width = std::min(22 * em, 0.6f * vp->WorkSize.x);
    ::ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x - 0.5f * em, vp->WorkPos.y + 0.5f * em), ImGuiCond_Always, ImVec2(1, 0));
    ::ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0), ImVec2(width, vp->WorkSize.y - em));
    ::ImGui::SetNextWindowSize(ImVec2(width, 0));
    ::ImGui::SetNextWindowBgAlpha(0.85f);
    if (std::exchange(focus_next_, false)) ::ImGui::SetNextWindowFocus();
    ::ImGui::Begin("##photo", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ::ImGui::PushItemWidth(0.45f * width);
    photo_options();
    ::ImGui::PopItemWidth();
    nav_busy_ = ::ImGui::IsAnyItemActive() || ::ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup) || pad_quiet_;
    ::ImGui::End();
}

void Menu::photo_options() {
    ImGui::SeparatorText("Photo mode");
    if (ImGui::Button("Take the photo")) photo_shoot_ = true;
    beside(button_width("Back to the game"));
    if (ImGui::Button("Back to the game")) close_asked_ = true;
    if (!photo_note_.empty()) ImGui::TextUnformatted(photo_note_.c_str());
    if (ImGui::Button("A moment later")) photo_goes_on_ = true, photo_later_ = true, close_asked_ = true;
    beside(button_width("Hide this panel"));
    if (ImGui::Button("Hide this panel")) photo_panel_ = false;
    dim(finger_menu_ ? "Drag over the picture to turn the camera. A touch brings a hidden panel back."
                     : "Drag: turn. Right button: move. Wheel: zoom. W A S D R F: move, Q E: lean, H: this panel. Controller: right stick and triggers, X takes the photo, Y hides this.");

    ImGui::SeparatorText("The camera");
    const auto degrees = [&](const char* label, float* value, float most) { (void)ImGui::SliderFloat(label, value, -most, most, "%.0f", ImGuiSliderFlags_AlwaysClamp); };
    degrees("Turn", &sight_.turn, PhotoSight::kMostTurn), degrees("Up and down", &sight_.tilt, PhotoSight::kMostTilt), degrees("Lean", &sight_.lean, 180);
    (void)ImGui::SliderFloat("Zoom", &sight_.zoom, PhotoSight::kLeastZoom, PhotoSight::kMostZoom, "%.2f", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
    const auto way = [&](const char* label, float* value) {
        float percent = 100 * *value;
        if (ImGui::SliderFloat(label, &percent, -100 * PhotoSight::kMostWay, 100 * PhotoSight::kMostWay, "%.0f", ImGuiSliderFlags_AlwaysClamp)) *value = percent / 100;
    };
    way("Nearer", &sight_.ahead), way("Sideways", &sight_.across), way("Height", &sight_.up);
    (void)ImGui::Checkbox("Turn around what is in the middle", &sight_.around);
    if (ImGui::Button("The camera as the game has it")) sight_ = {.signs = sight_.signs};

    ImGui::SeparatorText("The look");
    const auto known = std::ranges::find(kPhotoLooks, look_);
    bool coloured = false;
    if (begin_list("Colours", known == kPhotoLooks.end() ? "My own" : known->name)) {
        for (const PhotoLook& each : kPhotoLooks)
            if (ImGui::Selectable(each.name, each == look_)) look_ = each, coloured = true;
        end_list();
    }
    if (ImGui::CollapsingHeader("Mix the colours")) {
        const auto part = [&](const char* label, int32_t* value, int least, int most) {
            int now = *value;
            if (ImGui::SliderInt(label, &now, least, most, "%d%%", ImGuiSliderFlags_AlwaysClamp)) *value = now, coloured = true;
        };
        part("Brightness", &look_.brightness, 50, 150), part("Contrast", &look_.contrast, 50, 150), part("Saturation", &look_.saturation, 0, 200);
        part("Warmth", &look_.warmth, -100, 100), part("Old print's brown", &look_.sepia, 0, 100);
    }
    if (coloured) photo_colours(), photo_left_ = std::max(photo_left_, 1u);
    int corners = int(dress_.corners);
    if (ImGui::SliderInt("Darker corners", &corners, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) dress_.corners = uint32_t(corners);
    int shape = int(dress_.shape), frame = int(dress_.frame);
    if (list("Shape", &shape, kPhotoShapes, PhotoDress::kShapes)) dress_.shape = PhotoDress::Shape(shape);
    if (list("Frame", &frame, kPhotoFrames, PhotoDress::kFrames)) dress_.frame = PhotoDress::Frame(frame);

    ImGui::SeparatorText("The photo");
    auto& pics = s_.pictures;
    static const char* const kSizes[] = {"As the window", "Twice the game's size", "Four times the game's size", "Eight times, in four pieces"};
    int size = pics.photo_size == 8 ? 3 : pics.photo_size == 4 ? 2 : pics.photo_size == 2 ? 1 : 0;
    if (list("Size", &size, kSizes, hooks_.resolution ? 4 : 1)) pics.photo_size = 1u << size;
    (void)ImGui::Checkbox("The game's own signs too", &sight_.signs);
    (void)ImGui::Checkbox("A line of writing", &pics.photo_caption);
    if (pics.photo_caption) (void)ImGui::InputText("##line", photo_line_.data(), photo_line_.size());
    (void)ImGui::Checkbox("Lines at the thirds", &pics.photo_thirds);
}
