// An explanation for each option of the settings menu whose name doesn't say enough, shown beside it under the mouse or
// after a moment with the keyboard or a controller; and the menu read aloud (platform/speech.hpp). Included by menu.cpp, in
// its namespace.

namespace {
struct Help {
    std::string_view option;  // its name as the page has it
    const char* text;
};
constexpr Help kHelp[] = {
    {"Aspect ratio", "How wide the picture is. On a wider one you see more of the world at the sides; nothing is stretched."},
    {"HUD (wider than 4:3)", "Where the game's own signs go on a wide picture."},
    {"Render resolution", "How finely the game is drawn. Higher is sharper, and more work for the graphics card."},
    {"Smooth (bilinear; off: sharp pixels)", "Only matters where the picture is drawn smaller or larger than it is shown."},
    {"Anti-aliasing", "Smooths the stair steps at slanting edges. SMAA costs little. FSR 3 smooths the most, and draws the scene smaller where you choose so, which spares a slow graphics card."},
    {"AMD FSR 1 upscaling", "Enlarges a picture drawn smaller than the window with sharper edges. Useful with a low render resolution."},
    {"FSR sharpness", "How much FSR sharpens what it enlarges. Lower it if edges look too hard."},
    {"Of the tavern's men join", "The others stay in the tavern. With no place for anybody, nobody asks you."},
    {"Escape leaves a port only when pressed twice", "The same for a controller's B. Sail away in the port's own menu still takes one press."},
    {"Shift with the left and right keys trades ten at a time", "The good is the one the arrow keys chose, as for one at a time."},
    {"The game's Load and Save pages tell my name of a save and when it was written", "Your names and notes are the ones from the Game page's list of saves. It also tells which save is the newest."},
    {"Sharpening", "Makes fine lines clearer. Too much gives edges a bright rim."},
    {"Gamma (higher: the dark parts lighter)", "For a screen that shows nights and rooms too dark: bright parts stay as they are."},
    {"Colour blindness aid", "Shifts the colours that are hard to tell apart towards ones you can see."},
    {"Vsync (off: the lowest latency, may tear)", "Each picture waits for the screen to be ready. Leave it on unless buttons feel late."},
    {"Frame rate", "How many pictures a second are drawn. The game's own speed stays the same; more makes its movement smoother."},
    {"Spare the battery whenever it isn't charging", "The option below is then in use as soon as the charger is out. Without this it is only in use while the system itself saves the battery."},
    {"To spare it", "Fewer pictures, and smaller ones, make the battery last longer and keep a phone or a laptop cooler."},
    {"Full screen at a multiple of 60 Hz", "Changes the screen's rate in full screen so that every picture stays equally long. Without it, movement can stutter on a 144 Hz screen, say."},
    {"Low latency (at most one frame waiting)", "Buttons act sooner. Switch it off if the picture stutters on a slow graphics card."},
    {"Frame times (F3)", "A small counter: how many pictures a second there are, and how long the slowest take."},
    {"Anisotropic filtering", "Keeps the ground and the sea sharp where they lie at a slant to you. It costs next to nothing."},
    {"Less glitter far away", "Gives every texture smaller copies for the distance, so that far rigging and roofs don't flicker."},
    {"Texture packs", "Shows pictures of your own in place of the game's: put them into textures/load, or into a mod."},
    {"Save the textures drawn", "Writes each texture the game shows to textures/dump, to paint over. Switch it off again: it fills the disk."},
    {"Save them as JPEG files", "Much smaller files than PNG, with a little less of the finest detail."},
    {"A picture by itself at great moments", "A promotion, a treasure, a great pirate beaten, a town sacked: a screenshot is taken a moment later."},
    {"Keep the last seconds for a film", "The last seconds stay in memory as you play, and a key saves them as a film. It costs some of the processor's time."},
    {"Tell me when a career breaks a record", "A line at the foot of the picture once this career has done more of something than any other you have played."},
    {"Stick dead zone", "How far a stick is pushed before it counts. Raise it if something moves while you touch nothing."},
    {"Stick sensitivity", "How quickly the answer grows as a stick is pushed. Lower is better for small corrections."},
    {"Sound latency", "How long before you hear it a sound is made ready. Raise it if the sound crackles."},
    {"Music at sea", "The game is silent there but for the sea. A piece begins some seconds after the last music has ended."},
    {"The ports' music always equally loud", "Some of its pieces are three times as loud as others. From the next piece on."},
    {"Left and right the other way round", "For headphones worn the wrong way round, or speakers that stand so."},
    {"Read the game's stories, questions and answers aloud", "By the system's own voice: what people say, the messages at sea, a question, and each answer as you go to it."},
    {"Read what the pointer rests on", "The game's own writing: its buttons, lists and pages. The pointer has to stay for half a second."},
    {"The dance's beat to see", "A circle for each beat of the measure at the foot of the picture. The step is made on the large one."},
    {"A resting pointer clicks after", "For who can move the pointer but not press a button: it clicks once each time it has come to rest."},
    {"Pause when the computer sleeps", "Otherwise the game goes on at once when the computer wakes up."},
    {"Least delay", "Switches off what holds the picture back: for duels and dances, where a moment counts."},
    {"Reload", "Reads the folder textures/load again: a picture you have just changed shows at once."},
    {"Copy details for a report", "Copies your system, the version and the settings that differ from the defaults, to paste where you report a fault. Nothing is sent."},
    {"Back up the saves now", "Writes all saves into one dated .zip in save-backups. The game does this by itself at its start, when something changed."},
    {"Chases out of every gun's reach", "While no ship is within cannon shot, a battle at sea goes this much faster than it would, and back to its own speed in time to fight."},
    {"Show how near the battle is to ending in the dusk", "The ships lose each other when they are too far apart. That distance shrinks the longer nobody fires, and at night."},
    {"Shift+Page Down withdraws only when pressed twice", "The game has this key and tells nobody: on land it gives the battle up at once. Backward right with Shift held does the same."},
};
}  // namespace

