// The Captain page's map of the voyage, its goals, the kinds of ships, and all careers side by side (ui/careers.hpp).
// Included by menu.cpp, in its namespace.

namespace {
std::string month_words(const GameDate& d) {
    static constexpr const char* kNames[] = {"January {0}", "February {0}", "March {0}", "April {0}", "May {0}", "June {0}", "July {0}", "August {0}", "September {0}", "October {0}", "November {0}", "December {0}"};
    return text::filled(kNames[size_t(std::clamp(d.month, 0, 11))], {std::to_string(d.year)});
}
std::string years_words(int32_t time) {
    const int32_t months = std::max(time, 0) / kGameMonth;
    return text::filled("{0} years, {1} months", {std::to_string(months / 12), std::to_string(months % 12)});
}
ImU32 career_colour(size_t which) {
    static constexpr ImU32 kColours[] = {IM_COL32(255, 196, 82, 255), IM_COL32(106, 176, 255, 255), IM_COL32(120, 214, 140, 255), IM_COL32(238, 130, 160, 255),
                                         IM_COL32(190, 150, 255, 255), IM_COL32(90, 210, 210, 255)};
    return kColours[which % std::size(kColours)];
}
// A place for a drawing, as wide as the page.
struct Sheet {
    ImVec2 from, size;
    ImDrawList* to = nullptr;
};
Sheet sheet(float height) {
    Sheet s;
    s.from = ::ImGui::GetCursorScreenPos(), s.size = ImVec2(::ImGui::GetContentRegionAvail().x, height), s.to = ::ImGui::GetWindowDrawList();
    ::ImGui::Dummy(s.size);
    s.to->AddRectFilled(s.from, ImVec2(s.from.x + s.size.x, s.from.y + s.size.y), IM_COL32(0, 0, 0, 70));
    return s;
}
}  // namespace

const std::vector<Career>& Menu::careers() {
    const Career* const now = hooks_.career ? hooks_.career() : nullptr;
    if (!careers_read_) {
        careers_read_ = true, careers_.clear();
        std::error_code ec;
        for (std::filesystem::directory_iterator it(folder_ / "careers", ec), end; !ec && it != end; it.increment(ec)) {
            std::string text;
            Career each;
            if (it->path().extension() != ".txt" || !platform::read_file(it->path(), text) || !read_career(text, each)) continue;
            each.file = qilin::utf8_path(it->path().stem());
            if (!now || each.file != now->file) careers_.push_back(std::move(each));
        }
        if (now) careers_.push_back(*now);
        std::ranges::sort(careers_, std::greater<>(), [](const Career& c) { return of(c.last(), Measure::Wealth); });
    }
    return careers_;
}

const Land& Menu::land() {
    if (!land_ && hooks_.land) land_ = hooks_.land();
    static const Land kNone;
    return land_ ? *land_ : kNone;
}

