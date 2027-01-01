// The platform layer's reliability without a game disc, a window or a real
// controller: the player's files replaced whole (file_store), the settings
// across a replacement, a byte-order mark and an unreadable file, rumble
// stopped by the settings and at shutdown, a fifth controller taking the
// port a removed one leaves, and the sound output through an outage.
// From GBTGhoulies--QilinRecomp's platform_tests (0.44.0, 0.46.0).
#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <numbers>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <io.h>
#include <sys/locking.h>
#endif
#include "audio_out.hpp"
#include "cursor_timer.hpp"
#include "earlier_saves.hpp"
#include "ios_texts.hpp"
#include "save_shelf.hpp"
#include "saves.hpp"
#include "file_store.hpp"
#include "file_worker.hpp"
#include "input.hpp"
#include "linux_pads.hpp"
#include "mods.hpp"
#include "pause_rest.hpp"
#include "quick_presses.hpp"
#include "speech.hpp"
#include "text_table.hpp"
#include "wheel.hpp"
#include "battery_watch.hpp"
#include "cooling.hpp"
#include "window_place.hpp"
#include "path.hpp"
#include "settings.hpp"

namespace {
int failures = 0;
#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                                  \
        }                                                                                \
    } while (0)

struct Motors {
    Uint16 left = 0, right = 0;
};
bool SDLCALL rumble_motors(void* user, Uint16 left, Uint16 right) {
    *static_cast<Motors*>(user) = {left, right};
    return true;
}

// No temporary left behind in `folder` (file_store's ".tmp." siblings).
bool no_temporaries(const std::filesystem::path& folder) {
    for (const auto& entry : std::filesystem::directory_iterator(folder))
        if (qilin::utf8_path(entry.path().filename()).find(".tmp.") != std::string::npos) return false;
    return true;
}
}  // namespace

