// The Captain page: what the player's captain has seen and done (ui/captains_book.hpp), one part of it at a time.
// Included by menu.cpp, in its namespace.

namespace {
using Book = CaptainsBook;

constexpr const char* kGoodNames[] = {"Food", "Luxuries", "Goods", "Spice", "Sugar", "Cannon"};
constexpr const char* kNationNames[] = {"Spain", "England", "France", "Netherlands", "Pirates", "Indians", "Jesuits", "Settlers"};
constexpr const char* kWayNames[] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
constexpr const char* kWealthNames[] = {"Poor", "Modest", "Wealthy", "Rich"};
const char* nation_name(int32_t nation) { return kNationNames[std::clamp(nation, 0, 7)]; }

// A table's cell: a figure or a name, as it is.
void cell(const std::string& text) {
    ::ImGui::TableNextColumn();
    ::ImGui::TextUnformatted(text.c_str());
}
void cell(int32_t number) { cell(std::to_string(number)); }
// And a word of the menu's.
void word_cell(const char* text) { cell(text::say(text)); }

std::string way_words(const Book::Way& way) { return std::to_string(way.leagues) + " " + text::say(kWayNames[way.to & 7]); }

constexpr ImGuiTableFlags kBookTable = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_PadOuterX;

// Which column a table is sorted by, and whether upwards.
std::pair<int, bool> sorted_by(int otherwise) {
    const ImGuiTableSortSpecs* const specs = ::ImGui::TableGetSortSpecs();
    if (!specs || !specs->SpecsCount) return {otherwise, true};
    return {specs->Specs[0].ColumnIndex, specs->Specs[0].SortDirection == ImGuiSortDirection_Ascending};
}

// The port of the book where a good is dearest (or cheapest), or what the whole hold brings the most.
template <class Worth>
const Book::Port* best_port(const Book& book, Worth&& worth) {
    const Book::Port* best = nullptr;
    for (const Book::Port& p : book.ports)
        if (p.market && (!best || worth(p) > worth(*best) || (worth(p) == worth(*best) && p.way.leagues < best->way.leagues))) best = &p;
    return best;
}
int32_t hold_worth(const Book& book, const Book::Port& p) {
    int32_t all = 0;
    for (size_t k = 1; k < 5; ++k) all += book.hold[k] * p.prices[k];  // (food and cannons are kept)
    return all;
}
}  // namespace

// A port's name to choose: what is known of it then stands under the table.
void Menu::port_cell(const CaptainsBook::Port& port) {
    ::ImGui::TableNextColumn();
    const std::string label = port.name + "##" + std::to_string(port.place);
    if (::ImGui::Selectable(label.c_str(), chosen_port_ == int32_t(port.place), ImGuiSelectableFlags_SpanAllColumns)) chosen_port_ = int32_t(port.place);
}

bool Menu::named_so(const CaptainsBook::Port& port) const {
    const std::string_view wanted(find_port_.data());
    const auto small = [](char ch) { return ch >= 'A' && ch <= 'Z' ? char(ch + 32) : ch; };
    return !std::ranges::search(port.name, wanted, {}, small, small).empty() || wanted.empty();
}

