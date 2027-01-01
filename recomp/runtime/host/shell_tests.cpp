// The input script, and the saves' commands over a data folder of the test's own. No window and no game.
#include <atomic>
#include <chrono>
#include <iterator>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "data_folder.hpp"
#include "input_script.hpp"
#include "path.hpp"
#include "platform/file_store.hpp"
#include "platform/file_worker.hpp"
#include "platform/game_input.hpp"
#include "platform/saves.hpp"
#include "guest.hpp"
#include "questions.hpp"
#include "shell.hpp"
#include "start_up.hpp"
#include "stop_advice.hpp"
#include "text_field.hpp"
#include "ui/menu_text.hpp"

using namespace qilin;
using namespace qilin::host;
namespace fs = std::filesystem;
namespace saves = platform::saves;

namespace qilin::gen {  // (no lifted code here)
const Entry* lookup(uint32_t) { return nullptr; }
}  // namespace qilin::gen

namespace {
int g_failed = 0, g_checked = 0;
void check(bool good, const char* what, int line) {
    ++g_checked;
    if (good) return;
    ++g_failed;
    std::printf("line %d: %s\n", line, what);
}
#define CHECK(x) check((x), #x, __LINE__)

void test_script() {
    using Kind = ScriptAct::Kind;
    std::string why;
    auto s = InputScript::parse(
        "10:Space,+5:Return/3,40:Left Shift+Keypad 8/10,60:click@320x240,80:window-F1,90:shot=menu,95:quit", &why);
    CHECK(s.has_value());
    if (!s) return (void)std::printf("  %s\n", why.c_str());
    CHECK(s->due(9, 0).empty());
    auto acts = s->due(10, 0);
    CHECK(acts.size() == 1 && acts[0].kind == Kind::key && acts[0].name == "Space" && acts[0].down);
    acts = s->due(15, 0);  // Space let go by then, Return pressed
    CHECK(acts.size() == 2 && acts[0].name == "Space" && !acts[0].down && acts[1].name == "Return" && acts[1].down);
    acts = s->due(40, 0);
    CHECK(acts.size() == 3 && !acts[0].down && acts[1].name == "Left Shift" && acts[2].name == "Keypad 8");
    acts = s->due(60, 0);  // the two let go; the pointer there, then the button
    CHECK(acts.size() == 4 && acts[2].kind == Kind::aim && acts[2].x == 320 && acts[2].y == 240 &&
          acts[3].name == "Mouse left" && acts[3].down);
    acts = s->due(1000, 0);
    CHECK(!acts.empty() && acts.back().kind == Kind::quit && s->finished());
    auto timed = InputScript::parse("ms:500:text=Anne Bonny,+250:pad-a", &why);
    CHECK(timed && timed->due(9999, 499).empty() && timed->due(0, 500).size() == 1 && timed->due(0, 750).size() == 1);
    auto memory = InputScript::parse("5:poke=7253C0:01fF,6:peek=85A158:2", &why);
    CHECK(memory.has_value());
    if (memory) {
        acts = memory->due(6, 0);
        CHECK(acts.size() == 2 && acts[0].kind == Kind::poke && acts[0].address == 0x7253C0 && acts[0].name == "01fF" &&
              acts[1].kind == Kind::peek && acts[1].address == 0x85A158 && acts[1].x == 2);
    }
    auto window = InputScript::parse("1:size@900x500,2:minimize,3:restore,4:screen=144,5:controller-on", &why);
    CHECK(window.has_value());
    if (window) {
        acts = window->due(9, 0);
        CHECK(acts.size() == 5 && acts[0].kind == Kind::size && acts[0].x == 900 && acts[0].y == 500);
        CHECK(acts.size() == 5 && acts[1].kind == Kind::minimize && acts[1].down && !acts[2].down);
        CHECK(acts.size() == 5 && acts[3].kind == Kind::screen && acts[3].x == 144 && acts[4].kind == Kind::plug);
        const auto room = InputScript::parse("1:room=40,2:room=all", &why);
        CHECK(room && !InputScript::parse("1:room=much", &why));
    }
    for (const char* bad : {"Space", "10:size@0x5", "10:screen=x", "10:", "10:No Such Key", "10:pad-zz", "10:click@3", "x:Space",
                            "10:poke=12:3", "10:poke=zz:01", "10:peek=7253C0:0", "10:peek=7253C0"})
        CHECK(!InputScript::parse(bad, &why));
}

void put(const fs::path& file, const std::string& bytes) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    CHECK(platform::atomic_write(file, bytes));
}
std::string text_of(const fs::path& file) {
    std::string all;
    if (std::FILE* f = open_file(file, "rb")) {
        char block[256];
        for (size_t n; (n = std::fread(block, 1, sizeof block, f)) > 0;) all.append(block, n);
        std::fclose(f);
    }
    return all;
}

