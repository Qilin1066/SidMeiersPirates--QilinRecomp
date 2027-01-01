// The Play page: what makes playing easier (Settings::Play, host/comfort.hpp), and the journal under it. Included by
// menu.cpp, in its namespace.

namespace {
// What a choice changes, under its row.
void play_note(const char* text) {
    ImGui::Indent();
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
    ImGui::Unindent();
}
}  // namespace

// The keys that hurry and pause the game, caught as the mute's is.
std::string* Menu::play_key(int capture) {
    return capture == kHurryCapture ? &s_.play.hurry_key : capture == kPauseCapture ? &s_.play.pause_key : capture == kTradeCapture ? &s_.play.trade_key
           : capture == kLouderCapture ? &s_.louder_key : capture == kQuieterCapture ? &s_.quieter_key : capture == kAgainCapture ? &s_.access.again_key
           : capture == kWhereCapture ? &s_.access.where_key : capture == kFindCapture ? &s_.access.find_key
           : capture == kPhotoCapture ? &s_.pictures.photo_key : capture == kFilmCapture ? &s_.pictures.film_key : capture == kRecordCapture ? &s_.pictures.record_key : nullptr;
}

void Menu::play_key_row(const char* label, int capture) {
    std::string& key = *play_key(capture);
    ImGui::PushID(capture);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    if (capture_ == capture) {
        beside(ImGui::CalcTextSize("Press a key (Esc: cancel)").x);
        warn("Press a key (Esc: cancel)");
    } else {
        const std::string shown = (key.empty() ? std::string("Choose") : key_label(key)) + "##key";
        beside(button_width(shown.c_str()));
        if (ImGui::Button(shown.c_str())) capture_ = capture, capture_pad_ = false, capture_until_ = SDL_GetTicks() + 5000, note_.clear();
        part();
        if (!key.empty()) {
            beside(button_width("No key"));
            if (ImGui::Button("No key")) key.clear(), changed();
            part();
        }
    }
    warn_twice(capture);
    ImGui::PopID();
}

// Of two things with one key only the first ever happens, and nothing said so.
void Menu::warn_twice(int capture) {
    static constexpr std::pair<int, const char*> kKeys[] = {
        {kMuteCapture, "Mute with a key:"}, {kHurryCapture, "Three times as fast while held:"}, {kPauseCapture, "Pause with a key:"},
        {kTradeCapture, "Buy or sell all of the good under the pointer:"}, {kLouderCapture, "Louder with a key:"}, {kQuieterCapture, "Quieter with a key:"},
        {kAgainCapture, "Read the last text again:"}, {kWhereCapture, "Say where the ship is:"}, {kFindCapture, "Show where the pointer is:"},
        {kPhotoCapture, "Stand still for a photo"}, {kFilmCapture, "The key that saves them"}, {kRecordCapture, "The key that begins and ends one"}};
    const auto key_of = [&](int which) -> const std::string& { return which == kMuteCapture ? s_.mute_key : *play_key(which); };
    const std::string& mine = key_of(capture);
    if (mine.empty()) return;
    for (const auto& [which, label] : kKeys) {
        if (which == capture || SDL_strcasecmp(key_of(which).c_str(), mine.c_str()) != 0) continue;
        std::string other = qilin::text::say(label);
        while (!other.empty() && (other.back() == ':' || other.back() == ' ')) other.pop_back();
        warn("The same key as: " + other + ". Only one of the two acts.");
    }
}

void Menu::speed_slider(const char* label, uint32_t* percent) {
    int value = int(*percent);
    using Play = platform::Settings::Play;
    if (!ImGui::SliderInt(label, &value, int(Play::kSlowest), int(Play::kFastest), "%d%%", ImGuiSliderFlags_AlwaysClamp)) return;
    *percent = uint32_t((value + 2) / 5 * 5), changed();
}

void Menu::more_slider(const char* label, uint32_t* percent) {
    int value = int(*percent);
    if (!ImGui::SliderInt(label, &value, 100, int(platform::Settings::Play::kFastest), "%d%%", ImGuiSliderFlags_AlwaysClamp)) return;
    *percent = uint32_t((value + 2) / 5 * 5), changed();
}

