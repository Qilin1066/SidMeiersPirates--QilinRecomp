// The Captain page's part for the merchant or the shipwright whose page is up (ui/port_desk.hpp). Included by menu.cpp, in
// its namespace.

namespace {
// (Nothing to choose there: the arrow keys and a controller go past them.)
void desk_headers() {
    ::ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
    ImGui::TableHeadersRow();
    ::ImGui::PopItemFlag();
}
}  // namespace

// The part opens as one of them does, and the port the game's map shows is the one chosen here.
void Menu::look_at_port(const PortDesk& desk) {
    if (std::exchange(desk_was_, desk.who) != desk.who && desk.who != PortDesk::Who::Nobody) book_part_ = kInPort, desk_ships_ = 0;
    const int32_t shown = hooks_.shown_port ? hooks_.shown_port() : -1;
    if (std::exchange(map_port_, shown) == shown || shown < 0) return;
    chosen_port_ = shown;
    if (book_part_ > 1) book_part_ = 1;
}

void Menu::book_desk(const CaptainsBook& book, const PortDesk& desk) {
    if (desk.who == PortDesk::Who::Nobody) return dim("Open this while you are at a merchant's or a shipwright's.");
    ImGui::SeparatorText(desk.port.c_str());
    ImGui::Text("Gold you have: %d", desk.gold);
    ImGui::Text("Free: %d of %d tons", desk.hold_free, book.hold_all);
    if (desk.who == PortDesk::Who::Merchant) desk_goods(book, desk);
    else desk_ships(desk);
}

void Menu::desk_goods(const CaptainsBook& book, const PortDesk& desk) {
    ImGui::Text("The merchant has %d gold.", desk.merchants_gold);
    bool any = false;
    if (ImGui::BeginTable("desk", 6, kBookTable)) {
        ImGui::TableSetupColumn("Good", ImGuiTableColumnFlags_None, 1.5f);
        ImGui::TableSetupColumn("Mine", ImGuiTableColumnFlags_None, 1.0f);
        ImGui::TableSetupColumn("Price", ImGuiTableColumnFlags_None, 1.0f);
        ImGui::TableSetupColumn("Theirs", ImGuiTableColumnFlags_None, 1.0f);
        ImGui::TableSetupColumn("Sell", ImGuiTableColumnFlags_None, 1.7f);
        ImGui::TableSetupColumn("Buy", ImGuiTableColumnFlags_None, 1.7f);
        desk_headers();
        for (size_t k = 0; k < desk.goods.size(); ++k) {
            const PortDesk::Good& g = desk.goods[k];
            any |= g.traded != 0;
            int32_t least = g.price, most = g.price;
            for (const Book::Port& p : book.ports)
                if (p.market) least = std::min(least, p.prices[k]), most = std::max(most, p.prices[k]);
            ImGui::TableNextRow();
            word_cell(kGoodNames[k]);
            cell(std::to_string(g.mine) + (g.traded ? (g.traded > 0 ? " (+" : " (") + std::to_string(g.traded) + ")" : ""));
            cell(std::to_string(g.price) + (least == most ? "" : g.price == most ? " +" : g.price == least ? " -" : ""));
            cell(g.theirs);
            ::ImGui::PushID(int(k));
            const auto buttons = [&](int32_t way, bool none) {
                ::ImGui::TableNextColumn();
                ::ImGui::PushID(way);
                ImGui::BeginDisabled(none);
                if (::ImGui::SmallButton("10")) (void)hooks_.trade(int32_t(k), 10 * way);
                ::ImGui::SameLine();
                if (::ImGui::SmallButton(text::say("All").c_str())) (void)hooks_.trade(int32_t(k), 5000 * way);
                ImGui::EndDisabled();
                ::ImGui::PopID();
            };
            buttons(-1, g.mine <= 0 || desk.merchants_gold < g.price);
            buttons(1, g.theirs <= 0 || desk.gold < g.price || desk.hold_free <= 0);
            ::ImGui::PopID();
        }
        ImGui::EndTable();
    }
    dim("(+ the highest price you know, - the lowest; what you traded on this visit in brackets)");
    ImGui::Text("The food lasts for months: %d", desk.months);
    (void)ImGui::SliderInt("Months of food", &desk_months_, 2, 24, "%d", ImGuiSliderFlags_AlwaysClamp);
    ImGui::BeginDisabled(desk.months >= desk_months_);
    if (ImGui::Button("Buy food for so long")) hooks_.provision(desk_months_);
    ImGui::EndDisabled();
    ImGui::BeginDisabled(!any);
    if (ImGui::Button("Undo what I traded on this visit")) hooks_.untrade();
    ImGui::EndDisabled();
}

