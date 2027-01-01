// Ways through the settings menu: an option looked for by its words, those that aren't at their defaults, from heading to
// heading, and the page and the place on it kept from one visit to the next. Included by menu.cpp, in its namespace.

namespace {
// Small letters without their accents, so that "gerausche" finds "Geräusche".
std::string folded(std::string_view text) {
    // U+00C0 to U+00FF, the second byte after C3
    static constexpr std::string_view kPlain = "aaaaaaaceeeeiiiidnooooo*ouuuuypsaaaaaaaceeeeiiiidnooooo/ouuuuypy";
    static_assert(kPlain.size() == 64);
    std::string out;
    for (size_t k = 0; k < text.size(); ++k) {
        const uint8_t c = uint8_t(text[k]);
        if (c == 0xC3 && k + 1 < text.size()) out += kPlain[uint8_t(text[++k]) & 0x3F];
        else out += char(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    }
    return out;
}
// Each word of `wanted` somewhere in `words`.
bool has_all(const std::string& words, const std::string& wanted) {
    for (size_t at = 0; at < wanted.size();) {
        const size_t end = std::min(wanted.find(' ', at), wanted.size());
        if (!words.contains(std::string_view(wanted).substr(at, end - at))) return false;
        at = end + 1;
    }
    return true;
}
Menu* g_drawing = nullptr;
}  // namespace

// `page`: from now on what is drawn is a page's, and not the menu's own rows over it.
void Menu::watch_options(bool page) {
    g_drawing = this;
    ImGui::g_drawn = [](ImGui::Drawn what, const char* label, const char* value) { g_drawing->drawn(int(what), label, value); };
    heading_ = page ? 0 : -1;
    heading_name_.clear();
}

// Something was just drawn: an option, a heading, a row of a list (ImGui::Drawn).
void Menu::drawn(int what, const char* label, const char* value) {
    const std::string_view name = std::string_view(label).substr(0, std::string_view(label).find("##"));
    if (name.empty()) return;
    const bool heading = what == int(ImGui::Drawn::Heading), option = what == int(ImGui::Drawn::Option);
    if (indexing_) {
        if (heading) index_heading_ = name;
        else if (option && std::ranges::none_of(index_, [&](const Indexed& i) { return i.page == index_page_ && i.label == name; }))
            index_.push_back({std::string(name), index_heading_, index_page_, false});
        return;
    }
    if (heading) {
        ++heading_, heading_name_ = name;
        return;
    }
    if (::ImGui::IsItemFocused()) {
        focus_heading_ = std::max(heading_, 0);
        // (A hidden highlight, as after the mouse, isn't where the player is.)
        if (::ImGui::GetCurrentContext()->NavCursorVisible) {
            const auto say = [&](const std::string& words) { return words.empty() ? words : words + ". "; };
            std::string words = say(qilin::text::say(std::exchange(question_, {})));
            if (said_heading_ != heading_name_) words += say(qilin::text::say(said_heading_ = heading_name_));
            words += say(what == int(ImGui::Drawn::Own) ? std::string(name) : qilin::text::say(name)) + say(qilin::text::say(value));
            speak(words);
        }
    }
    if (!option) return;
    explain(name);
    if (heading_ < 0) return;
    const bool sought = !find_target_.empty() && find_target_ == name, next = to_heading_ >= 0 && heading_ >= to_heading_;
    if (!sought && !next) return;
    find_target_.clear(), to_heading_ = -1;
    ::ImGui::FocusItem();
    ::ImGui::SetNavCursorVisible(true);
    ::ImGui::SetScrollHereY(next ? 0.15f : 0.5f);
    focus_heading_ = heading_;
}

// The first option under the heading after, or before, the one the player is at.
void Menu::heading_keys() {
    if (finger_menu_) return;
    const bool on = ImGui::IsKeyPressed(ImGuiKey_GamepadR2, false) || ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_DownArrow);
    const bool back = ImGui::IsKeyPressed(ImGuiKey_GamepadL2, false) || ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_UpArrow);
    if (on != back) to_heading_ = std::max(0, focus_heading_ + (on ? 1 : -1));
}