void Menu::level_list(const char* label, int32_t* level) {
    static const char* const kLevels[] = {"As the career", "Apprentice", "Journeyman", "Adventurer", "Rogue", "Swashbuckler"};
    int value = *level + 1;
    if (list(label, &value, kLevels, 6)) *level = value - 1, changed();
}

void Menu::play_page() {
    using Play = platform::Settings::Play;
    Play& play = s_.play;
    waits(bool(hooks_.play));
    ImGui::SeparatorText("Speed");
    speed_slider("Sailing", &play.sail_speed);
    resets(&Play::sail_speed);
    speed_slider("Battles at sea", &play.battle_speed);
    resets(&Play::battle_speed);
    speed_slider("Duels", &play.duel_speed);
    resets(&Play::duel_speed);
    more_slider("Chases out of every gun's reach", &play.chase_speed);
    resets(&Play::chase_speed);
    speed_slider("Battles on land", &play.land_speed);
    resets(&Play::land_speed);
    more_slider("The enemy's turn on land", &play.enemy_turn_speed);
    resets(&Play::enemy_turn_speed);
    speed_slider("Sneaking", &play.sneak_speed);
    resets(&Play::sneak_speed);
    if (ImGui::Checkbox("Sail no faster than 100% while a ship is near", &play.slow_near_ships)) changed();
    resets(&Play::slow_near_ships);
    if (ImGui::Checkbox("And near the port of my course", &play.slow_near_course)) changed();
    resets(&Play::slow_near_course);
    play_note("100% is the game's own speed. Everything in that part of the game goes as much faster or slower, your enemies too.");
#if !defined(QILIN_MENU_HANDHELD)
    play_key_row("Three times as fast while held:", kHurryCapture);
    resets(&Play::hurry_key);
    play_note("Scenes and credits too, but not duels and dances. Choose a key the game doesn't use.");
    play_key_row("Pause with a key:", kPauseCapture);
    resets(&Play::pause_key);
    play_note("The game stands still anywhere, without this menu over it.");
#endif
    if (!note_.empty()) warn(note_);

    ImGui::SeparatorText("Difficulty");
    level_list("Battles at sea##level", &play.battle_level);
    resets(&Play::battle_level);
    level_list("Duels##level", &play.duel_level);
    resets(&Play::duel_level);
    level_list("Battles on land##level", &play.land_level);
    resets(&Play::land_level);
    level_list("Sneaking##level", &play.sneak_level);
    resets(&Play::sneak_level);
    level_list("Dances##level", &play.dance_level);
    resets(&Play::dance_level);
    play_note("For that part alone; the career keeps its own difficulty and its share of the plunder. As an Apprentice the dance shows its steps.");

    ImGui::SeparatorText("Battles at sea");
    if (ImGui::Checkbox("Show my guns, whether they bear, and the wind", &play.battle_mine)) changed();
    resets(&Play::battle_mine);
    if (ImGui::Checkbox("Show what the enemy is about, her guns and her damage", &play.battle_foe)) changed();
    resets(&Play::battle_foe);
    if (ImGui::Checkbox("Show how the crews compare", &play.battle_odds)) changed();
    resets(&Play::battle_odds);
    if (ImGui::Checkbox("Show how near the battle is to ending in the dusk", &play.battle_away)) changed();
    resets(&Play::battle_away);
    if (ImGui::Checkbox("Fire as soon as the guns are loaded, if ordered too early", &play.fire_waits)) changed();
    resets(&Play::fire_waits);

    ImGui::SeparatorText("Battles on land and sneaking");
    if (ImGui::Checkbox("List my companies: men, spirit, range and moves", &play.land_units)) changed();
    resets(&Play::land_units);
    if (ImGui::Checkbox("Show whom the chosen company aims at", &play.land_target)) changed();
    resets(&Play::land_target);
    if (ImGui::Checkbox("Shift+Page Down withdraws only when pressed twice", &play.ask_withdraw)) changed();
    resets(&Play::ask_withdraw);
    if (ImGui::Checkbox("Sneaking: show the alarm and the nearest guard", &play.sneak_line)) changed();
    resets(&Play::sneak_line);

    ImGui::SeparatorText("Duels and dances");
    if (ImGui::Checkbox("Duels: what answers the opponent's move, in large letters", &play.duel_hints)) changed();
    resets(&Play::duel_hints);
    if (ImGui::Checkbox("Dances show their steps at any difficulty", &play.dance_steps)) changed();
    resets(&Play::dance_steps);
    if (ImGui::Checkbox("Dances: this step and the next in large letters", &play.dance_words)) changed();
    resets(&Play::dance_words);
    play_note("With the key of the number pad for each. The next step is there before the lady shows it.");
    if (ImGui::Checkbox("A dance step pressed too early counts", &play.dance_early)) changed();
    resets(&Play::dance_early);
    if (ImGui::Checkbox("Dances: count the steps that were right", &play.dance_count)) changed();
    resets(&Play::dance_count);
    if (ImGui::Checkbox("Battles, duels and sneaking begin when I press something", &play.wait_start)) changed();
    resets(&Play::wait_start);
    if (ImGui::Checkbox("The controller shakes for loaded guns, guards and blows", &play.rumble_cues)) changed();
    resets(&Play::rumble_cues);
    if (ImGui::Checkbox("The views before and after duels and dances pass in a moment", &play.quick_scenes)) changed();
    resets(&Play::quick_scenes);

    ImGui::SeparatorText("Autosave");
    if (ImGui::Checkbox("When I leave a port", &play.autosave_ports)) changed();
    resets(&Play::autosave_ports);
    static const char* const kEvery[] = {"Off", "5 minutes", "10 minutes", "15 minutes", "30 minutes", "60 minutes"};
    static constexpr uint32_t kMinutes[] = {0, 5, 10, 15, 30, 60};
    int every = 0;
    for (int k = 0; k < 6; ++k)
        if (play.autosave_minutes >= kMinutes[k]) every = k;
    if (list("At sea, every", &every, kEvery, 6)) play.autosave_minutes = kMinutes[every], changed();
    resets(&Play::autosave_minutes);
    if (ImGui::Checkbox("When I close the game at sea", &play.autosave_quit)) changed();
    resets(&Play::autosave_quit);
    play_note("In slots 13 to 15 of the game's Load page, one after the other. A save of your own there is left alone.");

    ImGui::SeparatorText("At sea");
    if (ImGui::Checkbox("Show the crew's mood, their gold and how well the wind is used", &play.status)) changed();
    resets(&Play::status);
    if (ImGui::Checkbox("Show the ship I could attack, and if her nation is a friend", &play.tell_ship)) changed();
    resets(&Play::tell_ship);
    static const char* const kFood[] = {"Off", "2 months", "3 months", "4 months", "6 months"};
    static constexpr uint32_t kMonthsLeft[] = {0, 2, 3, 4, 6};
    int food = 0;
    for (int k = 0; k < 5; ++k)
        if (play.warn_food >= kMonthsLeft[k]) food = k;
    if (list("Warn when the food lasts for less than", &food, kFood, 5)) play.warn_food = kMonthsLeft[food], changed();
    resets(&Play::warn_food);
    if (ImGui::Checkbox("The first mate counts the food each month", &play.tell_food)) changed();
    resets(&Play::tell_food);
    play_note("A message the original game writes and never shows.");
    if (ImGui::Checkbox("Warn when the crew is less happy than before", &play.warn_mood)) changed();
    resets(&Play::warn_mood);
    if (ImGui::Checkbox("Dolphins far out, and parrots near land", &play.sea_life)) changed();
    resets(&Play::sea_life);
    play_note("The original game has them and never lets them come.");
    if (ImGui::Checkbox("Shift+L and Shift+A load a save only when pressed twice", &play.ask_load)) changed();
    resets(&Play::ask_load);
    play_note("At sea they load at once: your quick save, or the save from your last port. With Caps Lock on, A does too.");
    if (ImGui::Checkbox("Questions take no answer in their first half second", &play.calm_questions)) changed();
    resets(&Play::calm_questions);
    play_note("A key meant for the ship no longer answers one that just came up.");
    if (ImGui::Checkbox("Warn when the hull or the sails are badly damaged", &play.warn_damage)) changed();
    resets(&Play::warn_damage);
    if (ImGui::Checkbox("Warn when the crew is too small for the fleet", &play.warn_hands)) changed();
    resets(&Play::warn_hands);
    static const char* const kUndivided[] = {"Off", "6 months", "12 months", "18 months", "24 months"};
    int undivided = int(std::min(play.warn_undivided / 6, 4u));
    if (list("Remind me to divide the plunder, every", &undivided, kUndivided, 5)) play.warn_undivided = uint32_t(undivided) * 6, changed();
    resets(&Play::warn_undivided);
    if (ImGui::Checkbox("Tell me near a port where somebody I seek was last seen", &play.tell_people)) changed();
    resets(&Play::tell_people);
    int shown = int(play.message_time);
    if (ImGui::SliderInt("How long messages stay", &shown, 100, 250, "%d%%", ImGuiSliderFlags_AlwaysClamp)) play.message_time = uint32_t(shown), changed();
    resets(&Play::message_time);

    ImGui::SeparatorText("The original game's mistakes");
    if (ImGui::Checkbox("The crew is happiest right after a division", &play.glad_crew)) changed();
    play_note("In the original it is less happy then than some months later, on all difficulties but Swashbuckler.");
    if (ImGui::Checkbox("An escort carries half the gold of the ship it guards", &play.escort_gold)) changed();
    play_note("In the original it has half the gold of some other ship.");

    ImGui::SeparatorText("At the merchant's");
    if (ImGui::Checkbox("Show where each good costs the most and the least", &play.trade_hint)) changed();
    resets(&Play::trade_hint);
    play_note("Of the ports you know, as the game's own map has their prices.");
#if !defined(QILIN_MENU_HANDHELD)
    play_key_row("Buy or sell all of the good under the pointer:", kTradeCapture);
    resets(&Play::trade_key);
    play_note("Or of the one the arrow keys chose: sold, or bought with none aboard. At the shipwright's: every ship repaired.");
    if (ImGui::Checkbox("Shift with the left and right keys trades ten at a time", &play.trade_tens)) changed();
    resets(&Play::trade_tens);
#endif

    ImGui::SeparatorText("In port");
    static const char* const kHire[] = {"All who want to", "No more than the fleet needs", "No more than it has room for"};
    int hire = int(play.hire_most);
    if (list("Of the tavern's men join", &hire, kHire, 3)) play.hire_most = Play::Hire(hire), changed();
    resets(&Play::hire_most);
    if (ImGui::Checkbox("Escape leaves a port only when pressed twice", &play.ask_leave)) changed();
    resets(&Play::ask_leave);
    if (ImGui::Checkbox("The game's Load and Save pages tell my name of a save and when it was written", &play.save_names)) changed();
    resets(&Play::save_names);
    play_note("In the game's questions the keys 1 to 9 choose a line. On your captain's pages they, Page Up and Page Down (controller: X and Y) turn the pages. On the map a letter goes to a port, Tab sets the course for the one shown.");

    ImGui::SeparatorText("Starting");
    static const char* const kFilms[] = {"All of them", "Without the makers' at the start", "None"};
    int films = int(play.films);
    if (list("Films", &films, kFilms, 3)) play.films = platform::Settings::Play::Films(films), changed();
    resets(&Play::films);
    if (ImGui::Checkbox("The game's small writing larger", &play.large_text)) changed();
    resets(&Play::large_text);
    if (ImGui::Checkbox("A new career starts from my last choices", &play.keep_career)) changed();
    resets(&Play::keep_career);
    play_note("The difficulty, the skill and the time you chose last are marked already.");
    reset_help();
    waited(bool(hooks_.play));
    access_section();
    if (confirmed_button("This page back to the defaults", "Every setting on this page goes back to its default.", "Reset"))
        platform::default_play(s_), changed();
}