void Menu::book_prices(const CaptainsBook& book) {
    (void)ImGui::InputText("Look for a port", find_port_.data(), find_port_.size());
    if (const Book::Port* const best = best_port(book, [&](const Book::Port& p) { return hold_worth(book, p); }); best && hold_worth(book, *best) > 0)
        ImGui::TextWrapped("Your luxuries, goods, spice and sugar bring the most in %s: %d gold, %d leagues away.", best->name.c_str(), hold_worth(book, *best), best->way.leagues);
    if (ImGui::BeginTable("prices", 9, kBookTable | ImGuiTableFlags_Sortable)) {
        ImGui::TableSetupColumn("Port", ImGuiTableColumnFlags_None, 2.4f);
        ImGui::TableSetupColumn("Leagues", ImGuiTableColumnFlags_DefaultSort, 1.2f);
        for (const char* const good : kGoodNames) ImGui::TableSetupColumn(good, ImGuiTableColumnFlags_PreferSortDescending, 1.0f);
        ImGui::TableSetupColumn("My cargo", ImGuiTableColumnFlags_PreferSortDescending, 1.2f);
        ImGui::TableHeadersRow();
        std::vector<const Book::Port*> ports;
        std::array<std::pair<int32_t, int32_t>, Book::kGoods> range;
        range.fill({INT32_MAX, 0});
        for (const Book::Port& p : book.ports) {
            if (!p.market) continue;
            if (named_so(p)) ports.push_back(&p);
            for (size_t k = 0; k < Book::kGoods; ++k) range[k] = {std::min(range[k].first, p.prices[k]), std::max(range[k].second, p.prices[k])};
        }
        const auto [by, upwards] = sorted_by(1);
        const auto before = [&, column = by, up = upwards](const Book::Port* a, const Book::Port* b) {
            if (column == 0) return up ? a->name < b->name : b->name < a->name;
            const auto number = [&](const Book::Port* p) { return column == 1 ? p->way.leagues : column == 8 ? hold_worth(book, *p) : p->prices[size_t(column - 2)]; };
            return up ? number(a) < number(b) : number(b) < number(a);
        };
        std::ranges::stable_sort(ports, before);
        for (const Book::Port* p : ports) {
            ImGui::TableNextRow();
            port_cell(*p);
            cell(way_words(p->way));
            for (size_t k = 0; k < Book::kGoods; ++k) {
                const auto [least, most] = range[k];
                const bool marked = least < most && (p->prices[k] == least || p->prices[k] == most);
                if (marked) ImGui::PushStyleColor(ImGuiCol_Text, p->prices[k] == most ? ImVec4(0.45f, 0.95f, 0.5f, 1) : ImVec4(0.5f, 0.8f, 1, 1));
                cell(std::to_string(p->prices[k]) + (!marked ? "" : p->prices[k] == most ? " +" : " -"));
                if (marked) ImGui::PopStyleColor();
            }
            cell(hold_worth(book, *p));
        }
        ImGui::EndTable();
    }
    dim("(+ the highest price, - the lowest; choose a column to sort by it)");

    ImGui::SeparatorText("Buy and sell");
    struct Trade {
        size_t good;
        const Book::Port *from, *to;
        int32_t gain, leagues;
    };
    std::vector<Trade> trades;
    for (size_t k = 0; k < Book::kGoods; ++k)
        for (const Book::Port& from : book.ports)
            for (const Book::Port& to : book.ports) {
                if (!from.market || !to.market || to.prices[k] <= from.prices[k]) continue;
                // (The ship's way to the first counts too, and a long way needs a better price.)
                const Trade each{k, &from, &to, to.prices[k] - from.prices[k], leagues(to.x - from.x, to.y - from.y) + from.way.leagues};
                const auto known = std::ranges::find(trades, k, &Trade::good);
                if (known == trades.end()) trades.push_back(each);
                else if (each.gain * (known->leagues + 50) > known->gain * (each.leagues + 50)) *known = each;
            }
    std::ranges::sort(trades, [](const Trade& a, const Trade& b) { return a.gain > b.gain; });
    for (const Trade& each : trades)
        ImGui::BulletText("%s: buy in %s for %d, sell in %s for %d (%d leagues)", text::say(kGoodNames[each.good]).c_str(), each.from->name.c_str(), each.from->prices[each.good],
                          each.to->name.c_str(), each.to->prices[each.good], leagues(each.to->x - each.from->x, each.to->y - each.from->y));
    if (trades.empty()) dim("You know too few markets yet.");
}