void Menu::desk_ships(const PortDesk& desk) {
    int32_t repairs = 0, broken = 0, fitting = 0, without = 0, sale = 0, sold = 0, hold = 0, room = 0, all_room = 0;
    if (ImGui::BeginTable("yard", 7, kBookTable)) {
        ImGui::TableSetupColumn("Ship", ImGuiTableColumnFlags_None, 2.2f);
        ImGui::TableSetupColumn("Hold", ImGuiTableColumnFlags_None, 0.9f);
        ImGui::TableSetupColumn("Crew", ImGuiTableColumnFlags_None, 0.9f);
        ImGui::TableSetupColumn("Guns", ImGuiTableColumnFlags_None, 0.9f);
        ImGui::TableSetupColumn("Damage", ImGuiTableColumnFlags_None, 1.2f);
        ImGui::TableSetupColumn("Repair", ImGuiTableColumnFlags_None, 1.1f);
        ImGui::TableSetupColumn("Worth", ImGuiTableColumnFlags_None, 1.1f);
        desk_headers();
        for (size_t k = 0; k < desk.fleet.size() && k < 8; ++k) {
            const PortDesk::Ship& s = desk.fleet[k];
            if (s.hull > 0 || s.sails > 0) ++broken, repairs += s.repair;
            if (!s.fitted) ++without, fitting += s.fitting;
            all_room += s.room;
            bool marked = (desk_ships_ >> k & 1) != 0;
            ImGui::TableNextRow();
            if (!k) {  // (the flagship isn't for sale here)
                cell(s.name + ", " + s.kind);
            } else {
                ::ImGui::TableNextColumn();
                if (::ImGui::Checkbox((s.name + ", " + s.kind + "##" + std::to_string(k)).c_str(), &marked)) desk_ships_ ^= 1u << k;
            }
            if (marked && k) ++sold, sale += s.sale, hold += s.hold, room += s.room;
            cell(s.hold), cell(s.room), cell(s.guns);
            cell(std::to_string(s.hull) + "% / " + std::to_string(s.sails) + "%");
            cell(s.repair), cell(s.sale);
        }
        ImGui::EndTable();
    }
    dim("(damage: the hull's and the sails'; mark ships to sell them together)");
    // (The game carries it out on its own page, ship by ship: the menu makes way.)
    const auto order = [&](PortOrder what, uint32_t ships) { hooks_.order(what, ships), desk_ships_ = 0, desk_ordered_ = true; };
    ImGui::BeginDisabled(desk.busy);
    if (broken) {
        ImGui::Text("Every repair together: %d gold", repairs);
        if (repairs > desk.gold) warn("You haven't the gold for all of them.");
        if (ImGui::Button("Repair every ship")) order(PortOrder::Repair, 0xFF);
    } else {
        dim("No ship needs a repair.");
    }
    if (!desk.fits.empty() && without) {
        ImGui::Text("%s for every ship without it: %d gold", desk.fits.c_str(), fitting);
        if (fitting >= desk.gold) warn("You haven't the gold for all of them.");
        if (ImGui::Button("Fit it to every ship")) order(PortOrder::Fit, 0xFF);
    }
    if (sold) {
        ImGui::Text("The ships marked bring %d gold.", sale);
        if (const int32_t lost = desk.crew - (all_room - room); lost > 0) ImGui::Text("Hands without a place, who leave you: %d", lost);
        if (const int32_t lost = hold - desk.hold_free; lost > 0) ImGui::Text("Tons of cargo without a place, which are lost: %d", lost);
        if (confirmed_button("Sell the ships marked", "They are sold to the shipwright, one after the other.", "Sell")) order(PortOrder::Sell, desk_ships_);
    }
    ImGui::EndDisabled();
}