// The explanation of the option just drawn.
void Menu::explain(std::string_view label) {
    help_.clear();
    const ImGuiContext& g = *::ImGui::GetCurrentContext();
    const bool focused = ::ImGui::IsItemFocused();
    if (focused && g.LastItemData.ID != focus_item_) focus_item_ = g.LastItemData.ID, focus_since_ = SDL_GetTicks();
    const auto* const help = std::ranges::find(kHelp, label, &Help::option);
    if (finger_menu_ || help == std::end(kHelp) || ::ImGui::IsItemActive()) return;
    const bool by_keys = focused && g.NavCursorVisible && g.NavHighlightItemUnderNav && SDL_GetTicks() - focus_since_ > 900;
    if (!by_keys && (g.NavHighlightItemUnderNav || !ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))) return;
    help_ = help->text;
    if (by_keys) {  // (under the option, or above it at the window's foot; the mouse's is beside its pointer)
        const ImGuiViewport& all = *::ImGui::GetMainViewport();
        const ImVec2 least = ::ImGui::GetItemRectMin(), most = ::ImGui::GetItemRectMax();
        const bool above = most.y + 6 * ::ImGui::GetFontSize() > all.WorkPos.y + all.WorkSize.y;
        ::ImGui::SetNextWindowPos(ImVec2(least.x, above ? least.y - 4 : most.y + 4), ImGuiCond_Always, ImVec2(0, above ? 1.0f : 0.0f));
    }
    ImGui::SetTooltip("%s", help->text);
}

void Menu::speak(const std::string& words) {
    using Read = platform::Settings::ReadAloud;
    if (s_.read_aloud == Read::Never || (s_.read_aloud == Read::WithReader && !platform::speech::screen_reader()) || words.empty() || words == said_) return;
    said_ = words;
    platform::speech::say(words, size_t(qilin::text::g_language.load(std::memory_order_relaxed)));
}
// The page just turned to, before its first option is gone to.
void Menu::speak_page(const char* name) {
    if (std::exchange(page_said_, page_) != page_) speak(qilin::text::say(name) + ".");
}