void Menu::read_notes(const std::string& file, std::vector<char>& into) const {
    std::string text;
    (void)platform::read_file(folder_ / std::filesystem::path(std::u8string(file.begin(), file.end())), text);
    into.assign(kNotes, '\0');
    // (Not cut inside a letter.)
    size_t size = std::min(text.size(), kNotes - 1);
    while (size < text.size() && size && (uint8_t(text[size]) & 0xC0) == 0x80) --size;
    std::copy_n(text.begin(), size, into.begin());
}

// What to be told of in some months' time.
void Menu::reminders() {
    if (!hooks_.remind || !hooks_.reminders || !hooks_.forget) return;
    ImGui::SeparatorText("Remind me");
    ::ImGui::SetNextItemWidth(-FLT_MIN);
    (void)::ImGui::InputText("##remind", reminder_.data(), reminder_.size());
    (void)ImGui::SliderInt("Months from now", &reminder_months_, 1, 24, "%d", ImGuiSliderFlags_AlwaysClamp);
    ImGui::BeginDisabled(!reminder_[0]);
    if (ImGui::Button("Remind me then")) hooks_.remind(reminder_months_, reminder_.data()), reminder_.fill('\0');
    ImGui::EndDisabled();
    dim_beside("(at sea, as the month begins)");
    const auto all = hooks_.reminders();
    for (size_t k = 0; k < all.size(); ++k) {
        ImGui::PushID(int(k));
        ::ImGui::TextWrapped("%s", all[k].text.c_str());
        ImGui::Text("In months: %d", all[k].months);
        beside(button_width("Forget it"));
        if (ImGui::Button("Forget it")) hooks_.forget(k);
        ImGui::PopID();
    }
}