void test_saves(const fs::path& at) {
    using What = SavesCommand::What;
    const fs::path data = at / "data", save = saves::game_folder(data) / "one.pirates_savegame";
    CHECK(run_saves_command({What::List, ""}, at / "nowhere", {}) != 0 && !fs::exists(at / "nowhere"));
    put(save, "first");
    CHECK(claim_data_folder(data, false) == Claim::Ours);
    {
        const fs::path dropped = data.parent_path() / (data.filename().string() + "-dropped") / "Nevis.pirates_savegame";
        std::error_code ec;
        fs::create_directories(dropped.parent_path(), ec);
        CHECK(platform::atomic_write(dropped, "no save") && take_in_dropped(data, dropped).contains("it isn't a saved game"));
        CHECK(platform::atomic_write(dropped, std::string("\x0F\0\0\0Anne|(x)|a|1660", 19) + std::string(1'000'000, '\1')));
        CHECK(take_in_dropped(data, dropped).starts_with("1 save was taken") && take_in_dropped(data, dropped).contains("already"));
        const fs::path second = data / "documents" / "My Games" / "Pirates" / "Nevis (2).pirates_savegame";
        CHECK(platform::atomic_write(dropped, std::string("\x0F\0\0\0Anne|(x)|a|1661", 19) + std::string(1'000'000, '\1')));
        CHECK(take_in_dropped(data, dropped).starts_with("1 save was taken") && fs::remove(second, ec));
        CHECK(fs::remove(data / "documents" / "My Games" / "Pirates" / "Nevis.pirates_savegame", ec));
        fs::remove_all(dropped.parent_path(), ec);
    }
    look_after_saves(data, false);
    platform::file_writes().wait();
    CHECK(saves::backups(saves::backup_folder(data)).size() == 1);
    look_after_saves(data, false);  // nothing changed: no second copy
    platform::file_writes().wait();
    CHECK(saves::backups(saves::backup_folder(data)).size() == 1);
    CHECK(run_saves_command({What::List, ""}, data, {}) == 0);
    CHECK(run_saves_command({What::Export, utf8_path(at / "all.zip")}, data, {}) == 0);
    CHECK(run_saves_command({What::Export, utf8_path(at / "all.zip")}, data, {}) != 0);  // there already
}

// The original game's saves, offered once and copied only when the player says so. Its folder here is the test's own.
void test_offer(const fs::path& at) {
    const fs::path documents = at / "Someone's documents", data = at / "offered", game = at / "Pirates!";
    const fs::path theirs = documents / "My Games" / "Sid Meier's Pirates!" / "old.pirates_savegame";
    const fs::path ours = saves::game_folder(data) / "old.pirates_savegame", asked = data / "original-saves-asked.txt";
    std::error_code ec;
    fs::create_directories(data, ec);
    offer_original_saves(data, game, documents);  // none there: nothing to ask
    CHECK(!fs::exists(asked));
    put(theirs, "theirs");
    questions::answer_with("Not now");
    offer_original_saves(data, game, documents);
    CHECK(fs::exists(asked) && !fs::exists(ours));
    fs::remove(asked, ec);
    questions::answer_with("Copy them");
    offer_original_saves(data, game, documents);
    CHECK(fs::exists(asked) && text_of(ours) == "theirs" && text_of(theirs) == "theirs");
}

