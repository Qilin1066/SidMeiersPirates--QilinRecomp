// The settings menu's page for the player's mods (platform/mods.hpp), and what the player does with the saves
// (platform/save_shelf.hpp). Included by menu.cpp, in its namespace.

void Menu::mods_page() {
    namespace mods = platform::mods;
    if (!std::exchange(mods_listed_, true)) mods_ = mods::look(folder_, mods::game_folder()), mod_readme_ = {};
    const auto keep = [&] {
        (void)mods::arrange(mods_.mods);
        mods_note_.clear();
        if (!mods::keep(folder_, mods_)) mods_note_ = "This can't be kept for the next start: the data folder can't be written to.";
    };
#if defined(QILIN_MENU_HANDHELD)
    dim("A mod is a folder of files. Put it into the folder mods in the data folder.");
#else
    dim("A mod is a folder of files. Drop it, or its .zip, on the window of the game, or put it into the folder mods.");
    if (ImGui::Button("Open the mods folder")) open_folder(mods::folder(folder_));
    beside(button_width("Look again"));
#endif
    if (ImGui::Button("Look again")) mods_listed_ = false;
    std::vector<std::string> on;
    for (const mods::Mod& mod : mods_.mods)
        if (mod.on) on.push_back(mod.name);
    if (mods_.paused && !on.empty()) {
        warn("The mods are paused, because the game stopped with them. Switch off what may be to blame, and use the rest again.");
        if (ImGui::Button("Use them again")) mods_.paused = false, keep();
    }
    if ((mods_.paused ? std::vector<std::string>() : on) != mods::running()) warn("This is for the next start of the game: quit, and start it again.");
    if (!mods_note_.empty()) warn(mods_note_);
    if (mods_.mods.size() > 1) {
        ImGui::SeparatorText("The first one wins");
        if (ImGui::Button("All on")) {
            for (mods::Mod& mod : mods_.mods) mod.on = true;
            keep();
        }
        beside(button_width("All off"));
        if (ImGui::Button("All off")) {
            for (mods::Mod& mod : mods_.mods) mod.on = false;
            keep();
        }
    } else if (mods_.mods.empty()) {
        dim("There are no mods yet.");
    }
    size_t up = 0, away = mods_.mods.size();  // up: one past the mod that goes one place up
    for (size_t k = 0; k < mods_.mods.size(); ++k) {
        mods::Mod& mod = mods_.mods[k];
        ::ImGui::PushID(mod.name.c_str());
        const std::string shown = (mod.title.empty() ? mod.name : mod.title) + (mod.version.empty() ? "" : " " + mod.version);
        if (::ImGui::Checkbox(ImGui::broken(shown, ImGui::GetContentRegionAvail().x * 0.6f).c_str(), &mod.on)) keep();
        (void)ImGui::drawn(shown.c_str(), false, ImGui::Drawn::Own, ImGui::on_off(mod.on));
        if (mods_.mods.size() > 1) {
            beside(button_width("Move up"));
            ImGui::BeginDisabled(k == 0);
            if (small_button("Move up")) up = k;
            ImGui::EndDisabled();
            beside(button_width("Move down"));
            ImGui::BeginDisabled(k + 1 == mods_.mods.size());
            if (small_button("Move down")) up = k + 1;
            ImGui::EndDisabled();
        }
        ::ImGui::Indent();
        static constexpr const char* kKinds[mods::kKinds] = {"Pictures: ", "Sounds: ", "Models: ", "Data: ", "Films: ", "Textures: ", "Others: "};
        std::string holds;
        for (size_t i = 0; i < mods::kKinds; ++i)
            if (mod.kinds[i]) holds += (holds.empty() ? "" : "; ") + qilin::text::say(kKinds[i] + std::to_string(mod.kinds[i]));
        if (mod.texts) holds += (holds.empty() ? "" : "; ") + qilin::text::say("the game's texts");
        if (!holds.empty()) dim(holds.c_str());
        for (const mods::Mod::Lost& lost : mod.lost)
            dim(lost.files == 1 ? (lost.example + " comes from " + lost.to + " instead.").c_str()
                                : (std::to_string(lost.files) + " of its files come from " + lost.to + " instead, as " + lost.example + ".").c_str());
        for (const std::string& fault : mod.faults) warn(fault + ".");
        if (ImGui::TreeNode("More about it")) {
            if (!mod.about.empty()) ::ImGui::TextWrapped("%s", mod.about.c_str());
            if (!mod.author.empty()) ImGui::TextWrapped("By %s", mod.author.c_str());
            if (!mod.title.empty()) ImGui::TextWrapped("Folder: %s", mod.name.c_str());
            if (!mod.readme.empty()) {
                if (mod_readme_.first != mod.name) {
                    std::string text;
                    (void)platform::read_file(mod.readme, text);
                    text = platform::normalized_text(text);
                    if (text.size() > 20000) text.resize(20000);
                    mod_readme_ = {mod.name, std::move(text)};
                }
                ImGui::SeparatorText("Its read-me");
                ::ImGui::TextWrapped("%s", mod_readme_.second.c_str());
            }
            if (confirmed_button("Take it away", "Its folder goes to mods-removed in the data folder, where you can take it back from.", "Take it away")) away = k;
            ImGui::TreePop();
        }
        ::ImGui::Unindent();
        ::ImGui::PopID();
    }
    for (const std::string& file : mods_.loose) dim((file + " lies in the folder mods itself: a mod has a folder of its own there.").c_str());
    if (hooks_.list_texts && hooks_.reload_texts) {
        ImGui::SeparatorText("The game's own texts");
        if (ImGui::Checkbox("Write down each text the game shows", &texts_listed_)) hooks_.list_texts(texts_listed_);
        dim("They go to texts-seen.txt in the data folder, a line for each. Put the new words behind the =, and name the file texts.txt: the game shows them.");
        if (ImGui::Button("Read texts.txt again")) hooks_.reload_texts();
    }
    if (up) std::swap(mods_.mods[up - 1], mods_.mods[up]), keep();
    if (away < mods_.mods.size()) {
        if (mods::remove(folder_, mods_.mods[away].name)) mods_.mods.erase(mods_.mods.begin() + std::ptrdiff_t(away)), keep();
        else mods_note_ = "Its folder can't be moved: another program uses it, or the game does.";
    }
}