void Menu::book_ports(const CaptainsBook& book) {
    static const char* const kWhose[] = {"Every nation's", "Spain", "England", "France", "Netherlands", "Pirates", "Indians", "Jesuits", "Settlers"};
    (void)list("Ports of", &ports_of_, kWhose, 9);
    (void)ImGui::InputText("Look for a port", find_port_.data(), find_port_.size());
    if (ImGui::BeginTable("ports", 6, kBookTable | ImGuiTableFlags_Sortable)) {
        ImGui::TableSetupColumn("Port", ImGuiTableColumnFlags_None, 2.2f);
        ImGui::TableSetupColumn("Nation", ImGuiTableColumnFlags_None, 1.5f);
        ImGui::TableSetupColumn("Leagues", ImGuiTableColumnFlags_DefaultSort, 1.2f);
        ImGui::TableSetupColumn("People", ImGuiTableColumnFlags_PreferSortDescending, 1.1f);
        ImGui::TableSetupColumn("Soldiers", ImGuiTableColumnFlags_None, 1.1f);
        ImGui::TableSetupColumn("Wealth", ImGuiTableColumnFlags_PreferSortDescending, 1.3f);
        ImGui::TableHeadersRow();
        std::vector<const Book::Port*> ports;
        for (const Book::Port& p : book.ports)
            if ((!ports_of_ || p.nation == ports_of_ - 1) && named_so(p)) ports.push_back(&p);
        const auto [by, upwards] = sorted_by(2);
        std::ranges::stable_sort(ports, [&, column = by, up = upwards](const Book::Port* a, const Book::Port* b) {
            if (column == 0) return up ? a->name < b->name : b->name < a->name;
            const auto number = [&](const Book::Port* p) { return column == 1 ? p->nation : column == 2 ? p->way.leagues : column == 3 ? p->people : column == 4 ? p->soldiers : p->wealth; };
            return up ? number(a) < number(b) : number(b) < number(a);
        });
        for (const Book::Port* p : ports) {
            ImGui::TableNextRow();
            port_cell(*p);
            word_cell(nation_name(p->nation));
            cell(way_words(p->way));
            cell(p->people), cell(p->soldiers);
            word_cell(kWealthNames[std::clamp(p->wealth, 0, 3)]);
        }
        ImGui::EndTable();
    }

    ImGui::SeparatorText("Shipwrights");
    bool any = false;
    for (size_t k = 0; k < book.upgrade_names.size(); ++k) {
        const Book::Port* nearest = nullptr;
        for (const Book::Port& p : book.ports)
            if (p.upgrade == int32_t(k) && (!nearest || p.way.leagues < nearest->way.leagues)) nearest = &p;
        if (!nearest || book.upgrade_names[k].empty()) continue;
        any = true;
        const bool fitted = !book.fleet.empty() && (book.fleet.front().upgrades >> k & 1);
        if (fitted) ImGui::BulletText("%s: in %s, %d leagues (your ship has it)", book.upgrade_names[k].c_str(), nearest->name.c_str(), nearest->way.leagues);
        else ImGui::BulletText("%s: in %s, %d leagues", book.upgrade_names[k].c_str(), nearest->name.c_str(), nearest->way.leagues);
    }
    if (!any) dim("You have met none yet.");
}

// The port chosen in one of the tables.
void Menu::book_port(const CaptainsBook& book) {
    const auto port = std::ranges::find(book.ports, chosen_port_, [](const Book::Port& p) { return int32_t(p.place); });
    if (port == book.ports.end()) return dim("Choose a port to see more of it, or to set a course for it.");
    ImGui::SeparatorText(port->name.c_str());
    ImGui::Text("%s, %d leagues", text::say(nation_name(port->nation)).c_str(), port->way.leagues);
    if (port->nation >= 0 && port->nation < Book::kNations) {
        const int32_t standing = book.nations[size_t(port->nation)].standing;
        ImGui::TextUnformatted(standing < 0 ? "Its guns may fire at you." : "You are welcome in its harbour.");
    }
    if (port->upgrade >= 0) ImGui::Text("Its shipwright can fit: %s", book.upgrade_names[size_t(port->upgrade & 7)].c_str());
    for (const Book::Person& who : book.people) {
        if (who.seen == port->name) ImGui::Text("Last seen here: %s", who.name.c_str());
        else if (who.home == port->name) ImGui::Text("At home here: %s", who.name.c_str());
    }
    if (s_.play.know_all && port->market) {
        ImGui::Text("The merchant has %d gold.", port->merchants_gold);
        for (size_t k = 0; k < Book::kGoods; ++k) ImGui::BulletText("%s: %d", text::say(kGoodNames[k]).c_str(), port->stock[k]);
        ImGui::Text("Men in the tavern: %d", port->recruits);
    }
    const bool set = book.course == chosen_port_;
    if (ImGui::Button(set ? "Forget the course" : "Set a course")) hooks_.course(set ? -1 : chosen_port_);
    if (hooks_.can_show && hooks_.can_show(port->place)) {
        if (ImGui::Button("Show it on the game's map")) hooks_.show_port(port->place), desk_ordered_ = true;
    }
    dim("(how far it is and where stands at the top at sea, until you leave that port)");
}