// Every page gone through unseen, for its options' names and whether they are at their defaults.
void Menu::index_pages(const std::pair<const char*, void (Menu::*)()>* pages) {
    index_.clear();
    indexing_ = true;
    for (int k = 0; k < kModsPage; ++k) {
        index_page_ = k, index_heading_ = pages[k].first;
        ImGui::BeginChild("##index", ImVec2(1, 1), ImGuiChildFlags_None, ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBackground);
        ::ImGui::GetCurrentWindow()->SkipItems = true;
        ImGui::PushItemWidth(100);
        (this->*pages[k].second)();
        ImGui::PopItemWidth();
        ImGui::EndChild();
    }
    indexing_ = false;
    indexed_ = true;
}

void Menu::search_page() {
    if (!indexed_) index_pages(pages());
    if (ImGui::IsWindowAppearing() && !finger_menu_) ::ImGui::SetKeyboardFocusHere();
    const bool first = ImGui::InputText("Look for an option", find_.data(), find_.size(), ImGuiInputTextFlags_EnterReturnsTrue);
    const std::string wanted = folded(find_.data());
    const auto words = [](const std::string& english) { return qilin::text::say(english); };
    const auto row = [&](const Indexed& i, size_t k) {
        const std::string page = words(pages()[i.page].first), heading = words(i.heading);
        ImGui::PushID(int(k));
        const std::string label = words(i.label);
        if (ImGui::own_choice(ImGui::broken(label, ImGui::GetContentRegionAvail().x).c_str())) select_page_ = i.page, find_target_ = i.label;
        ::ImGui::Indent();
        dim((page == heading ? page : page + ", " + heading).c_str());
        ::ImGui::Unindent();
        ImGui::PopID();
    };
    size_t shown = 0;
    if (wanted.find_first_not_of(' ') == std::string::npos) {
        ImGui::SeparatorText("Not at their defaults");
        for (size_t k = 0; k < index_.size(); ++k)
            if (index_[k].changed) row(index_[k], k), ++shown;
        if (!shown) dim("Every option is at its default.");
        return;
    }
    ImGui::Separator();
    for (size_t k = 0; k < index_.size(); ++k) {
        const Indexed& i = index_[k];
        if (!has_all(folded(words(i.label) + " " + words(i.heading) + " " + words(pages()[i.page].first) + " " + i.label), wanted)) continue;
        row(i, k);
        if (!shown++ && first) select_page_ = i.page, find_target_ = i.label;
    }
    if (!shown) dim("No option has these words.");
}

// ------------------------------------------- the page and the place, for the next visit
// menu-place.txt: the page's number, and how far down each was.
void Menu::read_place() {
    if (std::exchange(place_read_, true)) return;
    std::string text;
    if (!platform::read_file(folder_ / "menu-place.txt", text)) return;
    const char* at = text.c_str();
    char* end = nullptr;
    const long page = std::strtol(at, &end, 10);
    if (end == at || page < 0 || page >= kPages) return;
    if (select_page_ < 0) select_page_ = int(page);
    for (float& each : scroll_) {
        at = end;
        const float down = std::strtof(at, &end);
        if (end == at) break;
        each = std::isfinite(down) ? std::clamp(down, 0.0f, 100000.0f) : 0.0f;
    }
    place_kept_ = text;
}
void Menu::keep_place() {
    if (!place_read_) return;
    std::string text = std::to_string(page_);
    for (const float each : scroll_) text += " " + std::to_string(int(each));
    text += "\n";
    if (text == place_kept_) return;
    place_kept_ = text;
    platform::file_writes().post([file = folder_ / "menu-place.txt", text] { return (void)platform::atomic_write(file, text), std::string(); });
}