// --------------------------------------------------------------------- saves
// One save opened in the list: the player's own name and note for it, a copy, taken away.
void Menu::save_details(const platform::saves::Listed& save) {
    namespace saves = platform::saves;
    const saves::Note& note = save_notes_[save.name];
    if (save_open_ != save.name) {
        keep_save_note();
        save_open_ = save.name;
        const auto put = [](auto& to, const std::string& from) {
            to.fill('\0');
            size_t size = std::min(from.size(), to.size() - 1);
            while (size < from.size() && size && (uint8_t(from[size]) & 0xC0) == 0x80) --size;
            std::copy_n(from.begin(), size, to.begin());
        };
        put(save_title_, note.title), put(save_text_, note.text);
    }
    (void)ImGui::InputText("My name for it", save_title_.data(), save_title_.size());
    if (ImGui::IsItemDeactivatedAfterEdit()) keep_save_note();
    ImGui::TextUnformatted("My note:");
    (void)::ImGui::InputTextMultiline("##note", save_text_.data(), save_text_.size(), ImVec2(-FLT_MIN, 4 * ImGui::GetTextLineHeight()), ImGuiInputTextFlags_WordWrap);
    if (ImGui::IsItemDeactivatedAfterEdit()) keep_save_note();
    if (ImGui::Button("Copy it")) {
        const auto copy = saves::copy_save(folder_, save.name);
        saves_note_ = copy ? "The copy is " + *copy + "." : "It couldn't be copied: is the disk full?";
        earlier_listed_ = false;
    }
    beside(button_width("Take it away"));
    if (confirmed_button("Take it away", "The save goes out of the game's list. It can be put back from here.", "Take it away")) {
        saves_note_ = saves::bin_save(folder_, save.name) ? "" : "It can't be moved: another program uses it.";
        save_open_.clear();
        earlier_listed_ = false;
    }
}

void Menu::keep_save_note() {
    if (save_open_.empty()) return;
    platform::saves::Note& note = save_notes_[save_open_];
    if (note.title == save_title_.data() && note.text == save_text_.data()) return;
    note.title = save_title_.data(), note.text = save_text_.data();
    if (!platform::saves::keep_note(folder_, save_open_, note.title, note.text)) saves_note_ = "Your name and note for it couldn't be kept.";
}