void Menu::book_nations(const CaptainsBook& book) {
    for (int32_t k = 0; k < Book::kNations; ++k) {
        const Book::Nation& n = book.nations[size_t(k)];
        ImGui::SeparatorText(nation_name(k));
        if (n.rank > 1 && !book.rank_names[size_t(n.rank)].empty()) ImGui::Text("Your rank: %s", book.rank_names[size_t(n.rank)].c_str());
        else ImGui::TextUnformatted(n.rank == 1 ? "You hold its Letter of Marque." : "You have no rank here.");
        if (n.standing < 0) ImGui::Text("The price on your head: %d gold", -1000 * n.standing);
        // As its governors put it.
        if (n.rank >= 1 && n.rank < 10 && n.standing >= 0 && !book.rank_names[size_t(n.rank + 1)].empty()) {
            const int32_t wanting = (n.rank + 1) * (n.rank + 1) / 2 + (n.rank == 9 ? 0 : n.rank) - n.standing;
            const char* const next = book.rank_names[size_t(n.rank + 1)].c_str();
            if (wanting <= 0) ImGui::Text("A governor should make you %s now.", next);
            else if (wanting <= 2) ImGui::Text("Soon you will be %s.", next);
            else if (wanting <= 5) ImGui::Text("You are well on your way to %s.", next);
            else ImGui::Text("Much service is wanted yet for %s.", next);
        }
        const auto others = [&](int32_t sign) {
            std::string all;
            for (int32_t other = 0; other < Book::kNations; ++other)
                if (n.towards[size_t(other)] == sign) all += (all.empty() ? "" : ", ") + text::say(nation_name(other));
            return all;
        };
        if (const std::string wars = others(-1); !wars.empty()) ImGui::Text("At war with: %s", wars.c_str());
        if (const std::string friends = others(1); !friends.empty()) ImGui::Text("At peace by treaty with: %s", friends.c_str());
        int32_t ports = 0;
        for (const Book::Port& p : book.ports) ports += p.nation == k;
        ImGui::Text("Its ports that you know: %d", ports);
    }
}

void Menu::book_fleet(const CaptainsBook& book) {
    if (ImGui::BeginTable("fleet", 8, kBookTable)) {
        ImGui::TableSetupColumn("Ship", ImGuiTableColumnFlags_None, 2.0f);
        ImGui::TableSetupColumn("Kind", ImGuiTableColumnFlags_None, 1.8f);
        ImGui::TableSetupColumn("Crew", ImGuiTableColumnFlags_None, 1.4f);
        ImGui::TableSetupColumn("Hull", ImGuiTableColumnFlags_None, 0.9f);
        ImGui::TableSetupColumn("Sails", ImGuiTableColumnFlags_None, 0.9f);
        ImGui::TableSetupColumn("Hold", ImGuiTableColumnFlags_None, 0.9f);
        ImGui::TableSetupColumn("Guns", ImGuiTableColumnFlags_None, 0.9f);
        ImGui::TableSetupColumn("Speed", ImGuiTableColumnFlags_None, 1.0f);
        ImGui::TableHeadersRow();
        for (const Book::Ship& s : book.fleet) {
            ImGui::TableNextRow();
            cell(s.name), cell(s.kind);
            cell(std::to_string(s.needed) + "-" + std::to_string(s.room));
            cell(std::to_string(100 - s.hull) + "%"), cell(std::to_string(100 - s.sails) + "%");
            cell(s.hold), cell(s.guns), cell(s.best);
        }
        ImGui::EndTable();
    }
    dim("(crew: the hands she needs and the most she takes; speed: with the wind she likes best)");
    ImGui::Text("Hands: %d (the fleet needs %d)", book.crew, book.crew_needed);
    if (book.crew < book.crew_needed) warn("You are short of hands: your ships sail and fight worse.");
    ImGui::Text("Room for more: %d", std::max(book.crew_room - book.crew, 0));
    ImGui::SeparatorText("In the hold");
    for (size_t k = 0; k < Book::kGoods; ++k)
        if (book.hold[k]) ImGui::BulletText("%s: %d", text::say(kGoodNames[k]).c_str(), book.hold[k]);
    ImGui::Text("Free: %d of %d tons", book.hold_room, book.hold_all);
    const auto listed = [&](const std::array<std::string, 8>& names, uint32_t which, const char* have, const char* lack) {
        std::array<std::string, 2> all;
        for (size_t k = 0; k < 8; ++k)
            if (!names[k].empty()) {
                std::string& out = all[which >> k & 1];
                out += (out.empty() ? "" : ", ") + names[k];
            }
        if (!all[1].empty()) ImGui::TextWrapped("%s: %s", text::say(have).c_str(), all[1].c_str());
        if (!all[0].empty()) ImGui::TextWrapped("%s: %s", text::say(lack).c_str(), all[0].c_str());
    };
    for (const Book::Ship& s : book.fleet) {
        ImGui::SeparatorText((s.name + "##upgrades").c_str());
        listed(book.upgrade_names, s.upgrades, "Fitted", "Not fitted");
    }
    ImGui::SeparatorText("What the upgrades do");
    for (size_t k = 0; k < 8; ++k)
        if (!book.upgrade_names[k].empty() && !book.upgrade_effects[k].empty()) ImGui::BulletText("%s: %s", book.upgrade_names[k].c_str(), book.upgrade_effects[k].c_str());
    ImGui::SeparatorText("Specialists");
    listed(book.specialist_names, book.specialists, "Aboard", "Still to be found");
}