// What the game said at sea, and the player's own notes, kept in notes.txt beside the settings.
void Menu::journal_page() {
    if (!notes_read_) {
        notes_read_ = true;
        read_notes("notes.txt", notes_);
    }
    if (const auto crew = hooks_.crew ? hooks_.crew() : std::vector<std::string>(); !crew.empty()) {
        ImGui::SeparatorText("Your crew");
        for (const std::string& each : crew) ImGui::TextWrapped("%s", each.c_str());
    }
    ImGui::SeparatorText("My notes");
    const float line = ImGui::GetTextLineHeight();
    if (::ImGui::InputTextMultiline("##notes", notes_.data(), notes_.size(), ImVec2(-FLT_MIN, 10 * line), ImGuiInputTextFlags_WordWrap)) notes_changed_ = true;
    dim("(kept when the menu closes, for all careers)");
    if (const CaptainsBook* const book = hooks_.book ? &hooks_.book() : nullptr; book && book->under_way) {
        // A file for each career, by its captain and the year it began: what a file's name can't have is left out.
        std::string whose = "notes ";
        for (const char ch : book->captain)
            if (uint8_t(ch) >= 0x80 || ch == ' ' || ch == '-' || (ch >= '0' && ch <= '9') || ((ch | 32) >= 'a' && (ch | 32) <= 'z')) whose += ch;
        whose += " " + std::to_string(book->first_year) + ".txt";
        if (own_notes_of_ != whose) {
            keep_notes();
            own_notes_of_ = whose;
            read_notes(whose, own_notes_);
        }
        ImGui::SeparatorText("Notes for this career");
        if (::ImGui::InputTextMultiline("##own", own_notes_.data(), own_notes_.size(), ImVec2(-FLT_MIN, 8 * line), ImGuiInputTextFlags_WordWrap)) own_notes_changed_ = true;
        reminders();
    }
    const auto list = [](const auto& hook) {  // the newest first
        const std::vector<std::string>* const log = hook ? &hook() : nullptr;
        if (!log || log->empty()) return dim("None yet.");
        ::ImGui::PushTextWrapPos(0);
        for (size_t k = log->size(); k-- > 0;) ::ImGui::TextUnformatted((*log)[k].c_str());
        ::ImGui::PopTextWrapPos();
    };
    ImGui::SeparatorText("What I was told");
    list(hooks_.talk_log);
    ImGui::SeparatorText("Messages at sea");
    list(hooks_.sea_log);
}