// (Each command is a process's only one: it holds the folder to its end.)
void test_other_folder(const fs::path& at) {
    using What = SavesCommand::What;
    const fs::path data = at / "other", save = saves::game_folder(data) / "one.pirates_savegame";
    put(save, "newer");
    platform::unlock_folder();
    CHECK(run_saves_command({What::Import, utf8_path(at / "all.zip")}, data, {}) == 0);
    CHECK(text_of(save) == "first");
    const auto backups = saves::backups(saves::backup_folder(data));
    CHECK(backups.size() == 1);  // what the import replaced
    platform::unlock_folder();
    CHECK(run_saves_command({What::Restore, "1"}, data, {}) == 0);
    CHECK(text_of(save) == "newer");
    platform::unlock_folder();
    CHECK(run_saves_command({What::Restore, "99"}, data, {}) != 0);
    platform::unlock_folder();
    CHECK(run_saves_command({What::Import, utf8_path(at / "none.zip")}, data, {}) != 0 && text_of(save) == "newer");
}

// When the system's keyboard opens for a name, and when it goes.
void test_keyboard() {
    using Do = FieldKeyboard::Do;
    using Seen = FieldKeyboard::Seen;
    FieldKeyboard phone;
    CHECK(phone.look({false, true, Seen::away}) == Do::nothing);  // no name asked for: none for a touch, either
    CHECK(phone.look({true, true, Seen::away}) == Do::open);
    CHECK(phone.look({true, true, Seen::away}) == Do::nothing);  // on its way
    CHECK(phone.look({true, true, Seen::up}) == Do::nothing);
    CHECK(phone.look({true, true, Seen::up, true}) == Do::nothing);
    CHECK(phone.look({true, true, Seen::away}) == Do::nothing);  // the player closed it, and it stays so
    CHECK(phone.look({true, true, Seen::away}) == Do::nothing);
    CHECK(phone.look({true, true, Seen::away, true}) == Do::open);  // until the picture is touched
    CHECK(phone.look({true, true, Seen::up}) == Do::nothing && phone.look({true, true, Seen::away}) == Do::nothing);
    CHECK(phone.look({true, true, Seen::away, false, true}) == Do::open);  // or the app is in front again
    CHECK(phone.look({true, true, Seen::up}) == Do::nothing && !phone.missing());
    CHECK(phone.look({false, true, Seen::up}) == Do::close);
    CHECK(phone.look({false, true, Seen::away}) == Do::nothing);
    CHECK(phone.look({true, true, Seen::away}) == Do::open);  // the next name
    // One that doesn't come: the port's own stands in, until it does after all.
    CHECK(phone.look({true, true, Seen::none}) == Do::nothing && phone.missing());
    CHECK(phone.look({true, true, Seen::none}) == Do::nothing && phone.missing());
    CHECK(phone.look({true, true, Seen::none, true}) == Do::open);
    CHECK(phone.look({true, true, Seen::up}) == Do::nothing && !phone.missing());
    CHECK(phone.look({false, true, Seen::up}) == Do::close && !phone.missing());

    FieldKeyboard desk;
    CHECK(desk.look({true, false}) == Do::nothing);  // a player with keys
    CHECK(desk.look({true, true}) == Do::open);      // who takes the controller
    CHECK(desk.look({true, false}) == Do::nothing);  // typing on it looks like keys
    CHECK(desk.look({true, true}) == Do::nothing);
    CHECK(desk.look({false, true}) == Do::close);

    using Setting = platform::Settings::NameKeyboard;
    CHECK(own_keys_first(Setting::Auto, true, false) && !own_keys_first(Setting::Auto, false, false));
    CHECK(!own_keys_first(Setting::Auto, true, true) && !own_keys_first(Setting::Never, true, false));
    CHECK(own_keys_first(Setting::Always, false, true));

    platform::PadState pad;
    CHECK(!controller_used(pad));
    pad.thumbs[0] = 5000;
    CHECK(!controller_used(pad));
    pad.thumbs[0] = -30000;
    CHECK(controller_used(pad));
}

void test_window() {
    const platform::Settings s;  // the screen's own shape
    CHECK(opening_width(platform::aspect_ratio(s, 21.0f / 9), 768) == 1792);
    CHECK(opening_width(platform::aspect_ratio(s, 16.0f / 9), 768) == 1365);
    CHECK(opening_width(0.5f, 768) == 1024 && opening_width(9, 768) == 3072);
}

