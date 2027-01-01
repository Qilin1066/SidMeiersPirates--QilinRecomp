// For a player who sees or hears little, or whose hands can't do everything (Settings::Access, host/aloud.hpp): its part
// of the Play page, its keys, and what is drawn over the game for it. Included by menu.cpp, in its namespace.

namespace {
constexpr uint32_t kGold = IM_COL32(255, 217, 102, 255), kDark = IM_COL32(0, 0, 0, 200), kPale = IM_COL32(255, 255, 255, 255);
}

// All that helps with one thing, in one press. What the player has chosen otherwise stays.
void Menu::help_choices() {
    platform::Settings::Access& a = s_.access;
    platform::Settings::Play& play = s_.play;
    ImGui::TextUnformatted("Help with everything at once, for somebody who...");
    if (ImGui::Button("sees little")) {
        a.read_game = a.read_pointed = a.read_notices = a.compass = a.tones = a.dark_edge = play.large_text = s_.menu_contrast = true;
        a.sign_size = std::max(a.sign_size, 150u), a.sign_time = std::max(a.sign_time, 200u), s_.pointer_size = std::max(s_.pointer_size, 2u);
        if (a.pointer == platform::Settings::Access::Pointer::Own) a.pointer = platform::Settings::Access::Pointer::Yellow;
        s_.read_aloud = platform::Settings::ReadAloud::Always;
        changed();
    }
    beside(button_width("hears little"));
    if (ImGui::Button("hears little")) a.captions = a.beat = play.duel_hints = play.dance_words = s_.rumble_more = true, changed();
    beside(button_width("has trouble with the keys"));
    if (ImGui::Button("has trouble with the keys")) {
        s_.taps_hold = s_.strike_again = play.dance_early = play.calm_questions = a.corner_menu = true;
        play.duel_speed = std::min(play.duel_speed, 75u), play.battle_speed = std::min(play.battle_speed, 75u), play.sneak_speed = std::min(play.sneak_speed, 75u);
        changed();
    }
    play_note("Each can be changed below, and on the other pages.");
}