void Menu::keep_notes() {
    if (std::exchange(own_notes_changed_, false) &&
        !platform::atomic_write(folder_ / std::filesystem::path(std::u8string(own_notes_of_.begin(), own_notes_of_.end())), std::string_view(own_notes_.data())))
        own_notes_changed_ = true, banner("Your notes couldn't be saved.");
    if (!std::exchange(notes_changed_, false)) return;
    if (!platform::atomic_write(folder_ / "notes.txt", std::string_view(notes_.data()))) notes_changed_ = true, banner("Your notes couldn't be saved.");
}

// A key pressed in play that stops the game, and any press that lets it go on.
bool Menu::pause_pressed(const SDL_Event& e) {
    const bool key = e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat;
    if (paused_) {
        if (key && e.key.key == SDLK_F1) return paused_ = false, true;  // the menu is there already
        if (!key && e.type != SDL_EVENT_MOUSE_BUTTON_DOWN && e.type != SDL_EVENT_GAMEPAD_BUTTON_DOWN && e.type != SDL_EVENT_FINGER_DOWN) return false;
        close();
        return true;
    }
    if (!key || open_ || capture_ >= 0 || typing_ || !ok_ || s_.play.pause_key.empty() ||
        e.key.scancode != SDL_GetScancodeFromName(s_.play.pause_key.c_str()))
        return false;
    toggle();
    paused_ = true;
    return true;
}