void Menu::saves_list() {
    namespace saves = platform::saves;
    if (saves_.empty() && binned_.empty()) return;
    const std::string head = (saves_.size() == 1 ? std::string("1 saved game") : std::to_string(saves_.size()) + " saved games") + "##saves";
    if (!saves_.empty() && ImGui::TreeNode(head.c_str())) {
        const auto captain = [](const saves::Listed& s) { return folded(s.title.captain); };
        const auto name_of = [&](const saves::Listed& s) -> const std::string& {
            const auto it = save_notes_.find(s.name);
            return it != save_notes_.end() && !it->second.title.empty() ? it->second.title : s.name;
        };
        if (saves_.size() > 4) {
            static const char* const kOrders[] = {"The last played first", "By name", "By captain"};
            (void)list("Their order", &saves_order_, kOrders, 3);
            (void)ImGui::InputText("Only those with", saves_filter_.data(), saves_filter_.size());
        }
        std::vector<const saves::Listed*> shown;
        const std::string wanted = saves_.size() > 4 ? folded(saves_filter_.data()) : std::string();
        for (const saves::Listed& each : saves_) {
            const auto note = save_notes_.find(each.name);
            if (has_all(folded(each.name + " " + each.title.captain + " " + each.title.place + " " + each.title.date + " " + each.when +
                               (note == save_notes_.end() ? "" : " " + note->second.title + " " + note->second.text)), wanted))
                shown.push_back(&each);
        }
        if (saves_order_ == 1) std::ranges::stable_sort(shown, {}, [&](const auto* s) { return folded(name_of(*s)); });
        if (saves_order_ == 2) std::ranges::stable_sort(shown, {}, [&](const auto* s) { return captain(*s); });
        if (shown.empty()) dim("No save has these words.");
        for (const saves::Listed* const s : shown) {
            const saves::Listed& each = *s;
            ::ImGui::PushID(each.name.c_str());
            const auto note = save_notes_.find(each.name);
            const std::string& mine = name_of(each);
            const bool open = ::ImGui::TreeNode("##save", "%s", mine.c_str());
            (void)ImGui::drawn((mine + ", " + each.when).c_str(), false, ImGui::Drawn::Own);
            ::ImGui::Indent();
            std::string line = (mine == each.name ? "" : each.name + ", ") + each.when;
            for (const std::string* part : {&each.title.captain, &each.title.place, &each.title.date})
                if (!part->empty()) line += (part == &each.title.captain ? ": " : ", ") + *part;
            dim(line.c_str());
            if (!each.damage.empty()) warn("Damaged: " + each.damage + ". An earlier state of it may be in the list below.");
            if (note != save_notes_.end()) {
                if (!note->second.text.empty() && !open) ::ImGui::TextWrapped("%s", note->second.text.c_str());
                std::string with, gone;
                const auto& now = platform::mods::running();
                for (const std::string& mod : note->second.mods) {
                    with += (with.empty() ? "" : ", ") + mod;
                    if (std::ranges::find(now, mod) == now.end()) gone += (gone.empty() ? "" : ", ") + mod;
                }
                if (!gone.empty()) warn("Saved with mods that aren't on now: " + gone);
                else if (!with.empty()) dim(("Saved with the mods: " + with).c_str());
            }
            if (open) save_details(each), ::ImGui::TreePop();
            ::ImGui::Unindent();
            ::ImGui::PopID();
            if (!earlier_listed_) break;  // (the list isn't true any more)
        }
        ImGui::TreePop();
    }
    const std::string bin = (binned_.size() == 1 ? std::string("1 save taken away") : std::to_string(binned_.size()) + " saves taken away") + "##bin";
    if (!binned_.empty() && ImGui::TreeNode(bin.c_str())) {
        for (size_t k = 0; k < binned_.size(); ++k) {
            ImGui::PushID(int(k));
            ImGui::AlignTextToFramePadding();
            ::ImGui::TextUnformatted((binned_[k].name + " (" + binned_[k].when + ")").c_str());
            beside(button_width("Put it back"));
            if (ImGui::Button("Put it back")) {
                const auto back = saves::unbin(folder_, binned_[k]);
                saves_note_ = back ? "It is back in the game's list as " + *back + "." : "It can't be moved: another program uses it.";
                earlier_listed_ = false;
            }
            ImGui::PopID();
            if (!earlier_listed_) break;
        }
        if (confirmed_button("Delete them for good", "These saves can't be put back after that.", "Delete them")) {
            if (!saves::empty_bin(folder_)) saves_note_ = "It can't be moved: another program uses it.";
            earlier_listed_ = false;
        }
        ImGui::TreePop();
    }
    if (ImGui::Button("Back up the saves now")) {
        std::vector<saves::File> files;
        std::string why;
        std::filesystem::path made;
        if (!saves::collect(saves::game_folder(folder_), files, &why) ||
            !saves::back_up(saves::backup_folder(folder_), files, saves::kKeepBackups, &made, &why))
            saves_note_ = "The saves couldn't be copied to save-backups: " + why;
        else if (made.empty()) saves_note_ = "The newest backup in save-backups has them as they are already.";
        else saves_note_ = "The saves are in " + qilin::utf8_path(made.filename()) + " in save-backups, in the data folder.";
    }
    if (!saves_note_.empty()) warn(saves_note_);
}