void Menu::book_quests(const CaptainsBook& book) {
    if (book.people.empty()) dim("You have heard of nobody's whereabouts yet.");
    for (const Book::Person& who : book.people) {
        ImGui::SeparatorText(who.name.c_str());
        if (!who.going.empty()) ImGui::Text("Last seen on the way from %s to %s", who.seen.c_str(), who.going.c_str());
        else if (!who.seen.empty()) ImGui::Text("Last seen in %s", who.seen.c_str());
        if (!who.seen.empty()) {
            ImGui::Text("That is %s from here, in leagues.", way_words(who.way).c_str());
            if (who.months_ago > 0) ImGui::Text("Months ago: %d", who.months_ago);
        }
        if (!who.home.empty()) ImGui::Text("Home port: %s", who.home.c_str());
        if (who.place != UINT32_MAX && hooks_.course) {
            const bool set = book.course == int32_t(who.place);
            ImGui::PushID(int(who.place));
            if (ImGui::Button(set ? "Forget the course" : "Set a course")) hooks_.course(set ? -1 : int32_t(who.place));
            ImGui::PopID();
        }
    }
    if (!book.quests.empty()) ImGui::SeparatorText("Maps");
    for (const Book::Quest& quest : book.quests) {
        static const char* const kKinds[] = {"A treasure's map", "The map to a relative", "A lost city's map", "The map to a hideout"};
        ImGui::BulletText("%s: %d of 4 pieces", text::say(kKinds[quest.kind & 3]).c_str(), 4 - quest.missing);
    }
    ImGui::SeparatorText("Governors' daughters");
    bool any = false;
    for (const Book::Port& p : book.ports) {
        if (p.daughter < 0) continue;
        any = true;
        static const char* const kHow[] = {"you have met", "you know each other", "she likes you", "she is fond of you", "she was carried off", "she is in love", "she would marry you"};
        ImGui::BulletText("%s: %s", p.name.c_str(), text::say(kHow[std::clamp(p.daughter, 1, 7) - 1]).c_str());
    }
    if (!any) dim("You have met none yet.");
}