// A battle, a duel or a town at night that begins: it stands still until something is pressed, where the player wants that.
void Menu::wait_for_start() {
    using platform::Scene;
    const Scene scene = game_ ? game_->scene() : Scene::Any;
    const uint64_t now = SDL_GetTicks();
    // (A question comes up in the middle of one: that isn't left until something else is played, or for a minute.)
    if (scene == Scene::Any || scene == Scene::Screens) return;
    const bool fights = scene == Scene::Battle || scene == Scene::Duel || scene == Scene::Land || scene == Scene::Sneaking;
    const bool begins = fights && (start_scene_ != scene || (!open_ && now - start_seen_ > 60'000));
    start_scene_ = scene, start_seen_ = now;
    if (!begins || !s_.play.wait_start || open_ || typing_ || !ok_) return;
    toggle();
    paused_ = true;
}

// What a dance or a duel wants pressed, by what the player has it on: the key they gave it, or the button of the controller
// they play with. The text has the number pad's keys.
std::string Menu::as_pressed(const std::string& hint) const {
    if (!game_) return hint;
    const platform::Scene scene = game_->scene();
    std::string all;
    for (size_t from = 0; from <= hint.size();) {
        const size_t end = std::min(hint.find('\n', from), hint.size());
        std::string line = hint.substr(from, end - from);
        from = end + 1;
        const size_t digit = line.find(": ") + 2;
        if (digit >= 2 && digit < line.size() && line[digit] >= '1' && line[digit] <= '8' && (digit + 1 == line.size() || line.compare(digit + 1, 2, " (") == 0)) {
            const int usual = SDL_SCANCODE_KP_1 + (line[digit] - '1');
            for (const platform::SceneAction& action : platform::kSceneActions) {
                if (action.scene != scene || action.presses[0] != usual) continue;
                std::string name;
                if (controller_plays_) {
                    for (uint32_t c = 0; c < platform::kControlCount && name.empty(); ++c)
                        if (s_.pad[c] != platform::kControlCount && game_->presses_for(platform::Control(c), action)) name = pad_label(s_.pad[c]);
                } else if (const auto own = s_.own_keys.find(action.name); own != s_.own_keys.end() && !own->second.empty()) {
                    name = key_label(own->second.front());
                }
                if (!name.empty()) line.replace(digit, 1, name);
                break;
            }
        }
        all += (all.empty() ? "" : "\n") + line;
    }
    return all;
}

// The player's key for all of a good, at the merchant's; anywhere else the game has it.
bool Menu::trade_pressed(const SDL_Event& e) {
    const std::string& key = s_.play.trade_key;
    return e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && !open_ && capture_ < 0 && !typing_ && !key.empty() && hooks_.trade_all &&
           e.key.scancode == SDL_GetScancodeFromName(key.c_str()) && hooks_.trade_all();
}

// A few lines in the middle where the game has nothing of its own: at sea at the top, at the merchant's at the foot.
void Menu::draw_status(const char* name, const std::string& text, float height, bool large, float across) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    place_sign(name, ImVec2(vp->WorkPos.x + 8 + across * (vp->WorkSize.x - 16), vp->WorkPos.y + 8 + height * (vp->WorkSize.y - 16)), ImVec2(across, height));
    ImGui::SetNextWindowBgAlpha(0.55f);
    ImGui::Begin(name, nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    sign_font(large ? 2.5f : 1.0f);
    ImGui::PushTextWrapPos(std::max(ImGui::GetFontSize() * 8, vp->WorkSize.x - 48));  // (a long one of large letters left the window)
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopTextWrapPos();
    ::ImGui::PopFont();
    ImGui::End();
}