// A disk that fills up part way: what was there stays whole, nothing half written is left, and it is said.
void test_full_disk(const fs::path& at) {
    const fs::path data = at / "full", ini = platform::settings_file(data), picture = data / "shots" / "one.png";
    platform::Settings s;
    s.volume = 33;
    std::error_code ec;
    fs::create_directories(picture.parent_path(), ec);
    CHECK(platform::save_settings(data, s));
    std::string before, after;
    CHECK(platform::read_file(ini, before));
    const auto files = [&] { return std::distance(fs::recursive_directory_iterator(data), fs::recursive_directory_iterator()); };
    const auto count = files();
    platform::leave_room(40);
    s.volume = 66;
    CHECK(!platform::save_settings(data, s));
    CHECK(platform::read_file(ini, after) && after == before && files() == count);
    static std::string told;
    gfx::tell_png_failures([](const std::string& path) { told = path; });
    const gfx::Image image{64, 64, std::vector<uint8_t>(64 * 64 * 4, 9)};
    platform::leave_room(40);
    gfx::write_png_later(utf8_path(picture), image);
    CHECK(gfx::finish_png_writes(std::chrono::seconds(10)) == 0);
    CHECK(told == utf8_path(picture) && files() == count);
    platform::leave_room({});
    told.clear();
    gfx::write_png_later(utf8_path(picture), image);
    CHECK(gfx::finish_png_writes(std::chrono::seconds(10)) == 0);
    gfx::tell_png_failures(nullptr);
    CHECK(told.empty() && fs::exists(picture) && platform::save_settings(data, s));
}

}  // namespace

// What a stop's box says to do is found by the message, and there in every language.
void test_advice() {
    const auto says = [](std::string_view why, std::string_view word) {
        const std::string_view advice = stop_advice(why);
        for (const auto language : {text::Language::German, text::Language::French, text::Language::Spanish, text::Language::Italian})
            if (text::translate(language, advice) == advice) return false;
        return advice.contains(word);
    };
    CHECK(says("the game needs Vulkan 1.3: no graphics device can run the renderer (A card: its driver has Vulkan 1.2, not 1.3)", "too old"));
    CHECK(says("the game needs Vulkan 1.3: no Vulkan library found: install a graphics driver", "no graphics driver"));
    CHECK(says("the game needs Vulkan 1.3: Vulkan found no graphics device", "no graphics driver"));
    CHECK(says("the game needs Vulkan 1.3: the graphics driver didn't start (A card): update or reinstall it", "anew"));
    CHECK(says("The graphics driver failed: Vulkan: vkQueueSubmit2 failed: VK_ERROR_DEVICE_LOST (-4)", "overclocked"));
    CHECK(says("The graphics driver failed: Vulkan: a staging buffer failed: VK_ERROR_OUT_OF_DEVICE_MEMORY (-2)", "memory is full"));
    CHECK(says("the game ran out of memory (std::_Nomemory)", "ran out of memory"));
    CHECK(says("a pure virtual function was called (_purecall)", "last save"));
    CHECK(stop_advice("The graphics card hasn't finished a frame in 30 seconds: its driver has hung").empty());
}

// A second start finds the game that runs with the same folder, which comes forward; one of another folder's isn't it.
void test_second_start(const fs::path& at) {
#if defined(_WIN32)
    const fs::path mine = at / "second";
    fs::create_directories(mine);
    watch_session_end(std::chrono::milliseconds(1000), mine);
    for (int k = 0; k < 200 && !session_window(); ++k) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(session_window() != nullptr);
    CHECK(!show_running(at / "other") && !show_asked());
    std::atomic<bool> shown = false;
    std::thread second([&] { shown = show_running(mine); });
    bool asked = false;
    for (int k = 0; k < 200 && !asked; ++k) std::this_thread::sleep_for(std::chrono::milliseconds(10)), asked = show_asked();
    CHECK(asked);
    show_done();
    second.join();
    CHECK(shown);
    quit_done();
#else
    (void)at;
#endif
}

int main() {
    test_script();
    test_keyboard();
    test_window();
    test_advice();
    const fs::path at = fs::temp_directory_path() /
                        ("shell_tests_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    test_second_start(at);
    test_saves(at);
    test_other_folder(at);
    test_offer(at);
    test_full_disk(at);
    std::error_code ec;
    fs::remove_all(at, ec);
    std::printf("%d checks, %d failed\n", g_checked, g_failed);
    return g_failed != 0;
}