int main() {
    using namespace qilin::platform;
    namespace fs = std::filesystem;
    // A folder named outside every code page, as a player's may be.
    const fs::path root = fs::temp_directory_path() / qilin::native_path("qilin-pirates-platform-\xc3\xa9-\xe4\xbf\x9d\xe5\xad\x98");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    {
        // One copy of the game at a time on a data folder (run.cpp): a second
        // lock on it is refused while it's held; let go, the lock file is gone
        // on Windows (none left behind after a run) and it can be taken again.
        const fs::path held = (fs::temp_directory_path() / "qilin-pirates-lock-test").concat("-" + std::to_string(std::random_device{}()));
        fs::create_directories(held);
        std::string why;
        CHECK(lock_folder(held, "test.lock", 0, &why) && why.empty());
        CHECK(!lock_folder(held, "test.lock", 0, &why));
        CHECK(lock_folder(held / "missing" / "deeper", "test.lock", 0, &why) && !why.empty());  // can't be made: the game goes on
        CHECK(fs::exists(held / "test.lock"));
        unlock_folder();
#ifdef _WIN32
        CHECK(!fs::exists(held / "test.lock"));  // deleted on close
#endif
        CHECK(lock_folder(held, "test.lock", 0, &why) && why.empty());
        unlock_folder();
        std::error_code held_ec;
        fs::remove_all(held, held_ec);
    }

    {
        // The mouse's cursor over the game: hidden once the mouse has been
        // still for a moment, back as it moves, kept while the menu is up.
        CursorTimer cursor;
        CHECK(cursor.visible(0, false) && !cursor.visible(CursorTimer::kShownMs, false));
        cursor.moved(10000);
        CHECK(cursor.visible(10000 + CursorTimer::kShownMs - 1, false) && !cursor.visible(10000 + CursorTimer::kShownMs, false));
        CHECK(cursor.visible(60000, true) && cursor.visible(60001, false) && !cursor.visible(60000 + CursorTimer::kShownMs, false));
    }
    {
        // A press between two looks is held at the next one; not a bounce,
        // not at a full rate of looks, not after a long time without one.
        QuickPresses<8> quick;
        const std::bitset<8> none;
        CHECK(quick.look(none, 1000).none());
        quick.press(3);
        CHECK(quick.look(none, 1030).test(3) && quick.look(none, 1060).none());
        quick.press(3);
        CHECK(quick.look(none, 1070).none() && quick.look(none, 1100).none());
        std::bitset<8> held;
        held.set(2);
        CHECK(quick.look(held, 1130).none());
        quick.press(2);
        CHECK(quick.look(none, 1160).none());
        quick.press(1);
        CHECK(quick.look(none, 3000).none());
        quick.press(1), quick.drop();
        CHECK(quick.look(none, 3030).none());
    }
    {
        // A steering wheel's layout, by where its pedals rest.
        const auto has = [](const std::string& line, const char* part) { return line.contains(part); };
        const std::vector<int16_t> up{0, 32767, 32767, 32767}, down{-3, -32768, -32768}, middle{0, 0}, mixed{-32768, 0, 32767, -32768};
        std::string m = wheel_mapping("030000006d0400004fc2000000000000", "G29, wheel", 4, 25, 1, up);
        CHECK(m.starts_with("030000006d0400004fc2000000000000,G29  wheel,leftx:a0,"));
        CHECK(has(m, "righttrigger:~a1,") && has(m, "lefttrigger:~a2,") && !has(m, "a3") && has(m, "a:b0,") && has(m, "rightshoulder:b4,"));
        CHECK(has(m, "back:b8,") && has(m, "start:b9,") && !has(m, ":b6,") && has(m, "dpup:h0.1,"));
        m = wheel_mapping("0", "Wheel", 3, 8, 0, down);
        CHECK(has(m, "righttrigger:a1,") && has(m, "lefttrigger:a2,") && !has(m, "dpup") && !has(m, "start:"));
        m = wheel_mapping("0", "", 2, 6, 1, middle);
        CHECK(has(m, ",Steering wheel,") && has(m, "righttrigger:-a1,") && has(m, "lefttrigger:+a1,"));
        m = wheel_mapping("0", "Wheel", 4, 0, 0, mixed);
        CHECK(has(m, "righttrigger:~a2,") && has(m, "lefttrigger:a3,"));
    }
    {
        // The files written behind the game: in order, the newest of a slot
        // alone, what a job says handed back, a job that throws said too.
        FileWorker worker;
        std::atomic<bool> go{false};
        std::vector<int> ran;  // (the worker's alone until wait)
        worker.post([&]() -> std::string {
            while (!go) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            return "first";
        });
        for (int n = 1; n <= 3; ++n) worker.post([&ran, n]() -> std::string { ran.push_back(n); return {}; }, kSettingsFileSlot);
        worker.post([]() -> std::string { throw std::runtime_error("disk gone"); });
        CHECK(!worker.wait(std::chrono::milliseconds(20)) && !worker.looks_idle());
        go = true;
        CHECK(worker.wait(std::chrono::seconds(5)) && ran == std::vector<int>{3} && worker.looks_idle());
        const auto notes = worker.take_notes();
        CHECK(notes.size() == 2 && notes[0] == "first" && notes[1].contains("disk gone") && worker.take_notes().empty());
    }
    {
        // An earlier state of a save out of the history, by its copies' dates; the request kept for the next start.
        const fs::path data = root / "earlier", folder = saves::game_folder(data), save = folder / "Barbados.pirates_savegame";
        const fs::path history = saves::history_of(data, save);
        const auto now = fs::file_time_type::clock::now();
        const auto put = [&](const fs::path& file, std::string_view bytes, int minutes_ago) {
            fs::create_directories(file.parent_path());
            std::ofstream(file, std::ios::binary) << bytes;
            fs::last_write_time(file, now - std::chrono::minutes(minutes_ago));
        };
        CHECK(!history.empty() && saves::history_of(data, root / "elsewhere").empty());
        // What the game writes first in a save: the captain, the place and the date, in its code page.
        const std::string heading = "Ren\xE9|(Apprentice)|in St. Kitts|1 January, 1660";
        const saves::Title title = saves::title(std::string(1, char(heading.size())) + std::string(3, '\0') + heading + "more");
        CHECK(title.captain == "Ren\xC3\xA9" && title.place == "in St. Kitts" && title.date == "1 January, 1660");
        CHECK(saves::title("").captain.empty() && saves::title(std::string(512, 'x')).captain.empty());
        put(save, "now", 1);
        put(history / "1.bin", "older", 60), put(history / "2.bin", "oldest", 300);
        const auto list = earlier_saves(data);
        CHECK(list.size() == 2 && list[0].name == "Barbados" && list[0].file == "My Games/Pirates/Barbados.pirates_savegame" &&
              list[0].before > list[1].before && list[0].when.size() == 16);
        std::string why;
        if (list.size() == 2) {
            const auto first = earlier_file(data, list[0], &why), second = earlier_file(data, list[1], &why);
            CHECK(first && first->second == "older" && second && second->second == "oldest");
            CHECK(!restore_asked(data) && ask_restore(data, list[1]) && restore_asked(data) && *restore_asked(data) == list[1]);
            std::string bytes;
            CHECK(put_earlier_back(data) && !restore_asked(data) && read_file(save, bytes) && bytes == "oldest");
            CHECK(read_file(history / "1.bin", bytes) && bytes == "now" && read_file(history / "3.bin", bytes) && bytes == "oldest");
            CHECK(!put_earlier_back(data));
        }
        // A clock set back between two savings: the copy made last is dated before the older ones, and is still the
        // newest. Savings a few seconds apart are choices of their own once half a minute is over.
        const fs::path clocked = root / "clocked", its = saves::history_of(clocked, saves::game_folder(clocked) / "a.pirates_savegame");
        put(its / "1.bin", "newest", 120), put(its / "2.bin", "middle", 30), put(its / "3.bin", "first", 180);
        const auto by_number = earlier_saves(clocked);
        CHECK(by_number.size() == 3);
        for (size_t k = 0; k < by_number.size() && k < 3; ++k) {
            const auto state = earlier_file(clocked, by_number[k], &why);
            CHECK(state && state->second == (k == 0 ? "newest" : k == 1 ? "middle" : "first"));
        }
        const fs::path quick = root / "quick", often = saves::history_of(quick, saves::game_folder(quick) / "b.pirates_savegame");
        for (int n = 1; n <= 4; ++n) {
            put(often / (std::to_string(n) + ".bin"), "state " + std::to_string(n), 0);
            fs::last_write_time(often / (std::to_string(n) + ".bin"), now - std::chrono::seconds(20 * n));
        }
        const auto quickly = earlier_saves(quick);
        CHECK(quickly.size() == 2);
        if (quickly.size() == 2) {
            const auto newest = earlier_file(quick, quickly[0], &why);
            CHECK(newest && newest->second == "state 2");
        }
        EarlierSave elsewhere;
        elsewhere.file = "My Games/../../a.pirates_savegame", elsewhere.before = 1;
        CHECK(!earlier_file(data, elsewhere, &why) && ask_restore(data, elsewhere) && !restore_asked(data));
        cancel_restore(data);

        // A save written beside its place, then put there; what a stopped run left half written goes.
        put(saves::being_written(save), "newer", 0);
        std::string bytes;
        CHECK(saves::put_in_place(data, save) && read_file(save, bytes) && bytes == "newer");
        CHECK(read_file(history / "1.bin", bytes) && bytes == "oldest" && !fs::exists(saves::being_written(save)));
        for (int n = 0; n < 8; ++n) {
            put(saves::being_written(save), "again", 0);
            CHECK(saves::put_in_place(data, save));
        }
        CHECK(fs::exists(history / "8.bin") && !fs::exists(history / "9.bin"));
        // Many more within the hour: yesterday's and last week's stay.
        for (const auto& [n, hours, words] : {std::tuple(6, 2, "today"), std::tuple(7, 30, "yesterday"), std::tuple(8, 200, "last week")})
            put(history / (std::to_string(n) + ".bin"), words, 0),
                fs::last_write_time(history / (std::to_string(n) + ".bin"), fs::file_time_type::clock::now() - std::chrono::hours(hours));
        for (int n = 0; n < 12; ++n) {
            put(saves::being_written(save), "again", 0);
            CHECK(saves::put_in_place(data, save));
        }
        for (const auto& [n, words] : {std::pair(6, "today"), std::pair(7, "yesterday"), std::pair(8, "last week")})
            CHECK(read_file(history / (std::to_string(n) + ".bin"), bytes) && bytes == words);
        put(saves::being_written(save), "ha", 0);
        CHECK(saves::remove_unfinished(data) == 1 && !fs::exists(saves::being_written(save)) && fs::exists(save));

        // All of them in one archive and back; names that would leave the folder aren't taken.
        put(folder / "Custom" / "Flags" / "mine.dds", "flag", 5), put(folder / "Config.ini", "[User Settings]", 5);
        std::vector<saves::File> files;
        CHECK(saves::collect(folder, files, &why) && files.size() == 2 && saves::list(files).size() == 1 && saves::list(files)[0].name == "Barbados");
        const std::string archive = saves::pack(files);
        const auto back = saves::unpack(archive, &why);
        CHECK(back && back->size() == 2 && (*back)[0].bytes == "again" && (*back)[1].name == "Custom/Flags/mine.dds");
        CHECK(!saves::unpack(archive.substr(0, archive.size() - 30), &why) && !saves::unpack("no zip", &why));
        std::string damaged = archive;
        damaged[damaged.find("again")] = 'A';
        CHECK(!saves::unpack(damaged, &why) && why.contains("checksum"));
        const auto outside = saves::unpack(saves::pack({{"../Custom/../x.pirates_savegame", "x", 0}, {"Custom/../y", "y", 0}, {"a/b.exe", "z", 0}}), &why);
        CHECK(outside && outside->size() == 1 && outside->front().name == "x.pirates_savegame");

        // A name that isn't UTF-8, as older programs pack them: no path can be made of it.
        const auto foreign = saves::unpack(saves::pack({{"B\xE9 lize.pirates_savegame", "x", 0}, 
                                                       {"Custom/\xED\xA0\x80", "y", 0},
                                                        {"Bogot\xC3\xA1.pirates_savegame", "z", 0}}), &why);
        CHECK(foreign && foreign->size() == 1 && foreign->front().bytes == "z");

        // One another program packed (Python's zipfile here: deflated, with a Mac's files beside them).
        static constexpr std::string_view kPacked =
            "504b03041400000008008318225c94e77c51370200008b040000200000004d792073617665732f4e61737361752e706972617465735f736176656761"
            "6d651d93c715c43008445b324184de287effecc14fb64913d07776797b56e7efa22ef72a6fececfbce9c339328194b0a39fe38672f3cc9a79abc4cce"
            "c97bbef7baaec82bcee6bbf93fc497bc25dffbd6cfded26dce974eed7468aaf3ea8b2b2abafae6f96d100784fbb901d018f691fa3184b3f91efe2ff1"
            "00670adfd03120f291c2fc20e5c56d0f9c98180deea1855d41b8c95df38396090c747309e577cdb9a2ff311dc06994352d13609adee789640620a675"
            "0184904999efa1c8a042dcd407375201c5c082cf401d5cce6b82bb60397402ba23758e5f2d3a19b3a988c78081064d038625880f750745e31ccd92b9"
            "3530716834719cab46713908ce0cc5177c8c806d36f550443f87d17b74f7e0d3100fd84cdc20152a4f2262fe4857b603b716779ce715bf394d7a53d6"
            "83020c43e666b0bc43d662d6d22030a9f0795bfa4808bd7fbc3310e716dfc3a5199829a579e3ad04a1b2616154a4a000cf81fbc0b40f5158aa5a8642"
            "9c051e44709a3e11066e6040a7ca611a12252831bab3122e73f059a621529363cfa0064d80c762a0549280ac91c4fab8313817a5cf24c4a6e1bd61cf"
            "635d16155226b7386bc3f08c9b50d86a68fe56fbc254906059326d4112acd0704102928345be22cd858160ffbd901eb25b9a685b6529ac786af40d8c"
            "551c665a74fa37301ce60d1b67fcc85f2ee7a4cc2cb6583b89f468fdd872a193cec85f88e6b8d4c00bcae6e9eac14ecb882d902a5d39c92ed4101c50"
            "25574bbb488601a6e5efff1ee3165ded93536806e0d15eb239702caa7e504b03041400000008008318225c65eb131705000000030000002b0000005f"
            "5f4d41434f53582f4d792073617665732f2e5f4e61737361752e706972617465735f7361766567616d65cb4d4c0600504b0304140000000800831822"
            "5cd568d6cf05000000100000001f0000004d792073617665732f41727562612e706972617465735f7361766567616d654b4c440500504b0102140014"
            "00000008008318225c94e77c51370200008b0400002000000000000000000000008001000000004d792073617665732f4e61737361752e7069726174"
            "65735f7361766567616d65504b010214001400000008008318225c65eb131705000000030000002b00000000000000000000008001750200005f5f4d"
            "41434f53582f4d792073617665732f2e5f4e61737361752e706972617465735f7361766567616d65504b010214001400000008008318225cd568d6cf"
            "05000000100000001f00000000000000000000008001c30200004d792073617665732f41727562612e706972617465735f7361766567616d65504b05"
            "060000000003000300f4000000050300000000";
        const auto digit = [](char ch) { return ch <= '9' ? ch - '0' : ch - 'a' + 10; };
        std::string packed, numbers;
        for (size_t k = 0; k < kPacked.size(); k += 2) packed += char(digit(kPacked[k]) << 4 | digit(kPacked[k + 1]));
        for (int k = 0; k < 300; ++k) numbers += std::to_string(k * k % 997) + "|";
        const auto theirs = saves::unpack(packed, &why);
        CHECK(theirs && theirs->size() == 2 && (*theirs)[0].bytes == std::string(16, 'a') && (*theirs)[1].name == "Nassau.pirates_savegame" && (*theirs)[1].bytes == numbers);
        for (size_t k = 64; k < 400; k += 7) {  // (any damage is found, and none of it reads or writes beside the data)
            std::string bad = packed;
            bad[k] = char(bad[k] ^ 0x55);
            CHECK(!saves::unpack(bad, &why));
        }

        // What the archive packs comes back: runs, text, noise, and copies from as far back as the format goes.
        std::string mixed(100'000, '\0');
        uint32_t noise = 1;
        for (size_t k = 0; k < 50'000; ++k) mixed += char((noise = noise * 1664525 + 1013904223) >> 24);
        mixed += mixed.substr(mixed.size() - 32'767, 3000) + numbers + mixed.substr(99'990, 500) + numbers;
        const std::string both = saves::pack({{"a.pirates_savegame", mixed, 0}, {"b.pirates_savegame", "", 0}, {"champ.ion", std::string(600, '\3'), 0}});
        const auto again = saves::unpack(both, &why);
        CHECK(again && again->size() == 3 && (*again)[0].bytes == mixed && (*again)[1].bytes.empty() && (*again)[2].bytes == std::string(600, '\3'));
        CHECK(both.size() < 70'000);

        // The game's own files: a sound one is copied, an emptied one put back, a hall with more in it left alone.
        put(folder / "KeyMap.ini", "W = 3", 5), put(folder / "champ.ion", "champions", 5);
        saves::look_after_game_files(data);
        put(folder / "KeyMap.ini", std::string(5, '\0'), 5), put(folder / "champ.ion", "cha", 5), put(folder / "Config.ini", "[User Settings] 2", 5);
        saves::look_after_game_files(data);
        CHECK(read_file(folder / "KeyMap.ini", bytes) && bytes == "W = 3" && read_file(folder / "champ.ion", bytes) && bytes == "champions");
        CHECK(read_file(folder / "Config.ini", bytes) && bytes == "[User Settings] 2" && saves::take_notes().size() == 2);
        put(folder / "Config.ini", "[User Settings]", 5);
        CHECK(saves::restore(folder, {{"champ.ion", "older", 0}}, &why) && read_file(folder / "champ.ion", bytes) && bytes == "champions");
        fs::remove(folder / "champ.ion");

        // A save a power cut left without its world: the newest sound one of its history takes its place.
        {
            const fs::path hurt = folder / "Hurt.pirates_savegame", its_history = saves::history_of(data, hurt);
            const std::string whole = std::string("\x0F\0\0\0Anne|(x)|a|1660", 19) + std::string(1'000'000, '\1');
            put(hurt, std::string(2000, '\0'), 5), put(its_history / "1.bin", "nothing", 5), put(its_history / "2.bin", whole, 5);
            saves::mend(data);
            const auto notes = saves::take_notes();
            CHECK(read_file(hurt, bytes) && bytes == whole && !notes.empty() && notes.front().starts_with("The save Hurt was damaged"));
            CHECK(fs::exists(folder / "Hurt.pirates_savegame.damaged"));
            for (const auto& e : std::vector<fs::path>{hurt, folder / "Hurt.pirates_savegame.damaged"}) fs::remove(e);
        }

        // The backups: one a change, the newest first, the oldest gone.
        const fs::path kept = saves::backup_folder(data);
        fs::path made;
        CHECK(saves::back_up(kept, files, 2, &made, &why) && !made.empty() && saves::back_up(kept, files, 2, &made, &why) && made.empty());
        for (const char* text : {"b1", "b2"}) {
            files[0].bytes = text;
            CHECK(saves::back_up(kept, files, 2, &made, &why) && !made.empty());
        }
        const auto backups = saves::backups(kept);
        CHECK(backups.size() == 2 && backups[0].file == made && backups[0].when.size() == 16);

        // The original game's saves: copied where no save has the name, and left as they are.
        const fs::path documents = root / "documents", original = documents / "My Games" / "Sid Meier's Pirates!";
        put(original / "Barbados.pirates_savegame", "theirs", 9), put(original / "Tortuga.pirates_savegame", "tortuga", 9);
        put(original / "Config.ini", "theirs", 9);
        const auto from = saves::original_folders(documents, root / "app");
        CHECK(from.size() == 1 && from[0] == original);
        CHECK(saves::import_new(original, data, &why) == 1 && read_file(save, bytes) && bytes == "again");
        CHECK(read_file(folder / "Tortuga.pirates_savegame", bytes) && bytes == "tortuga" && read_file(folder / "Config.ini", bytes) && bytes == "[User Settings]");
        CHECK(read_file(original / "Tortuga.pirates_savegame", bytes) && bytes == "tortuga" && saves::import_new(original, data, &why) == 0);
        CHECK(!saves::import_new(root / "nowhere", data, &why));
        // (And in a Wine prefix: the game's own, and Proton's under the home folder.)
        const fs::path installed = root / "bottle/drive_c/GOG Games/Pirates", home = root / "home";
        fs::create_directories(installed);
        put(root / "bottle/drive_c/users/anne/Documents/My Games/Sid Meier's Pirates!/A.pirates_savegame", "a", 9);
        put(home / ".steam/steam/steamapps/compatdata/123/pfx/drive_c/users/steamuser/Documents/x.txt", "x", 9);
        const auto wine = saves::wine_documents(home, installed);
        CHECK(wine.size() == 2 && saves::original_folders(wine[0], installed).size() == 1 && saves::original_folders(wine[1], installed).empty());
        // The iPad's messages: each in each language, with its gap.
        for (const auto& text : ios::kIosTexts)
            for (const std::string_view each : text)
                CHECK(!each.empty() && (each.find("%s") == std::string_view::npos) == (text[0].find("%s") == std::string_view::npos));
        CHECK(ios::ios_text(ios::Text::NotStarted, "de", "70").find("Code 70") != std::string::npos && ios::ios_text(ios::Text::Quit, "xx") == "Quit");
        CHECK(saves::take_notes().empty());
        const std::string line = "Anne Bonny|(Apprentice)|near Nevis|11 January, 1660";
        const std::string start = std::string("\x33\0\0\0", 4) + line + std::string(64, '\1');
        CHECK(line.size() == 0x33 && saves::damage(start, 1'028'035).empty() && !saves::damage(start, 300'000).empty());
        CHECK(!saves::damage("", 0).empty() && !saves::damage("\x33", 1).empty() && !saves::damage(start.substr(0, 20), 20).empty());
        CHECK(!saves::damage(std::string(512, '\xA7'), 1'028'035).empty() && !saves::damage(std::string(512, '\0'), 1'028'035).empty());
    }
    {
        // The sound's cushion: it grows at the third gap within ten seconds,
        // to 160 ms at most, and comes down after ten minutes without one.
        GrownCushion g;
        uint64_t at = 1000;
        const auto bad = [&] { return g.dry(at += 100) || g.dry(at += 100) || g.dry(at += 100); };
        const auto minutes = [&](uint32_t n) {
            bool less = false;
            for (uint32_t k = 0; k < n * 60; ++k) less |= g.played(48000, 48000), at += 1000;
            return less;
        };
        CHECK(!minutes(30) && g.ms() == 0 && bad() && bad() && g.ms() == 40);
        CHECK(!minutes(9) && !g.dry(at) && !minutes(9) && minutes(1) && g.ms() == 20);
        CHECK(bad() && g.ms() == 40 && !minutes(19) && minutes(1) && minutes(20) && g.ms() == 0 && !minutes(60));
        for (int k = 0; k < 12; ++k) bad();
        CHECK(g.ms() == GrownCushion::kMostGrownMs);
        CHECK(AudioOut::cushion_for(0, 0) == 60 && AudioOut::cushion_for(480, 48000) == 60 && AudioOut::cushion_for(1920, 48000) == 100 &&
              AudioOut::cushion_for(48000, 48000) == 200);
    }
    // The settings: written, replaced (Windows too), read back; a BOM from an editor accepted.
    Settings s = default_settings();
    s.volume = 37;
    s.sound_device = "USB interface";
    CHECK(save_settings(root, s));
    s.volume = 62;
    CHECK(save_settings(root, s));
    CHECK(load_settings(root).volume == 62);
    CHECK(load_settings(root).sound_device == "USB interface");
    std::vector<std::string> warnings;
    CHECK(parse_settings("\xef\xbb\xbf[sound]\r\nvolume = 27\r\n", warnings).volume == 27 && warnings.empty());
    CHECK(no_temporaries(root));
    // A settings file that is there but can't be read (here a folder) gives
    // the defaults and is left as it is, never replaced with them.
    {
        const fs::path locked = root / "locked";
        fs::create_directories(settings_file(locked));
        CHECK(load_settings(locked).volume == default_settings().volume);
        CHECK(fs::is_directory(settings_file(locked)));
    }
    // A file with a line that can't be read (a hand edit, "vsync = of") is
    // kept as pirates.ini.bak, as the next save leaves that line out; one
    // with only a newer version's setting (kept on save) isn't copied.
    {
        const fs::path edited = root / "edited", newer = root / "newer";
        fs::create_directories(edited);
        fs::create_directories(newer);
        std::ofstream(settings_file(edited), std::ios::binary) << "[display]\nvsync = of\n";
        std::ofstream(settings_file(newer), std::ios::binary) << "[display]\nhdr_glow = 3\n";
        fs::path backup = settings_file(edited), newer_backup = settings_file(newer);
        backup += ".bak";
        newer_backup += ".bak";
        CHECK(load_settings(edited).dropped_lines && !load_settings(newer).dropped_lines);
        std::string kept;
        CHECK(read_file(backup, kept) && kept.contains("vsync = of"));
        CHECK(!fs::exists(newer_backup));
        CHECK(no_temporaries(edited));
    }
    // Temporaries a crash left mid-write are removed at the next start; other
    // files, and temporaries in subfolders, are left alone.
    {
        const fs::path crashed = root / "crashed";
        fs::create_directories(crashed / "partition1");
        std::ofstream(crashed / ".qilin.tmp.write.123.0", std::ios::binary) << "half";
        std::ofstream(crashed / ".qilin.tmp.write.123.1", std::ios::binary) << "half";
        std::ofstream(crashed / "keep.bin", std::ios::binary) << "keep";
        std::ofstream(crashed / "partition1" / ".qilin.tmp.write.9.0", std::ios::binary) << "x";
        CHECK(remove_stale_temporaries(crashed) == 2);
        CHECK(fs::exists(crashed / "keep.bin") && fs::exists(crashed / "partition1" / ".qilin.tmp.write.9.0"));
        CHECK(!fs::exists(crashed / ".qilin.tmp.write.123.0") && remove_stale_temporaries(crashed) == 0);
        CHECK(remove_stale_temporaries(root / "no-such-folder") == 0);
    }

    // file_store: a destination that can't be replaced isn't, and leaves no temporary.
    const fs::path blocked = root / "blocked";
    fs::create_directory(blocked);
    CHECK(!atomic_write(blocked, "must fail"));
    CHECK(fs::is_directory(blocked));
    std::string unchanged = "untouched";
    CHECK(!read_file(blocked, unchanged) && unchanged == "untouched");
    CHECK(!read_file(root / "missing", unchanged) && unchanged == "untouched");
    CHECK(no_temporaries(root));
    // Copies (the save history's) stream past a chunk, keep every byte and
    // replace what was there; a failed one leaves the destination as it was.
    const fs::path source = root / qilin::native_path("source-\xc3\xa9.bin"), destination = root / "snapshot.bin";
    std::string contents(200003, '\0');
    for (size_t i = 0; i < contents.size(); ++i) contents[i] = char((i * 37 + i / 251) & 255);
    CHECK(atomic_write(source, contents));
    CHECK(atomic_copy(source, destination));
    std::string copied;
    CHECK(read_file(destination, copied) && copied == contents);
    CHECK(atomic_write(source, "new version") && atomic_copy(source, destination));
    CHECK(read_file(destination, copied) && copied == "new version");
    CHECK(!atomic_copy(root / "missing", destination));
    CHECK(read_file(destination, copied) && copied == "new version");
    CHECK(!atomic_copy(blocked, destination) && !atomic_copy(source, blocked));
    CHECK(read_file(destination, copied) && copied == "new version");
#if defined(_WIN32)
    // A file that can't be read to its end isn't taken for a shorter one.
    CHECK(atomic_write(source, contents));
    if (std::FILE* held = _wfopen(source.c_str(), L"r+b")) {
        CHECK(_lseek(_fileno(held), 150000, SEEK_SET) == 150000 && _locking(_fileno(held), _LK_NBLCK, 10) == 0);
        std::string part = "as it was";
        CHECK(!atomic_copy(source, destination) && !read_file(source, part) && part == "as it was");
        std::fclose(held);
    }
    CHECK(read_file(destination, copied) && copied == "new version");
#endif
    CHECK(atomic_copy(destination, destination));  // onto itself: nothing changes
    CHECK(read_file(destination, copied) && copied == "new version");
    // One marked read-only (copied from a disc or an archive) is replaced all the same.
    fs::permissions(destination, fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write, fs::perm_options::remove, ec);
    CHECK(atomic_write(destination, "over it"));
    CHECK(read_file(destination, copied) && copied == "over it");
    CHECK(atomic_write(source, "") && atomic_copy(source, destination));
    CHECK(fs::file_size(destination) == 0);
    CHECK(no_temporaries(root));
    fs::remove_all(root, ec);

    // The sticks' dead zone: within it the centre, beyond it the rest of the
    // travel stretched to the full range; none at 0.
    {
        auto zoned = [](int16_t x, int16_t y, uint32_t percent) {
            stick_dead_zone(&x, &y, percent);
            return std::array<int16_t, 2>{x, y};
        };
        CHECK((zoned(3000, -3000, 20) == std::array<int16_t, 2>{0, 0}));
        CHECK((zoned(32767, 0, 20) == std::array<int16_t, 2>{32767, 0}));
        CHECK((zoned(0, -32767, 20) == std::array<int16_t, 2>{0, -32767}));
        CHECK((zoned(16384, 0, 20) == std::array<int16_t, 2>{12288, 0}));
        CHECK((zoned(1234, -4321, 0) == std::array<int16_t, 2>{1234, -4321}));
    }

    // The controllers' buttons moved (the settings menu's Controls): each
    // control reads the one it's given, sticks and triggers as buttons past a
    // quarter of the way, buttons as sticks and triggers fully; unchanged
    // with the defaults.
    {
        PadState raw;
        raw.connected = true;
        raw.analog[kPadA] = 255;
        raw.analog[kPadRightTrigger] = 40;
        raw.buttons = kPadStart;
        raw.thumbs[0] = -32768;
        raw.thumbs[1] = 12000;
        CHECK(remap_pad(raw, default_pad_map()) == raw);
        {   // A paddle in a control's place.
            PadMap paddles = default_pad_map();
            paddles[kCtlA] = kExtraPaddle2, paddles[kCtlStart] = kExtraMisc;
            PadState back{};
            back.connected = true;
            back.extras = uint8_t(1u << (kExtraPaddle2 - kExtraPaddle1) | 1u << (kExtraMisc - kExtraPaddle1));
            const PadState got = remap_pad(back, paddles);
            CHECK(got.analog[kPadA] == 255 && (got.buttons & kPadStart) && got.analog[kPadB] == 0);
        }
        PadMap map = default_pad_map();
        map[kCtlA] = kCtlB;                 // A on B (not pressed), B on A
        map[kCtlB] = kCtlA;
        map[kCtlUp] = kCtlLeftStickLeft;    // the d-pad's up on the stick pushed left
        map[kCtlDown] = kCtlRightTrigger;   // a trigger pulled too little to press a button
        map[kCtlLeftTrigger] = kCtlStart;   // the left trigger on Start
        map[kCtlStart] = kControlCount;     // Start on nothing
        map[kCtlLeftStickLeft] = kCtlLeftStickRight;
        map[kCtlLeftStickRight] = kCtlLeftStickLeft;
        const PadState moved = remap_pad(raw, map);
        CHECK(moved.connected && moved.analog[kPadA] == 0 && moved.analog[kPadB] == 255 && moved.analog[kPadLeftTrigger] == 255);
        CHECK(moved.analog[kPadRightTrigger] == 40 && moved.buttons == kPadUp);
        CHECK(moved.thumbs[0] == 32767 && moved.thumbs[1] == 12000);
        // A trigger given a button, resting at the line, doesn't chatter: pressed
        // from a quarter, held down to three sixteenths, let go below.
        PadMap on_trigger = default_pad_map();
        on_trigger[kCtlStart] = kCtlRightTrigger;
        PadState t;
        t.connected = true;
        t.analog[kPadRightTrigger] = 60;  // under a quarter (64)
        CHECK(!(remap_pad(t, on_trigger).buttons & kPadStart));
        t.analog[kPadRightTrigger] = 70;
        const uint16_t down = remap_pad(t, on_trigger).buttons;
        CHECK(down & kPadStart);
        t.analog[kPadRightTrigger] = 55;  // back under a quarter, above three sixteenths (48)
        CHECK(remap_pad(t, on_trigger, down).buttons & kPadStart);
        CHECK(!(remap_pad(t, on_trigger).buttons & kPadStart));  // (not held before: not pressed)
        t.analog[kPadRightTrigger] = 40;
        CHECK(!(remap_pad(t, on_trigger, down).buttons & kPadStart));
    }

    // The window's place (window.txt): read back, refused when it isn't one,
    // and fitted to the screens there are now.
    {
        const WindowPlace kept{{100, 80, 1280, 720}, true};
        const auto back = parse_place(place_text(kept));
        CHECK(back && *back == kept);
        CHECK(!parse_place("") && !parse_place("1 2 3 4 normal") && !parse_place("0 0 800 600 sideways"));
        const PlaceRect screens[] = {{0, 0, 1920, 1040}, {1920, 0, 2560, 1400}};
        CHECK(fit_place({100, 80, 1280, 720}, screens) == (PlaceRect{100, 80, 1280, 720}));      // whole, as it was
        CHECK(fit_place({2000, 100, 1600, 900}, screens) == (PlaceRect{2000, 100, 1600, 900}));  // on the second screen
        const PlaceRect gone = fit_place({5000, 100, 1280, 720}, screens);                      // its screen unplugged
        CHECK(gone.w == 1280 && gone.h == 720 && gone.x >= 0 && gone.x + gone.w <= 1920);
        const PlaceRect big = fit_place({0, 0, 4000, 3000}, std::span(screens, 1));              // larger than the screen
        CHECK(big.w <= 1920 && big.h <= 1040 && big.x >= 0 && big.y >= 32);
        const PlaceRect off = fit_place({-1250, 300, 1280, 720}, screens);                       // nearly off the left edge
        CHECK(off.x + off.w >= 100 && off.y == 300);
    }

    // Linux's list of input devices: the controllers in it (a "js" handler and
    // a gamepad's or joystick's first button), not keyboards or mice.
    {
        const char* list =
            "I: Bus=0003 Vendor=045e Product=028e Version=0110\n"
            "N: Name=\"Microsoft X-Box 360 pad\"\n"
            "H: Handlers=event21 js0 \n"
            "B: KEY=7cdb000000000000 0 0 0 0\n"
            "\n"
            "I: Bus=0003 Vendor=046d Product=c52b Version=0111\n"
            "N: Name=\"Logitech Keyboard\"\n"
            "H: Handlers=sysrq kbd event3 \n"
            "B: KEY=1000000000007 ff9f207ac14057ff febeffdfffefffff fffffffffffffffe\n";
        const auto pads = listed_pads(list);
        CHECK(pads.size() == 1 && pads[0].name == "Microsoft X-Box 360 pad" && pads[0].event == "event21");
    }

    // Rumble: set, stopped when the setting goes off, by the settings menu,
    // and when the controllers go (the player's shutdown).
    CHECK(SDL_Init(SDL_INIT_GAMEPAD | SDL_INIT_EVENTS));
    Motors motors;
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.name = "Pirates test controller";
    desc.userdata = &motors;
    desc.Rumble = rumble_motors;
    const SDL_JoystickID first = SDL_AttachVirtualJoystick(&desc);
    CHECK(first && SDL_IsGamepad(first));
    {
        Input input;
        CHECK(input.start());
        {
            // The player's gamecontrollerdb.txt saved by Notepad as "Unicode" (UTF-16), or with a UTF-8 mark: read as the text it is
            // (SDL finds no layout in the one, and not the first in the other).
            const auto file = std::filesystem::temp_directory_path() / (std::to_string(std::random_device{}()) + "-qilin-gamecontrollerdb-marked.txt");
            const std::string rest = ",Marked pad,a:b1,start:b0,platform:" + std::string(SDL_GetPlatform()) + ",\r\n";
            std::string wide = "\xFF\xFE";
            for (const char ch : "03000000fe0000007e51000000000000" + rest) (wide += ch) += '\0';
            CHECK(atomic_write(file, wide) && input.add_mappings(file) == 1);
            CHECK(atomic_write(file, "\xEF\xBB\xBF" "03000000fd0000007e51000000000000" + rest) && input.add_mappings(file) == 1);
            std::error_code gone;
            std::filesystem::remove(file, gone);
        }
        input.rumble(0, 12345, 23456);
        CHECK(motors.left == 12345 && motors.right == 23456);
        // The motors run until the game changes them, as XInputSetState's do:
        // still on well after a moment (SDL ends a rumble when its time is up).
        SDL_Delay(400);
        SDL_UpdateJoysticks();
        CHECK(motors.left == 12345 && motors.right == 23456);
        input.set_rumble_strength(50);
        CHECK(motors.left == 6172 && motors.right == 11728);
        input.set_rumble_strength(0);
        CHECK(!motors.left && !motors.right);
        input.set_rumble_strength(100);
        CHECK(motors.left == 12345 && motors.right == 23456);
        input.set_rumble(false);
        CHECK(!motors.left && !motors.right);
        input.set_rumble(true);
        input.rumble(0, 23456, 12345);
        input.stop_rumble();  // the settings menu opening, a run ending
        CHECK(!motors.left && !motors.right);
        input.rumble(0, 12345, 23456);
    }
    CHECK(!motors.left && !motors.right);  // the controllers closed
    // A fifth controller, left out while all four ports are taken, takes the
    // port the one unplugged leaves, without being plugged in again.
    {
        std::array<SDL_JoystickID, 4> extra{};
        for (SDL_JoystickID& joystick : extra) joystick = SDL_AttachVirtualJoystick(&desc);
        Input input;
        CHECK(input.start() && input.connected_ports() == 15);
        auto pump = [&] {
            SDL_Event e;
            while (SDL_PollEvent(&e)) input.on_event(e);
        };
        pump();
        CHECK(SDL_DetachVirtualJoystick(first));
        pump();
        CHECK(input.connected_ports() == 15);  // the fifth took port 1
        SDL_Joystick* fifth = SDL_OpenJoystick(extra.back());
        CHECK(fifth != nullptr);
        if (fifth) {
            CHECK(SDL_SetJoystickVirtualButton(fifth, SDL_GAMEPAD_BUTTON_SOUTH, true));
            SDL_UpdateJoysticks();
            pump();
            CHECK(input.state(0).analog[kPadA] == 255);
            CHECK(input.state(1).analog[kPadA] == 0);
            // Without the window's focus the pad reads idle (still connected)
            // and its motors rest; with the focus back both work again.
            SDL_Event focus{};
            focus.type = SDL_EVENT_WINDOW_FOCUS_LOST;
            input.rumble(0, 100, 200);
            CHECK(motors.left == 100 && motors.right == 200);
            input.on_event(focus);
            CHECK(!motors.left && !motors.right);
            CHECK(input.state(0).connected && input.state(0).analog[kPadA] == 0);
            input.rumble(0, 100, 200);
            CHECK(!motors.left && !motors.right);
            focus.type = SDL_EVENT_WINDOW_FOCUS_GAINED;
            input.on_event(focus);
            CHECK(input.state(0).analog[kPadA] == 255);
            // The game's rumble, kept while the motors rested, is taken up
            // again with the focus (it stayed off until the game set it
            // again); so too after the settings menu's pause, with what the
            // game asked for meanwhile.
            CHECK(motors.left == 100 && motors.right == 200);
            input.pause_rumble(true);
            CHECK(!motors.left && !motors.right);
            input.rumble(0, 300, 400);
            CHECK(!motors.left && !motors.right);
            input.pause_rumble(false);
            CHECK(motors.left == 300 && motors.right == 400);
            input.set_rumble(false);
            CHECK(!motors.left && !motors.right);
            input.set_rumble(true);
            CHECK(motors.left == 300 && motors.right == 400);
            input.rumble(0, 0, 0);
            CHECK(!motors.left && !motors.right);
            // The settings menu closed with A still down (on its Close
            // button): the game doesn't see it until it's let go and
            // pressed again; the sticks read as they are meanwhile.
            CHECK(SDL_SetJoystickVirtualAxis(fifth, SDL_GAMEPAD_AXIS_LEFTX, 32767));
            SDL_UpdateJoysticks();
            pump();
            input.hold_until_released();
            CHECK(input.state(0).connected && input.state(0).analog[kPadA] == 0 && input.state(0).thumbs[0] == 32767);
            // (A, which hangs, holds back no other.)
            CHECK(SDL_SetJoystickVirtualButton(fifth, SDL_GAMEPAD_BUTTON_EAST, true));
            SDL_UpdateJoysticks();
            pump();
            CHECK(input.state(0).analog[kPadA] == 0 && input.state(0).analog[kPadB] == 255);
            CHECK(SDL_SetJoystickVirtualButton(fifth, SDL_GAMEPAD_BUTTON_EAST, false));
            CHECK(SDL_SetJoystickVirtualButton(fifth, SDL_GAMEPAD_BUTTON_SOUTH, false));
            CHECK(SDL_SetJoystickVirtualAxis(fifth, SDL_GAMEPAD_AXIS_LEFTX, 0));
            SDL_UpdateJoysticks();
            pump();
            CHECK(input.state(0).analog[kPadA] == 0);
            CHECK(SDL_SetJoystickVirtualButton(fifth, SDL_GAMEPAD_BUTTON_SOUTH, true));
            SDL_UpdateJoysticks();
            pump();
            CHECK(input.state(0).analog[kPadA] == 255);
            SDL_CloseJoystick(fifth);
        }
        for (SDL_JoystickID joystick : extra) CHECK(SDL_DetachVirtualJoystick(joystick));
        pump();
        CHECK(input.connected_ports() == 0);
    }
    // A controller plugged in again takes up the rumble the game still holds
    // on port 1; one on another port starts at rest.
    {
        std::array<SDL_JoystickID, 2> pads{SDL_AttachVirtualJoystick(&desc), SDL_AttachVirtualJoystick(&desc)};
        Input input;
        CHECK(input.start() && input.connected_ports() == 3);
        auto pump = [&] {
            SDL_Event e;
            while (SDL_PollEvent(&e)) input.on_event(e);
        };
        const auto replug = [&](uint32_t port) {
            const size_t k = input.port_of(uint32_t(pads[0])) == int(port) ? 0 : 1;
            CHECK(SDL_DetachVirtualJoystick(pads[k]));
            pump();
            motors = {};
            pads[k] = SDL_AttachVirtualJoystick(&desc);
            pump();
            CHECK(input.port_of(uint32_t(pads[k])) == int(port));
        };
        pump();
        input.rumble(0, 300, 400);
        replug(0);
        CHECK(motors.left == 300 && motors.right == 400);
        input.rumble(0, 0, 0);
        replug(0);
        CHECK(!motors.left && !motors.right);
        input.rumble(1, 500, 600);
        CHECK(motors.left == 500 && motors.right == 600);
        replug(1);
        CHECK(!motors.left && !motors.right);
        for (SDL_JoystickID joystick : pads) CHECK(SDL_DetachVirtualJoystick(joystick));
        pump();
    }
    // The rumble tried from the settings menu runs under its pause, at the
    // strength set, and ends.
    {
        const SDL_JoystickID pad = SDL_AttachVirtualJoystick(&desc);
        Input input;
        CHECK(input.start());
        motors = {};
        input.rumble(0, 300, 400);
        input.pause_rumble(true);
        CHECK(!motors.left && !motors.right);
        input.set_rumble_strength(50);
        input.try_rumble();
        CHECK(motors.left == 0x6000 && motors.right == 0x6000);
        input.keep_rumbling();
        CHECK(motors.left == 0x6000);
        SDL_Delay(450);
        input.keep_rumbling();
        CHECK(!motors.left && !motors.right);
        input.pause_rumble(false);
        CHECK(motors.left == 150 && motors.right == 200);

        CHECK(SDL_DetachVirtualJoystick(pad));
    }
    // The controller on the screen: player 1's, beside a real one and
    // whatever that one's buttons are set to; let go after the menu as the
    // others are, and idle without the focus.
    {
        const SDL_JoystickID pad = SDL_AttachVirtualJoystick(&desc);
        Input input;
        CHECK(input.start());
        PadMap map = default_pad_map();
        std::swap(map[kCtlA], map[kCtlB]);
        input.set_pad(map);
        PadState touch;
        touch.analog[kPadA] = 255, touch.buttons = kPadStart, touch.thumbs[0] = -16384;
        input.set_touch(touch);
        PadState read = input.state(0);
        CHECK(read.connected && read.analog[kPadA] == 255 && !read.analog[kPadB] && read.buttons == kPadStart && read.thumbs[0] == -16384);
        CHECK(!input.state(1).analog[kPadA]);
        input.set_stick_sensitivity(50);
        CHECK(input.state(0).thumbs[0] > -8300 && input.state(0).thumbs[0] < -8100);
        input.hold_until_released();
        CHECK(!input.state(0).analog[kPadA] && !input.state(0).buttons);
        input.set_touch({});
        CHECK(input.state(0).thumbs[0] == 0);
        input.set_touch(touch);
        CHECK(input.state(0).analog[kPadA] == 255);
        SDL_Event focus{};
        focus.type = SDL_EVENT_WINDOW_FOCUS_LOST;
        input.on_event(focus);
        CHECK(!input.state(0).analog[kPadA] && input.state(0).connected);
        CHECK(SDL_DetachVirtualJoystick(pad));
    }
    // The sticks' sensitivity: the centre, a full push and the direction kept.
    {
        const auto answered = [](int x, int y, uint32_t percent) {
            std::array<int16_t, 2> stick{int16_t(x), int16_t(y)};
            stick_response(&stick[0], &stick[1], percent);
            return stick;
        };
        CHECK((answered(1234, -4321, 100) == std::array<int16_t, 2>{1234, -4321}));
        for (const uint32_t percent : {50u, 80u, 150u, 200u}) {
            CHECK((answered(0, 0, percent) == std::array<int16_t, 2>{0, 0}));
            CHECK((answered(32767, 0, percent) == std::array<int16_t, 2>{32767, 0}));
            CHECK((answered(0, -32768, percent) == std::array<int16_t, 2>{0, -32768}));
            CHECK((answered(30000, 30000, percent) == std::array<int16_t, 2>{30000, 30000}));
        }
        CHECK(std::abs(answered(8192, 0, 200)[0] - 16384) < 3 && std::abs(answered(-16384, 0, 50)[0] + 8192) < 3);
        const auto slant = answered(6000, -12000, 200);
        CHECK(slant[0] > 6000 && std::abs(slant[1] + 2 * slant[0]) < 3);
    }
    {
        // Focus events still count when gamepad support did not start.
        Input not_started;
        SDL_Event focus{};
        focus.type = SDL_EVENT_WINDOW_FOCUS_LOST;
        not_started.on_event(focus);
        CHECK(!not_started.focused());
        focus.type = SDL_EVENT_WINDOW_FOCUS_GAINED;
        not_started.on_event(focus);
        CHECK(not_started.focused());
    }
    SDL_Quit();

    // The sound output: refused formats, a device missing at the start and
    // found again a second later; SDL's audio left as it was found.
    // (Never the computer's own sound device: the drivers named here go before
    // one named in the environment, which an ordinary hint doesn't.)
    const auto sound_driver = [](const char* name) { CHECK(SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, name, SDL_HINT_OVERRIDE)); };
    sound_driver("not-a-real-driver");
    {
        AudioOut output;
        CHECK(!output.start(0, 2));
        CHECK(!output.start(48000, 4));
        CHECK(!output.start(48000, 2));  // no device to start with
        sound_driver("dummy");
        SDL_Delay(1100);
        float samples[960] = {};
        // (The device is opened on a thread of its own, the frames dropped
        // until it is there: pushed until one push is taken.)
        for (int i = 0; i < 300 && output.pushed() == 0; ++i) {
            output.push(samples, 480);
            if (!output.pushed()) SDL_Delay(10);
        }
        CHECK(output.channels() == 2 && output.pushed() == 480 && output.queued_frames() >= 0);
        // A one-second mixer catch-up retains its newest 60 ms, not the
        // earliest frames that happen to fill the old output queue first.
        const uint64_t pushed = output.pushed(), dropped = output.dropped();
        output.prepare_catch_up(48000);
        const std::vector<float> catch_up(48000 * 2, 0.25f);
        for (uint32_t at = 0; at < 48000; at += 256)
            output.push(catch_up.data() + at * 2, std::min(256u, 48000 - at));
        CHECK(output.pushed() - pushed == 2880);
        CHECK(output.dropped() - dropped >= 45120);
        // (The device plays meanwhile. Where this thread is held up between the
        // pushes it runs dry, and at the third time the cushion grows: the queue
        // is then as long as that, by design.)
        constexpr int kMostQueued = 48 * int(60 + GrownCushion::kMostGrownMs);
        CHECK(output.queued_frames() >= 0 && output.queued_frames() <= kMostQueued);
        output.prepare_catch_up(480);
        output.push(samples, 480);
        CHECK(output.pushed() - pushed == 3360);
        // Once the queue has played out, prime() puts the cushion back
        // (silence, not counted as pushed); a full queue is left alone.
        // (Looked at again where the device played on before the look.)
        int primed = 0;
        for (int tries = 0; tries < 100 && primed < 1800; ++tries) {
            SDL_Delay(tries ? 20 : 200);
            output.prime();
            primed = output.queued_frames();
        }
        CHECK(primed >= 1800 && primed <= kMostQueued);
        output.prime();
        CHECK(output.queued_frames() <= kMostQueued && output.pushed() - pushed == 3360);
    }
    CHECK(!SDL_WasInit(SDL_INIT_AUDIO));
    if (const std::vector<std::string> devices = AudioOut::playback_devices(); !devices.empty()) {
        // The settings' change of device, with nothing to be opened at that
        // moment: the device before plays on, and the chosen one is taken
        // once it can be, not at the next start.
        AudioOut output;
        CHECK(output.start(48000, 2, devices[0]) && output.settled());
        AudioOut::refuse_opens = 1000;
        output.select_device("");
        CHECK(!output.settled() && output.queued_frames() >= 0);
        float samples[960] = {};
        output.push(samples, 480);
        CHECK(output.pushed() == 480);  // still heard
        AudioOut::refuse_opens = 0;
        SDL_Delay(1100);
        for (int i = 0; i < 300 && !output.settled(); ++i) {
            output.push(samples, 48);
            SDL_Delay(10);
        }
        CHECK(output.settled() && output.queued_frames() >= 0);
    }
    CHECK(!SDL_WasInit(SDL_INIT_AUDIO));
    {
        // Two sound devices of one name are both listed, numbered in the
        // system's order; other names are left as they are.
        const std::vector<std::string> listed = AudioOut::numbered_names({"Headset", "Speakers", "Headset", "Headset"});
        CHECK(listed == std::vector<std::string>({"Headset", "Speakers", "Headset (2)", "Headset (3)"}));
        CHECK(AudioOut::numbered_names({}).empty());
    }
    // What the settings menu binds from a controller read through Windows'
    // XInput directly: each button, analog button, trigger and stick
    // direction as its own control, the stick's y positive up; a light
    // touch, a stick barely pushed, nothing.
    {
        CHECK(pressed_controls(PadState{}) == 0);
        PadState pad;
        pad.analog[kPadA] = 255;
        CHECK(pressed_controls(pad) == 1u << kCtlA);
        pad = PadState{};
        pad.analog[kPadRightTrigger] = 255;
        pad.buttons = kPadBack;
        CHECK(pressed_controls(pad) == ((1u << kCtlRightTrigger) | (1u << kCtlBack)));
        pad = PadState{};
        pad.analog[kPadWhite] = 100;  // a light touch
        pad.thumbs[0] = 12000;        // barely pushed
        CHECK(pressed_controls(pad) == 0);
        pad.thumbs[1] = 32767;   // up
        pad.thumbs[2] = -32768;  // left
        pad.thumbs[3] = -30000;  // down
        CHECK(pressed_controls(pad) == ((1u << kCtlLeftStickUp) | (1u << kCtlRightStickLeft) | (1u << kCtlRightStickDown)));
        pad = PadState{};
        pad.buttons = kPadUp | kPadRightThumb;
        pad.analog[kPadBlack] = 255;
        CHECK(pressed_controls(pad) == ((1u << kCtlUp) | (1u << kCtlRightThumb) | (1u << kCtlBlack)));
        // Off Windows, or with no XInput controller: none read directly.
        Input none;
        PadState out;
        out.connected = true;
        CHECK(!none.direct_pad(7, &out) && !none.direct_pad(0, nullptr));
    }

    // SDL opens a new default device with the old one held, for as long as that takes (a Bluetooth headset): the mixer, and
    // the game behind it, mustn't wait for it, nor take the device for stopped. (Here a second stream on the same device
    // whose mix takes 1.8 s: SDL holds the device meanwhile.)
    {
        AudioOut output;
        CHECK(output.start(48000, 2));
        const std::vector<float> silence(480 * 2);
        const auto play_for = [&](Uint64 ms) {  // the longest push
            Uint64 longest = 0;
            for (const Uint64 end = SDL_GetTicks() + ms; SDL_GetTicks() < end; SDL_DelayPrecise(10'000'000)) {
                const Uint64 from = SDL_GetTicks();
                output.push(silence.data(), 480);
                CHECK(output.queued_frames() >= 0);
                longest = std::max(longest, SDL_GetTicks() - from);
            }
            return longest;
        };
        play_for(400);
        static std::atomic<bool> held{false};
        SDL_AudioStream* other = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, nullptr, nullptr, nullptr);
        CHECK(other != nullptr);
        CHECK(SDL_SetAudioPostmixCallback(SDL_GetAudioStreamDevice(other), [](void*, const SDL_AudioSpec*, float*, int) {
            if (!held.exchange(true)) SDL_Delay(1800);
        }, nullptr));
        CHECK(SDL_ResumeAudioStreamDevice(other));
        const Uint64 longest = play_for(2100);
        const int left = output.queued_frames();
        std::printf("a device held for 1.8 s: the longest push %d ms, %d ms queued after it\n", static_cast<int>(longest), left / 48);
        CHECK(held.load() && longest <= 700);
        CHECK(left < 48 * 130);  // (what came meanwhile isn't played late: the cushion is 60 ms, a full queue four of them)
        SDL_DestroyAudioStream(other);
    }
    // A device of a low rate (a headset whose microphone is in use): what it would play mirrored
    // is taken out of the sound, the rest is as it was; any other device gets the samples as they are.
    using qilin::AudioBandLimit;
    {
        for (const int device : {16000, 24000, 32000, 40000, 44100, 48000, 96000, 192000}) {
            const auto level = [&](double hz) {
                AudioBandLimit limit;
                limit.set(48000, unsigned(device));
                CHECK(limit.idle() == (device >= 40000));
                std::vector<float> tone(2 * 24000);
                for (size_t i = 0; i < 24000; ++i) tone[2 * i] = float(0.5 * std::sin(2 * std::numbers::pi * hz * double(i) / 48000));
                std::vector<float> out = tone;
                for (size_t at = 0; at < 24000; at += 480) limit.process(out.data() + 2 * at, 480, 2);
                if (limit.idle()) CHECK(std::memcmp(out.data(), tone.data(), tone.size() * sizeof(float)) == 0);
                double sum = 0;
                for (size_t i = 12000; i < 24000; ++i) sum += double(out[2 * i]) * double(out[2 * i]);
                CHECK(out[2 * 23999 + 1] == 0.0f);
                return std::sqrt(sum / 12000) / (0.5 / std::sqrt(2.0));
            };
            CHECK(std::fabs(level(1000) - 1) < 0.01);
            CHECK(device >= 40000 || (level(device * 0.35) > 0.9 && level(device * 0.65) < 0.025));
        }
        AudioBandLimit limit;
        limit.set(48000, 16000);
        std::vector<int16_t> square(960);
        for (size_t i = 0; i < square.size(); ++i) square[i] = i / 48 % 2 ? int16_t(-32768) : int16_t(32767);
        limit.process(square.data(), square.size(), 1);  // (it swings past the range at each edge: kept within it)
        CHECK(*std::max_element(square.begin(), square.end()) == 32767 && *std::min_element(square.begin(), square.end()) == -32768);
        CHECK(square[460] > 20000 || square[460] < -20000);
    }
    // The same through the output itself, into a file (SDL's disk driver: no device needed).
    {
        const auto heard = [&](double hz, unsigned device_rate) {
            const std::filesystem::path file =
                std::filesystem::temp_directory_path() / ("qilin-sound-test-" + std::to_string(SDL_GetPerformanceCounter()) + ".raw");
            sound_driver("disk");
            SDL_SetHint(SDL_HINT_AUDIO_DISK_OUTPUT_FILE, file.string().c_str());
            AudioBandLimit::pretend_device_rate = device_rate;
            {
                AudioOut output;
                CHECK(output.start(48000, 2));
                std::vector<float> tone(960);
                size_t sent = 0;
                // (400 ms, and on a busy computer until a fifth of a second of it has been played.)
                const auto short_of_it = [&] {
                    std::error_code none;
                    const auto size = std::filesystem::file_size(file, none);
                    return none || size < 48000 / 5 * 2 * sizeof(float);
                };
                for (const Uint64 from = SDL_GetTicks(); SDL_GetTicks() - from < 400 || (short_of_it() && SDL_GetTicks() - from < 10000); SDL_Delay(5))
                    for (; sent < (SDL_GetTicks() - from) * 48 + 480; sent += 480) {
                        for (size_t i = 0; i < 480; ++i)
                            tone[2 * i] = tone[2 * i + 1] = float(0.5 * std::sin(2 * std::numbers::pi * hz * double(sent + i) / 48000));
                        output.push(tone.data(), 480);
                    }
            }
            AudioBandLimit::pretend_device_rate = 0;
            sound_driver("dummy");
            std::vector<float> played;
            {
                std::ifstream in(file, std::ios::binary);
                for (float x; in.read(reinterpret_cast<char*>(&x), sizeof x);) played.push_back(x);
            }
            std::error_code gone;
            std::filesystem::remove(file, gone);
            CHECK(played.size() > 9600);
            double sum = 0;
            for (const float x : played) sum += double(x) * double(x);
            return std::sqrt(sum / double(std::max<size_t>(played.size(), 1)));
        };
        CHECK(heard(12000, 0) > 0.15);      // (0.35, less the silence it starts with)
        CHECK(heard(1000, 16000) > 0.15);
        CHECK(heard(12000, 16000) < 0.02);
    }
    // The frame rate while a phone saves its battery, and the rate its screen is asked for (settings.hpp).
    {
        using S = Settings;
        using R = S::FrameRate;
        CHECK(S::saving_rate(R::Original, 0) == R::Original && S::saving_rate(R::Display, 0) == R::Sixty && S::saving_rate(R::Unlimited, 0) == R::Sixty);
        CHECK(S::picture_rate(R::Sixty, 0, false) == 60 && S::picture_rate(R::Display, 0, true) == 0 && S::picture_rate(R::Original, 0, true) == 120);
        CHECK(S::saving_rate(R::Limit, 40) == R::Limit && S::saving_rate(R::Limit, 90) == R::Sixty && S::picture_rate(R::Limit, 90, false) == 90);
    }
    // A hot phone is spared step by step, each only if the last didn't help, and no longer once it has cooled down.
    {
        Cooling c;
        CHECK(c.step(0, false, false) == 0 && c.step(1000, true, false) == 1 && c.step(6000, true, false) == 1);
        CHECK(c.step(46'000, true, false) == 2 && c.step(60'000, true, false) == 2 && c.step(91'000, true, false) == 3 && c.step(500'000, true, false) == 3);
        CHECK(c.step(501'000, false, false) == 0 && c.step(502'000, true, true) == 3);
    }
    // Each word of a battery running out once, and again after it was charged.
    {
        using W = BatteryWatch::Word;
        BatteryWatch b;
        CHECK(b.look(true, 40) == W::None && b.look(true, -1) == W::None && b.look(true, 15) == W::Low && b.look(true, 14) == W::None);
        CHECK(b.look(true, 5) == W::Last && b.look(true, 4) == W::None && b.look(false, 4) == W::None && b.look(true, 5) == W::Last);
    }
    // The player's mods (mods.hpp): where their files go, who wins, and a start after one that stopped.
    {
        const fs::path data = root / "mods-data", game = root / "mods-game", mine = mods::folder(data);
        const auto put = [](const fs::path& file, const std::string& bytes) {
            fs::create_directories(file.parent_path());
            CHECK(atomic_write(file, bytes));
        };
        std::string dds(128, '\0');
        dds.replace(0, 4, "DDS "), dds.replace(84, 4, "DXT5");
        const auto archive = [](const std::string& name, const std::string& bytes) {
            std::string out;
            const auto number = [&out](uint32_t v) {
                for (int k = 0; k < 4; ++k) out += char(v >> (8 * k));
            };
            number(2), number(1), number(uint32_t(name.size()));
            for (const char ch : name) out += char(ch + 1);
            while (out.size() % 4) out += '\0';
            number(0), number(0), number(uint32_t(bytes.size())), number(uint32_t(out.size() + 4));
            return out + bytes;
        };
        put(game / "Assets" / "Art.fpk", archive("sail.dds", dds));
        put(game / "Assets" / "Shaders" / "sea.ini", "calm");
        put(mine / "one" / "sails" / "Sail.dds", dds), put(mine / "one" / "Sea.ini", "rough"), put(mine / "one" / "setup.exe", "MZ");
        put(mine / "two" / "sail.dds", dds), put(mine / "two" / "flag.dds", "no picture"), put(mine / "two" / "mod.ini", "name = Two\nversion=1.1\n");
        put(mine / "three" / "new.fpk", archive("map.dds", dds));
        mods::Found found = mods::look(data, game);
        CHECK(found.mods.size() == 3 && found.loose.empty());
        auto layer = mods::arrange(found.mods);
        CHECK(layer.size() == 3 && layer.contains("custom\\sail.dds") && layer.contains("assets\\shaders\\sea.ini") && layer.contains("custom\\map.dds"));
        CHECK(layer["custom\\map.dds"].at == 36 && layer["custom\\map.dds"].size == 128);
        const auto& two = *std::ranges::find(found.mods, "two", &mods::Mod::name);
        CHECK(two.title == "Two" && two.version == "1.1" && two.faults.size() == 1 && two.lost.size() == 1 && two.lost[0].to == "one");
        CHECK(found.mods[0].name == "one" && found.mods[0].faults.size() == 1);
        std::swap(found.mods[0], *std::ranges::find(found.mods, "two", &mods::Mod::name));  // (two wins now)
        std::ranges::find(found.mods, "three", &mods::Mod::name)->on = false;
        CHECK(mods::keep(data, found) && !mods::stopped_with_mods(data));
        CHECK(mods::begin(data, game, false).empty() && mods::running() == (std::vector<std::string>{"two", "one"}) && mods::layer().size() == 2);
        CHECK(mods::layer().at("custom\\sail.dds").file.parent_path().filename() == "two");
        put(data / "starting.txt", "");
        CHECK(mods::stopped_with_mods(data) && !mods::begin(data, game, true).empty() && mods::layer().empty() && mods::look(data, game).paused);
        CHECK(!mods::stopped_with_mods(data) && mods::begin(data, game, false).empty() && mods::running().empty());
        found.paused = false;
        CHECK(mods::keep(data, found) && mods::begin(data, game, false).empty() && mods::running().size() == 2);
        mods::end_well();
        CHECK(!mods::stopped_with_mods(data));
        std::string why;
        CHECK(!mods::take_in(data, game / "Assets" / "Shaders" / "none", &why) && !why.empty());
        CHECK(mods::take_in(data, mine / "two" / "sail.dds", &why) == "sail" && mods::take_in(data, mine / "one", &why) == "one (2)");
        CHECK(mods::remove(data, "one") && mods::look(data, game).mods.size() == 4);

        // The names and notes of the player's own, copies, and saves taken away and back (save_shelf.hpp).
        const fs::path saved = saves::game_folder(data);
        put(saved / "Nevis.pirates_savegame", "a");
        CHECK(saves::keep_note(data, "Nevis", "Before the siege", "one\ntwo\\three"));
        saves::made_with(data, "Nevis", {"two"});
        CHECK(saves::copy_save(data, "Nevis") == "Nevis (2)" && saves::notes_of(data)["Nevis (2)"] == (saves::Note{"Before the siege", "one\ntwo\\three", {"two"}}));
        CHECK(saves::bin_save(data, "Nevis") && !fs::exists(saved / "Nevis.pirates_savegame") && !saves::notes_of(data).contains("Nevis"));
        put(saved / "Nevis.pirates_savegame", "b");
        const auto away = saves::binned(data);
        CHECK(away.size() == 1 && away[0].name == "Nevis" && saves::unbin(data, away[0]) == "Nevis (3)");
        CHECK(saves::notes_of(data)["Nevis (3)"].title == "Before the siege" && saves::binned(data).empty());
        CHECK(saves::bin_save(data, "Nevis") && saves::empty_bin(data) && saves::binned(data).empty());
    }
    // The game's texts in other words (text_table.hpp).
    {
        TextTable t;
        t.add("; note\nWelcome, {0}!=Willkommen, {0}!\nYou have {0} gold and {1} men.\t=\t{1} Mann, {0} Gold.\nTortuga = Schildkröteninsel\nempty =\na\\=b = Łódź – „x“\nOne\\nTwo = Zwei\\nEins\n");
        t.add("Tortuga = another");
        CHECK(t.size() == 5 && t.say("Tortuga") == "Schildkr\xF6teninsel" && t.say("empty").empty() && t.say("a=b") == "L\xF3" "dz - \"x\x93");
        CHECK(t.say("Welcome, Tortuga!") == "Willkommen, Schildkr\xF6teninsel!" && t.say("Welcome, !").empty() && t.say("One\nTwo") == "Zwei\nEins");
        CHECK(t.say("You have 12 gold and 7 men.") == "7 Mann, 12 Gold.");
        CHECK(t.say("Welcome, Anne!  Nothing known. You have 1 gold and 2 men.\nTortuga") == "Willkommen, Anne!  Nothing known. 2 Mann, 1 Gold.\nSchildkr\xF6teninsel");
        t.add("You are now {0} years old and in excellent health. = Du bist {0} Jahre alt und bei bester Gesundheit.\n");
        CHECK(t.say("Your crew is fine, and likes you. You are now 18 years\nold and in excellent health. Good.\nTortuga") ==
              "Your crew is fine, and likes you. Du bist 18 Jahre alt\nund bei bester Gesundheit. Good.\nSchildkr\xF6teninsel");
        int sentences = 0;
        (void)TextTable::each_sentence("Visited St. Kitts. Pirates! are there.  Why?", [&](std::string_view) { return ++sentences, std::string(); });
        CHECK(sentences == 3);
        CHECK(TextTable::pattern_of("12,500 gold on 3.5 of 4.") == "{0} gold on {1} of {2}.");
        CHECK(from_game_letters("\xF6\x93") == "ö“" && TextTable::side(TextTable::line_of("a=b\\\nc")) == "a=b\\\nc");
    }
    // The system's voice, unheard (speech.hpp). A computer without one makes nothing.
    if (const size_t word = speech::spoken_bytes("Yes", 0); word) {
        CHECK(speech::spoken_bytes("The brightness is at a <hundred> & ten.", 1) > word);
    } else {
        std::printf("no voice on this computer: not tried\n");
    }
    // When the screen may go off while the game waits (pause_rest.hpp).
    {
        constexpr uint64_t kSecond = 1'000'000'000;
        PauseRest rest;
        CHECK(!rest.may(500 * kSecond, 0, false));
        CHECK(!rest.may(600 * kSecond, 0, true) && !rest.may(659 * kSecond, 0, true) && rest.may(660 * kSecond, 0, true));
        CHECK(!rest.may(661 * kSecond, 661 * kSecond, true) && !rest.may(720 * kSecond, 661 * kSecond, true) && rest.may(721 * kSecond, 661 * kSecond, true));
        CHECK(!rest.may(722 * kSecond, 661 * kSecond, false) && !rest.may(723 * kSecond, 661 * kSecond, true));
    }
    if (failures) return 1;
    std::printf("all platform tests passed\n");
    return 0;
}