void Menu::book_voyage(const CaptainsBook& book) {
    const Career* const career = hooks_.career ? hooks_.career() : nullptr;
    if (!career) return dim("Nothing is written down of this career yet.");
    const Chart chart = chart_of(*career, book.ports);
    const float wide = ::ImGui::GetContentRegionAvail().x, by = wide / std::max(chart.width(), 1.0f);
    const Sheet s = sheet(std::min(chart.height() * by, 0.9f * ::ImGui::GetWindowHeight()));
    const float scale = std::min(by, s.size.y / std::max(chart.height(), 1.0f));
    const ImVec2 corner(s.from.x + (s.size.x - chart.width() * scale) / 2, s.from.y);
    const auto at = [&](int32_t x, int32_t y) { return ImVec2(corner.x + chart.across(float(x)) * scale, corner.y + chart.down(float(y)) * scale); };
    for (const Land::Piece& p : land().pieces)
        if (const Chart::Box b = chart.box(p); !b.empty())
            s.to->AddRectFilled(ImVec2(corner.x + b.left * scale, corner.y + b.top * scale), ImVec2(corner.x + b.right * scale, corner.y + b.bottom * scale), IM_COL32(112, 104, 78, 255));
    const ImVec2 mouse = ::ImGui::GetMousePos();
    const auto near_mouse = [&](const ImVec2& p) { return ::ImGui::IsItemHovered() && std::abs(mouse.x - p.x) < 7 && std::abs(mouse.y - p.y) < 7; };
    // (The way just sailed stands out from that of years ago.)
    const int32_t last = career->now();
    for (size_t k = 1; k < career->track.size(); ++k) {
        const Career::Place &a = career->track[k - 1], &b = career->track[k];
        if (!sailed_on(a, b) || (voyage_year_ && last - b.time > 12 * kGameMonth)) continue;
        s.to->AddLine(at(a.x, a.y), at(b.x, b.y), IM_COL32(255, 196, 82, last - b.time <= 12 * kGameMonth ? 255 : 120), 1.5f);
    }
    std::string told;
    for (const Book::Port& p : book.ports) {
        const ImVec2 to = at(p.x, p.y);
        s.to->AddCircleFilled(to, p.visited ? 3.5f : 2.0f, p.visited ? IM_COL32(235, 235, 235, 255) : IM_COL32(170, 170, 170, 160));
        if (near_mouse(to)) told += (told.empty() ? "" : "\n") + p.name;
    }
    for (const Career::Event& e : career->events) {
        if (voyage_year_ && last - e.time > 12 * kGameMonth) continue;
        const ImVec2 to = at(e.x, e.y);
        s.to->AddCircle(to, 5, IM_COL32(230, 90, 70, 255), 0, 2);
        if (near_mouse(to)) told += (told.empty() ? "" : "\n") + month_words(game_date(*career, e.time)) + ": " + e.text;
    }
    if (!career->track.empty()) {
        const ImVec2 here = at(career->track.back().x, career->track.back().y);
        s.to->AddTriangleFilled(ImVec2(here.x, here.y - 7), ImVec2(here.x - 6, here.y + 5), ImVec2(here.x + 6, here.y + 5), IM_COL32(120, 214, 140, 255));
    }
    if (!told.empty()) ::ImGui::SetTooltip("%s", told.c_str());
    dim("(a line: the way sailed; rings: days to remember; a triangle: you. The mouse tells what each is.)");
    (void)ImGui::Checkbox("The last year alone", &voyage_year_);
    const Counted& n = career->last();
    ImGui::Text("Sailed: %d leagues", career->leagues);
    if (const int32_t months = career->months.empty() ? 0 : (last - career->months.front().time) / kGameMonth; months > 0) ImGui::Text("A month: %d leagues", career->leagues / months);
    ImGui::Text("Time played: %d:%02d hours", int(career->seconds / 3600), int(career->seconds / 60 % 60));
    if (const int32_t fights = of(n, Measure::Taken) + of(n, Measure::Sunk); fights && career->leagues) ImGui::Text("A ship beaten every %d leagues", career->leagues / fights);
}