void Menu::access_section() {
    using Access = platform::Settings::Access;
    Access& a = s_.access;
    ImGui::SeparatorText("Seeing, hearing and moving");
    help_choices();
    if (platform::speech::available()) {
        if (ImGui::Checkbox("Read the game's stories, questions and answers aloud", &a.read_game)) changed();
        if (ImGui::Checkbox("Read what the pointer rests on", &a.read_pointed)) changed();
        if (ImGui::Checkbox("Read the notices aloud", &a.read_notices)) changed();
        if (ImGui::SliderInt("The voice's speed", &a.read_speed, -10, 10, "%d", ImGuiSliderFlags_AlwaysClamp)) changed();
        int loud = int(a.read_volume);
        if (ImGui::SliderInt("The voice's loudness", &loud, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) a.read_volume = uint32_t(loud), changed();
        if (ImGui::Checkbox("The game is quieter while the voice speaks", &a.read_quiets)) changed();
#if !defined(QILIN_MENU_HANDHELD)
        play_key_row("Read the last text again:", kAgainCapture);
#endif
    }
#if !defined(QILIN_MENU_HANDHELD)
    play_key_row("Say where the ship is:", kWhereCapture);
    play_note("At sea: where she heads, where the wind comes from and the nearest place. Written, and read aloud with the notices.");
#endif
    if (ImGui::Checkbox("Notes for the dance's next step and the opponent's move", &a.tones)) changed();
    play_note("Left and right from that side, forward high, back low, a turn as two notes. In a duel: high to duck, low to jump, two to parry, three rising to thrust.");
    if (ImGui::Checkbox("Notes from where the port of my course lies", &a.beacon)) changed();
    if (ImGui::Checkbox("What is heard in words, on the side it comes from", &a.captions)) changed();
    if (ImGui::Checkbox("The dance's beat to see", &a.beat)) changed();
    if (ImGui::Checkbox("A large compass at sea, with the wind and my course", &a.compass)) changed();
    if (ImGui::Checkbox("A dark edge around the game's writing", &a.dark_edge)) changed();
    int size = int(a.sign_size), stay = int(a.sign_time);
    if (ImGui::SliderInt("Size of these signs and the notices", &size, 100, 250, "%d%%", ImGuiSliderFlags_AlwaysClamp)) a.sign_size = uint32_t(size), changed();
    if (ImGui::SliderInt("How long the notices stay", &stay, 100, 400, "%d%%", ImGuiSliderFlags_AlwaysClamp)) a.sign_time = uint32_t(stay), changed();
    static const char* const kPointers[] = {"Original (the game's own)", "Yellow", "Green", "Pink"};
    int pointer = int(a.pointer);
    if (list("The pointer's colour", &pointer, kPointers, 4)) a.pointer = Access::Pointer(pointer), changed();
#if !defined(QILIN_MENU_HANDHELD)
    play_key_row("Show where the pointer is:", kFindCapture);
#endif
    int rest = int(a.dwell);
    if (ImGui::SliderInt("A resting pointer clicks after", &rest, 0, 5000, rest ? "%d ms" : "never", ImGuiSliderFlags_AlwaysClamp))
        a.dwell = rest < 150 ? 0 : uint32_t(std::max((rest + 50) / 100 * 100, 300)), changed();
    if (ImGui::Checkbox("The pointer held in the top left corner opens this menu", &a.corner_menu)) changed();
}

// The player's keys for these, in play. True: taken.
bool Menu::access_pressed(const SDL_Event& e) {
    if (e.type != SDL_EVENT_KEY_DOWN || open_ || capture_ >= 0 || typing_ || !ok_) return false;
    const auto is = [&](const std::string& key) { return !key.empty() && e.key.scancode == SDL_GetScancodeFromName(key.c_str()); };
    if (is(s_.louder_key) || is(s_.quieter_key)) {
        const uint32_t was = s_.volume;
        s_.volume = is(s_.louder_key) ? std::min(was + 10, 200u) : was - std::min(was, 10u);
        changed();
        if (!e.key.repeat) save();
        banner("Volume: " + std::to_string(s_.volume) + "%", "sound");
        return true;
    }
    if (is(s_.access.again_key)) {
        if (!e.key.repeat && hooks_.read_again) hooks_.read_again();
        return true;
    }
    if (is(s_.access.where_key)) {
        const std::string words = !e.key.repeat && hooks_.where ? hooks_.where() : std::string();
        if (!words.empty()) banner(words, "where");
        return !words.empty() || e.key.repeat;
    }
    if (is(s_.access.find_key)) {
        found_from_ = SDL_GetTicks();
        return true;
    }
    return false;
}

// The signs over the game are as large as the player wants them.
void Menu::sign_font(float times) { ::ImGui::PushFont(nullptr, ::ImGui::GetStyle().FontSizeBase * times * float(s_.access.sign_size) / 100.0f); }

bool Menu::signs_wanted() {
    signs_ = {};
    if (open_) return false;
    if (hooks_.beat) signs_.beat = hooks_.beat();
    if (hooks_.compass) signs_.compass = hooks_.compass();
    if (s_.access.captions && hooks_.heard) signs_.heard = hooks_.heard();
    signs_.finding = found_from_ && SDL_GetTicks() - found_from_ < 1500;
    return signs_.beat || signs_.compass || !signs_.heard.empty() || signs_.finding;
}

void Menu::draw_signs(ImDrawList* to) {
    const ImGuiViewport* const vp = ImGui::GetMainViewport();
    sign_font(1);
    const float line = ::ImGui::GetFontSize(), left = vp->WorkPos.x, top = vp->WorkPos.y, width = vp->WorkSize.x, height = vp->WorkSize.y;
    if (signs_.beat) {  // the measure: a large ring for the beat of the step, smaller ones for the others
        const auto& b = *signs_.beat;
        const float apart = 3.2f * line;
        for (uint32_t k = 0; k < b.beats; ++k) {
            const ImVec2 at(left + width / 2 + (float(k) - float(b.beats - 1) / 2) * apart, top + height * 0.9f);
            const float radius = line * (k == 0 ? 1.3f : 0.8f);
            to->AddCircleFilled(at, radius, k == b.now ? kGold : kDark);
            to->AddCircle(at, radius, kPale, 0, line * 0.12f);
        }
        const float wide = float(b.beats) * apart;
        (void)places_.add({left + width / 2 - wide / 2, top + height * 0.9f - 1.4f * line, wide, 2.8f * line}, true);
    }
    if (signs_.compass) {
        const auto& c = *signs_.compass;
        const float radius = 3.6f * line;
        ImVec2 middle(left + width - radius - 2 * line, top + height * 0.38f);
        const float whole = radius * 1.35f;
        middle.y += places_.add({middle.x - whole, middle.y - whole, 2 * whole, 2 * whole}, false);
        const auto place = [&](float turned, float far) { return ImVec2(middle.x + std::sin(turned) * radius * far, middle.y - std::cos(turned) * radius * far); };
        to->AddCircleFilled(middle, radius * 1.35f, kDark);
        to->AddCircle(middle, radius, kPale, 0, line * 0.12f);
        const ImVec2 north = place(0, 1.17f), letter = ::ImGui::CalcTextSize("N");
        to->AddText(ImVec2(north.x - letter.x / 2, north.y - letter.y / 2), kPale, "N");
        const ImVec2 bow = place(c.heading, 0.95f), one = place(c.heading + 2.6f, 0.6f), two = place(c.heading - 2.6f, 0.6f);
        to->AddTriangleFilled(bow, one, middle, kPale), to->AddTriangleFilled(bow, two, middle, kPale);
        // The wind as an arrow from where it comes; the course as a ring on the edge. (By their shapes, not their colours alone.)
        const ImVec2 from = place(c.wind, 1.3f), head = place(c.wind, 0.75f), a = place(c.wind + 0.16f, 0.98f), b = place(c.wind - 0.16f, 0.98f);
        const uint32_t blue = IM_COL32(120, 200, 255, 255);
        to->AddLine(from, place(c.wind, 0.95f), blue, line * 0.3f);
        to->AddTriangleFilled(head, a, b, blue);
        if (c.course) to->AddCircleFilled(place(*c.course, 1.0f), line * 0.55f, kGold), to->AddCircle(place(*c.course, 1.0f), line * 0.55f, IM_COL32(0, 0, 0, 255), 0, line * 0.1f);
    }
    if (signs_.finding && game_) {  // rings that close in on the pointer
        const auto& p = game_->place();
        const ImVec2 at(p.x + game_->x() * p.w, p.y + game_->y() * p.h);
        const float gone = float(SDL_GetTicks() - found_from_) / 500.0f, radius = line * (1.2f + 9 * (1 - (gone - std::floor(gone))));
        to->AddCircle(at, radius, IM_COL32(0, 0, 0, 255), 0, line * 0.5f);
        to->AddCircle(at, radius, kGold, 0, line * 0.25f);
    }
    ::ImGui::PopFont();
}

// What is heard: each side's from below the middle downwards, with an arrow towards it; where another sign is, past that.
void Menu::draw_heard(ImDrawList* to) {
    if (signs_.heard.empty()) return;
    const ImGuiViewport* const vp = ImGui::GetMainViewport();
    sign_font(1);
    const float line = ::ImGui::GetFontSize(), left = vp->WorkPos.x, top = vp->WorkPos.y, width = vp->WorkSize.x, height = vp->WorkSize.y;
    std::array<float, 3> next{0.55f, 0.72f, 0.55f};
    for (const GameHooks::Heard& each : signs_.heard) {
        const size_t side = size_t(std::clamp(each.side, -1, 1) + 1);
        std::string words = qilin::text::say(each.words);
        if (each.count > 1) words += " x" + std::to_string(each.count);
        words = side == 0 ? "< " + words : side == 2 ? words + " >" : words;
        const ImVec2 size = ::ImGui::CalcTextSize(words.c_str());
        ImVec2 at(left + width * (side == 0 ? 0.02f : side == 2 ? 0.98f : 0.5f) - size.x * float(side) / 2, top + height * next[side]);
        next[side] += 1.5f * line / height;
        at.y += places_.add({at.x - line * 0.4f, at.y - line * 0.15f, size.x + line * 0.8f, size.y + line * 0.3f}, false);
        to->AddRectFilled(ImVec2(at.x - line * 0.4f, at.y - line * 0.15f), ImVec2(at.x + size.x + line * 0.4f, at.y + size.y + line * 0.15f), kDark, line * 0.25f);
        to->AddText(at, kPale, words.c_str());
    }
    ::ImGui::PopFont();
}

void Menu::place_sign(const char* name, const ImVec2& to, const ImVec2& part) {
    // (As large as it was in the last picture: Dear ImGui shows nothing of a new one before it knows.)
    const ImGuiWindow* const known = ::ImGui::FindWindowByName(name);
    const ImVec2 size = known ? known->SizeFull : ImVec2(0, 0);
    const float moved = places_.add({to.x - size.x * part.x, to.y - size.y * part.y, size.x, size.y}, part.y > 0.5f);
    ImGui::SetNextWindowPos(ImVec2(to.x, to.y + moved), ImGuiCond_Always, part);
}