void Menu::book_career(const CaptainsBook& book) {
    ImGui::Text("Captain %s, %s", book.captain.c_str(), text::say(book.date).c_str());
    ImGui::Text("Wealth with your land: %d gold", book.wealth);
    if (book.next_wealth) ImGui::Text("The next point of fame for it: at %d gold", book.next_wealth);
    const Book::Counts& n = book.counts;
    ImGui::SeparatorText("So far");
    for (const auto& [text, count] : std::initializer_list<std::pair<const char*, int32_t>>{
             {"Ships taken", n.taken}, {"Ships sunk", n.sunk}, {"Towns sacked", n.sacked}, {"Ports called at", n.visited}, {"Promotions", n.promotions},
             {"Great pirates beaten", n.pirates}, {"Criminals caught", n.criminals}, {"Treasures dug up", n.treasures}, {"Relatives freed", n.relatives},
             {"Lost cities found", n.cities}, {"Suitors beaten", n.suitors}, {"Times marooned", n.marooned}, {"Times in prison", n.jailed}})
        if (count) ImGui::BulletText("%s: %d", text::say(text).c_str(), count);
    std::string whose;
    for (size_t k = 0; k < n.taken_from.size(); ++k)
        if (n.taken_from[k]) whose += (whose.empty() ? "" : ", ") + text::say(nation_name(int32_t(k))) + " " + std::to_string(n.taken_from[k]);
    if (!whose.empty()) ImGui::TextWrapped("Ships taken from: %s", whose.c_str());
    dim("(by the game's own log, which holds the last 999 events)");
    ImGui::SeparatorText("Days to remember");
    for (const Book::Deed& deed : book.milestones) {
        ::ImGui::Bullet();
        ::ImGui::TextWrapped("%s", deed.text.c_str());
    }
    if (book.milestones.empty()) dim("None yet.");
    book_kinds(book);
    if (hooks_.career && ImGui::Button("Write this career's story as a page")) write_story(book);
}

// The whole book as a text, in the player's language.
std::string Menu::book_text(const CaptainsBook& book) {
    std::string all = text::say("Captain " + book.captain + ", " + text::say(book.date)) + "\n\n";
    const auto line = [&](const std::string& words) { all += words + "\n"; };
    for (const Book::Port& p : book.ports) {
        std::string row = p.name + " (" + text::say(nation_name(p.nation)) + "), " + way_words(p.way);
        for (size_t k = 0; p.market && k < Book::kGoods; ++k) row += ", " + text::say(kGoodNames[k]) + " " + std::to_string(p.prices[k]);
        if (p.upgrade >= 0) row += "; " + book.upgrade_names[size_t(p.upgrade & 7)];
        line(row);
    }
    line("");
    for (const Book::Ship& s : book.fleet) line(s.name + " (" + s.kind + "), " + std::to_string(100 - s.hull) + "% / " + std::to_string(100 - s.sails) + "%");
    line("");
    for (const Book::Person& who : book.people) line(who.name + ": " + who.seen + (who.going.empty() ? "" : " - " + who.going));
    line("");
    for (const Book::Deed& deed : book.milestones) line(deed.text);
    return all;
}

void Menu::captain_page() {
    if (!hooks_.book) return dim("(not connected to the game yet)");
    const Book& book = hooks_.book();
    static const char* const kParts[] = {"Prices", "Ports", "Nations", "Fleet", "Quests", "Career", "The voyage", "Goals", "All careers", "Pictures", "In port"};
    const PortDesk desk = hooks_.port ? hooks_.port() : PortDesk{};
    if (book.under_way) look_at_port(desk);
    (void)list("Show", &book_part_, kParts, 11);
    if (book_part_ == 8) return careers_part();
    if (book_part_ == 9) return album_part();
    if (!book.under_way) return dim("Your captain's book opens once a career is under way.");
    switch (book_part_) {
    case 0: book_prices(book), book_port(book); break;
    case 1: book_ports(book), book_port(book); break;
    case 2: book_nations(book); break;
    case 3: book_fleet(book); break;
    case 4: book_quests(book); break;
    case 6: return book_voyage(book);
    case 7: return book_goals();
    case kInPort: book_desk(book, desk); break;
    default: book_career(book); break;
    }
    if (std::exchange(desk_ordered_, false)) close_asked_ = true;
    ImGui::Separator();
    if (ImGui::Checkbox("Also what your captain can't know", &s_.play.know_all)) changed();
    resets(&platform::Settings::Play::know_all);
    play_note("Every port, what each merchant has, and the men in each tavern. Without it, the book holds what the game's own map shows you.");
    if (ImGui::Button("Write the book to a text file")) {
        const bool written = platform::atomic_write(folder_ / "captains_book.txt", book_text(book));
        banner(written ? "Written to captains_book.txt in the data folder." : "The book couldn't be written.");
    }
}