void Menu::book_goals() {
    const Career* const career = hooks_.career ? hooks_.career() : nullptr;
    if (!career) return dim("Nothing is written down of this career yet.");
    ImGui::Text("Reached: %d of %d", int(career->goals.size()), int(kCareerGoals.size()));
    if (::ImGui::BeginTable("##goals", 3, kBookTable)) {
        ImGui::TableSetupColumn("Goal"), ImGui::TableSetupColumn("So far"), ImGui::TableSetupColumn("Reached");
        ::ImGui::TableHeadersRow();
        for (const CareerGoal& g : kCareerGoals) {
            const auto done = std::ranges::find(career->goals, g.name, &Career::Goal::name);
            const int32_t now = of(career->last(), g.of);
            ::ImGui::TableNextRow();
            if (done == career->goals.end()) ::ImGui::PushStyleColor(ImGuiCol_Text, ::ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            word_cell(g.what);
            cell(g.from > 1 ? std::to_string(std::min(now, g.from)) + " / " + std::to_string(g.from) : std::string());
            if (done == career->goals.end()) ::ImGui::PopStyleColor(), cell(std::string());
            else cell(month_words(game_date(*career, done->time)));
        }
        ::ImGui::EndTable();
    }
    dim("(the menu's own goals: the game knows nothing of them)");
    if (ImGui::Checkbox("Tell me when a goal is reached", &s_.pictures.tell_goals)) changed();
}

// Which kinds of ships were taken, and which are still to be found.
void Menu::book_kinds(const CaptainsBook& book) {
    const Career* const career = hooks_.career ? hooks_.career() : nullptr;
    if (!career) return;
    const int known = int(std::ranges::count_if(book.kind_names, [](const std::string& name) { return !name.empty(); }));
    if (!known) return;
    ImGui::SeparatorText("Kinds of ships taken");
    ImGui::Text("%d of %d", of(career->last(), Measure::Kinds), known);
    if (::ImGui::BeginTable("##kinds", 3, ImGuiTableFlags_SizingStretchSame)) {
        for (size_t k = 0; k < book.kind_names.size(); ++k) {
            if (book.kind_names[k].empty()) continue;
            const bool taken = career->kinds >> k & 1;
            ::ImGui::TableNextColumn();
            ::ImGui::PushStyleColor(ImGuiCol_Text, ::ImGui::GetStyleColorVec4(taken ? ImGuiCol_Text : ImGuiCol_TextDisabled));
            ::ImGui::TextUnformatted(((taken ? "+ " : "- ") + book.kind_names[k]).c_str());
            ::ImGui::PopStyleColor();
        }
        ::ImGui::EndTable();
    }
}

void Menu::careers_part() {
    if (indexing_) return;
    const std::vector<Career>& all = careers();
    if (all.empty()) return dim("No career is written down yet: each is as it is sailed.");
    const Career* const now = hooks_.career ? hooks_.career() : nullptr;
    const auto mine = [&](const Career& c) { return now && c.file == now->file; };
    if (::ImGui::BeginTable("##careers", 7, kBookTable)) {
        for (const char* const name : {"Captain", "Began", "Lasted", "Wealth", "Ships taken", "Towns sacked", "Goals"}) ImGui::TableSetupColumn(name);
        ::ImGui::TableHeadersRow();
        for (size_t k = 0; k < all.size(); ++k) {
            const Career& c = all[k];
            ::ImGui::TableNextRow();
            ::ImGui::TableNextColumn();
            ::ImGui::PushStyleColor(ImGuiCol_Text, career_colour(k));
            ::ImGui::TextUnformatted((c.captain + (mine(c) ? " *" : "")).c_str());
            ::ImGui::PopStyleColor();
            cell(c.first_year), cell(years_words(c.now())), cell(of(c.last(), Measure::Wealth)), cell(of(c.last(), Measure::Taken)), cell(of(c.last(), Measure::Sacked)), cell(int32_t(c.goals.size()));
        }
        ::ImGui::EndTable();
    }
    if (now) dim("(*: the career under way)");

    ImGui::SeparatorText("Side by side");
    std::array<const char*, kRecords.size()> names{};
    for (size_t k = 0; k < names.size(); ++k) names[k] = kRecords[k].second;
    (void)list("What", &compared_, names.data(), int(names.size()));
    const Measure measure = kRecords[size_t(compared_)].first;
    int32_t most = 1, longest = kGameMonth;
    for (const Career& c : all)
        for (const Career::Month& m : c.months) most = std::max(most, of(m.counted, measure)), longest = std::max(longest, m.time);
    const Sheet s = sheet(12 * ::ImGui::GetFontSize());
    const bool over = ::ImGui::IsItemHovered();
    const auto at = [&](const Career::Month& m) {
        return ImVec2(s.from.x + 4 + (s.size.x - 8) * float(m.time) / float(longest), s.from.y + s.size.y - 4 - (s.size.y - 8) * float(of(m.counted, measure)) / float(most));
    };
    for (int32_t year = 60 * kGameMonth; year < longest; year += 60 * kGameMonth) {  // five years each
        const float x = s.from.x + 4 + (s.size.x - 8) * float(year) / float(longest);
        s.to->AddLine(ImVec2(x, s.from.y), ImVec2(x, s.from.y + s.size.y), IM_COL32(255, 255, 255, 40));
    }
    for (size_t k = 0; k < all.size(); ++k)
        for (size_t m = 1; m < all[k].months.size(); ++m) s.to->AddLine(at(all[k].months[m - 1]), at(all[k].months[m]), career_colour(k), mine(all[k]) ? 3.0f : 1.5f);
    s.to->AddText(ImVec2(s.from.x + 6, s.from.y + 4), ::ImGui::GetColorU32(ImGuiCol_Text), std::to_string(most).c_str());
    // At the same age of each: under the mouse, or as old as the career under way is.
    int32_t age = now ? now->now() : longest;
    if (over) {
        const float x = ::ImGui::GetMousePos().x;
        age = std::clamp(int32_t((x - s.from.x - 4) / std::max(s.size.x - 8, 1.0f) * float(longest)), 0, longest);
        s.to->AddLine(ImVec2(x, s.from.y), ImVec2(x, s.from.y + s.size.y), IM_COL32(255, 255, 255, 120));
    }
    ImGui::Text("After %s", years_words(age).c_str());
    for (size_t k = 0; k < all.size(); ++k)
        if (const Counted* const then = all[k].at(age); then && age < all[k].now() + kGameMonth) {
            ::ImGui::PushStyleColor(ImGuiCol_Text, career_colour(k));
            ::ImGui::TextUnformatted((all[k].captain + ": " + std::to_string(of(*then, measure))).c_str());
            ::ImGui::PopStyleColor();
        }

    ImGui::SeparatorText("The records");
    if (::ImGui::BeginTable("##records", 4, kBookTable)) {
        for (const auto& [what, name] : kRecords) {
            const Best best = best_of(all, what);
            if (!best.career) continue;
            ::ImGui::TableNextRow();
            word_cell(name), cell(best.value), cell(best.career->captain), cell(month_words(game_date(*best.career, best.time)));
        }
        ::ImGui::EndTable();
    }
    if (ImGui::Checkbox("Tell me when a career breaks a record", &s_.pictures.tell_records)) changed();
}

// The career under way as a page for a browser.
void Menu::write_story(const CaptainsBook& book) {
    const Career* const career = hooks_.career ? hooks_.career() : nullptr;
    if (!career) return banner("Nothing is written down of this career yet.");
    StoryWords w;
    w.title = text::say("Captain " + book.captain + ", " + text::say(book.date));
    w.course = text::say("The voyage"), w.wealth = text::say("Wealth"), w.goals = text::say("Goals"), w.pictures = text::say("Pictures");
    for (const auto& [what, name] : kRecords)
        if (const int32_t n = of(career->last(), what)) w.figures.emplace_back(text::say(name), std::to_string(n));
    for (const Career::Event& e : career->events) w.days.emplace_back(month_words(game_date(*career, e.time)), e.text);
    for (const CareerGoal& g : kCareerGoals)
        if (std::ranges::find(career->goals, g.name, &Career::Goal::name) != career->goals.end()) w.reached.push_back(text::say(g.what));
    std::error_code ec;
    for (const auto& [file, words] : album_words())
        if (words.starts_with(book.captain) && std::filesystem::exists(folder_ / "screenshots" / native_path(file), ec)) w.shots.emplace_back("../screenshots/" + file, words);
    std::filesystem::create_directories(folder_ / "stories", ec);
    const std::string name = career->file + ".html";
    const std::filesystem::path file = folder_ / "stories" / native_path(name);
    if (!platform::atomic_write(file, story_page(*career, book.ports, land(), w))) return banner("The story couldn't be written.");
    banner("The story: stories/" + name + " in the data folder.");
    open_file_outside(file);
}
