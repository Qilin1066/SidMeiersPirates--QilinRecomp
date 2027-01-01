// The player's data folder around the game (data_folder.hpp).
#include "data_folder.hpp"

#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_messagebox.h>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <future>
#include <system_error>
#include <vector>

#include "build.hpp"
#include "fatal.hpp"
#include "host.hpp"
#include "kept_report.hpp"
#include "log.hpp"
#include "path.hpp"
#include "platform/earlier_saves.hpp"
#include "platform/file_store.hpp"
#include "platform/file_worker.hpp"
#include "platform/mods.hpp"
#include "platform/saves.hpp"
#include "questions.hpp"
#include "start_up.hpp"
#include "stop_advice.hpp"
#include "strf.hpp"
#include "trouble.hpp"

namespace qilin::host {
namespace fs = std::filesystem;
namespace saves = platform::saves;
namespace {

constexpr const char* kLock = "qilin_run.lock";
constexpr const char* kNewReport = "crash-new.txt";
constexpr const char* kReport = "crash-report.txt";
constexpr const char* kAskedOriginal = "original-saves-asked.txt";

std::string date(int64_t time) {
    const std::time_t t = std::time_t(time);
    std::tm when{};
#if defined(_WIN32)
    const bool dated = localtime_s(&when, &t) == 0;
#else
    const bool dated = localtime_r(&t, &when) != nullptr;
#endif
    char text[32];
    return dated && std::strftime(text, sizeof text, "%Y-%m-%d %H:%M", &when) ? text : "(no date)";
}

fs::path documents_folder() {
    const char* const folder = SDL_GetUserFolder(SDL_FOLDER_DOCUMENTS);
    return folder ? native_path(folder) : fs::path();
}

// Where the original game may have saves on this computer.
std::vector<fs::path> original_saves([[maybe_unused]] const fs::path& game, const fs::path& documents) {
    std::vector<fs::path> found;
    if (!documents.empty()) found = saves::original_folders(documents, game);
#if !defined(_WIN32) && !defined(__ANDROID__) && !defined(QILIN_IOS)
    const char* const home = std::getenv("HOME");
    for (const fs::path& folder : saves::wine_documents(home ? native_path(home) : fs::path(), game))
        for (const fs::path& each : saves::original_folders(folder, game))
            if (std::ranges::find(found, each) == found.end()) found.push_back(each);
#endif
    return found;
}

// The saves as they are kept as a backup, then `files` in their place.
bool put_back(const fs::path& data, const std::vector<saves::File>& files, const fs::path& from, std::string* why) {
    std::vector<saves::File> now;
    const fs::path folder = saves::game_folder(data);
    if (!saves::collect(folder, now, why)) return false;
    fs::path made;
    if (!saves::back_up(saves::backup_folder(data), now, saves::kKeepBackups, &made, why, from)) return false;
    if (!made.empty()) log_out("qilin_run: the saves as they were are kept in %s\n", utf8_path(made).c_str());
    return saves::restore(folder, files, why);
}

fs::path& report_folder() {
    static fs::path* const p = new fs::path;  // (a stop can come as the process ends)
    return *p;
}

}  // namespace

void tell_player(const std::string& text, bool box) {
    log_error("qilin_run: %s\n", text.c_str());
    if (box) questions::tell(false, std::string(game::kTitle), text);
}

namespace {
std::future<std::string> g_writable;  // why nothing can be written to the data folder; "": it can
}
// What can be told of the folder once it is this run's: whether it can be written to, and what an earlier one left.
static void look_at_folder(const fs::path& data, const std::string& shown, const std::string& note) {
    if (!note.empty()) log_out("qilin_run: %s\n", note.c_str());
    // (A virus scanner that looks at the new file holds it for 50 to 250 ms: on a thread of its own, while the graphics
    // card's driver is loaded.)
    const auto look = [data, shown]() -> std::string {
        const fs::path probe = data / ".write-test";
        // (Not made durable, as what is kept is: that takes 10 to 150 ms.)
        std::FILE* const f = open_file(probe, "wb");
        const bool taken = f && std::fwrite("qilin", 1, 5, f) == 5;
        std::error_code error;
        if (f && std::fclose(f) == 0 && taken) return fs::remove(probe, error), std::string();
        const auto space = fs::space(data, error);
        const bool full = !error && space.available < 64 * 1024;
        return "Nothing can be saved: the data folder " + shown +
               (full ? " is on a disk with no free space. Free some, or progress in this session is lost."
                     : " can't be written to. Check its permissions, or choose another folder; until then, "
                       "progress is lost when the game closes.");
    };
    try {
        g_writable = std::async(std::launch::async, look);
    } catch (const std::system_error&) {  // (no thread to be had: when it is asked)
        g_writable = std::async(std::launch::deferred, look);
    }
    if (!note.empty()) return;
    if (const size_t stale = platform::remove_stale_temporaries(data) + saves::remove_unfinished(data))
        log_out("qilin_run: removed %zu unfinished file%s an earlier run left in the data folder\n", stale,
                stale == 1 ? "" : "s");
}

Claim claim_data_folder(const fs::path& data, bool box) {
    std::error_code ec;
    const fs::path whole = fs::absolute(data, ec);
    const std::string shown = utf8_path(ec ? data : whole);
    std::string note;
    if (!platform::lock_folder(data, kLock, 0, &note)) {
        // (Started twice, or forgotten behind other windows: the one there is comes to the front.)
        if (box && show_running(data)) {
            log_out("qilin_run: the game is already running with the data folder %s: its window was brought to the front\n", shown.c_str());
            return Claim::Shown;
        }
    } else return look_at_folder(data, shown, note), Claim::Ours;
    // (One just closed is still writing.)
    if (!platform::lock_folder(data, kLock, 3000, &note)) {
        tell_player("The game is already running with the data folder " + shown +
                        ". Close it first: two copies would write over each other's saves and settings.",
                    box);
        return Claim::Taken;
    }
    look_at_folder(data, shown, note);
    return Claim::Ours;
}

void tell_if_unwritable(bool box) {
    if (!g_writable.valid()) return;
    if (const std::string why = g_writable.get(); !why.empty()) tell_player(why, box);
}

std::string little_space(const fs::path& data) {
    constexpr uint64_t kMega = 1024 * 1024;
    std::error_code ec;
    const auto space = fs::space(data, ec);
    if (ec || space.available >= 50 * kMega) return {};
    return "Only " + std::to_string(space.available / kMega) + " MB are free on the disk your saves are on: free some, or saving may fail.";
}

std::string take_in_dropped(const fs::path& data, const fs::path& from) {
    const std::string name = utf8_path(from.filename());
    std::string why;
    auto files = saves::open(from, &why);
    // (No saves in it: a mod, where there is something of one.)
    if (!files || saves::list(*files).empty()) {
        std::string no_mod;
        if (const auto mod = platform::mods::take_in(data, from, &no_mod))
            return "The mod " + *mod + " was added. It is there from the next start: F1, Mods.";
        return "Nothing was taken from " + name + ": " + (no_mod.contains("nothing in it") ? "it holds no saves, and nothing of a mod" : no_mod) + ".";
    }
    if (files && files->size() == 1) why = saves::damage(std::string_view(files->front().bytes).substr(0, 512), files->front().bytes.size());
    if (!files || (files->size() == 1 && !why.empty())) return "No saves were taken from " + name + ": " + why + ".";
    const auto count = saves::import_beside(*std::move(files), data, &why);
    if (!count) return "No saves were taken from " + name + ": " + why + ".";
    if (!*count) return "No saves were taken from " + name + ": the game has them already.";
    return *count == 1 ? "1 save was taken from " + name + ": the game's list has it."
                       : std::to_string(*count) + " saves were taken from " + name + ": the game's list has them.";
}

void look_after_saves(const fs::path& data, bool box) {
    (void)platform::put_earlier_back(data);
    saves::look_after_game_files(data);
    saves::mend(data);
    std::vector<saves::File> files;
    std::string why;
    if (!saves::collect(saves::game_folder(data), files, &why))
        return tell_player("The saves couldn't be copied to save-backups: " + why, box);
    // As they are now, whatever the game does to them meanwhile; written on the files' thread, where a slow drive
    // holds nobody up.
    platform::file_writes().post([folder = saves::backup_folder(data), kept = std::move(files)]() -> std::string {
        std::string problem;
        fs::path made;
        if (!saves::back_up(folder, kept, saves::kKeepBackups, &made, &problem))
            return "The saves couldn't be copied to save-backups: " + problem;
        if (!made.empty())
            log_out("qilin_run: %zu saves kept in %s\n", saves::list(kept).size(), utf8_path(made.filename()).c_str());
        return {};
    });
}

void offer_original_saves(const fs::path& data, const fs::path& game, const fs::path& where) {
    std::error_code ec;
    if (fs::exists(data / kAskedOriginal, ec)) return;
    std::vector<saves::File> own;
    if (!saves::collect(saves::game_folder(data), own, nullptr) || !saves::list(own).empty()) return;
    const auto found = where.empty() ? original_saves(game, documents_folder()) : saves::original_folders(where, game);
    for (const fs::path& from : found) {
        std::vector<saves::File> files;
        if (!saves::collect(from, files, nullptr)) continue;
        const std::string text = strf(
            "The original game has %zu saved game%s on this computer, in\n%s\n\nCopy them for this version? "
            "The original's files stay as they are.",
            saves::list(files).size(), saves::list(files).size() == 1 ? "" : "s", utf8_path(from).c_str());
        const SDL_MessageBoxButtonData buttons[] = {{SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "Not now"},
                                                    {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "Copy them"}};
        const std::string title(game::kTitle);
        const SDL_MessageBoxData box = {
            SDL_MESSAGEBOX_INFORMATION, nullptr, title.c_str(), text.c_str(), 2, buttons, nullptr};
        int pressed = 0;
        if (!questions::ask(box, &pressed)) return;  // (asked again at the next start)
        if (pressed == 1) {
            std::string why;
            const auto count = saves::import_new(from, data, &why);
            if (!count) return tell_player("The saves couldn't be copied: " + why, true);
            log_out("qilin_run: %zu saves copied from the original game's folder\n", *count);
        }
        (void)platform::atomic_write(data / kAskedOriginal,
                                     "The player was asked about the original game's saves. qilin_run --import-saves "
                                     "takes them in at any time.\n");
        return;
    }
}

int run_saves_command(const SavesCommand& command, const fs::path& data, const fs::path& game) {
    using What = SavesCommand::What;
    const auto refuse = [](const std::string& why) {
        log_error("qilin_run: %s\n", why.c_str());
        return 1;
    };
    std::error_code ec;
    const bool writes = command.what == What::Import || command.what == What::Restore;
    if (!fs::is_directory(data, ec)) {
        if (!writes) return refuse("there are no saves: the data folder " + utf8_path(data) + " isn't there");
        fs::create_directories(data, ec);
        if (ec) return refuse("the data folder " + utf8_path(data) + " can't be made: " + ec.message());
    }
    const fs::path folder = saves::backup_folder(data);
    std::string why;
    std::vector<saves::File> files;
    if (!writes && !saves::collect(saves::game_folder(data), files, &why))
        return refuse("the saves can't be read: " + why);
    if (command.what == What::List) {
        const auto show = [](const std::vector<saves::File>& of, const char* indent) {
            for (const saves::Save& s : saves::list(of))
                log_out("%s%s  %s\n", indent, date(s.time).c_str(), s.name.c_str());
        };
        log_out("Saves in %s:\n", utf8_path(data).c_str());
        show(files, "    ");
        if (saves::list(files).empty()) log_out("    none\n");
        const std::vector<saves::Backup> backups = saves::backups(folder);
        log_out("Backups in %s (--restore-saves N puts one back):\n", utf8_path(folder).c_str());
        for (size_t k = 0; k < backups.size(); ++k) {
            const auto held = saves::open(backups[k].file, &why);
            if (held)
                log_out("  %zu: %s\n", k + 1, backups[k].when.c_str());
            else
                log_out("  %zu: %s  - can't be used: %s\n", k + 1, backups[k].when.c_str(), why.c_str());
            if (held) show(*held, "       ");
        }
        if (backups.empty()) log_out("    none\n");
        return 0;
    }
    if (command.what == What::Export) {
        if (saves::list(files).empty()) return refuse("there are no saves in " + utf8_path(data));
        fs::path to = native_path(command.value);
        if (fs::is_directory(to, ec)) to /= "pirates-saves.zip";
        if (fs::exists(to, ec)) return refuse(utf8_path(to) + " is there already: give another name");
        if (!platform::atomic_create(to, saves::pack(files))) return refuse(utf8_path(to) + " can't be written");
        log_out("%zu saves written to %s (--import-saves takes it on another computer)\n", saves::list(files).size(),
                utf8_path(to).c_str());
        return 0;
    }
    if (!platform::lock_folder(data, kLock, 0)) return refuse("the game is running: close it first");
    if (command.what == What::Import && command.value.empty()) {
        const auto found = original_saves(game, documents_folder());
        if (found.empty()) return refuse("the original game has no saves on this computer where it usually keeps them");
        size_t all = 0;
        for (const fs::path& from : found) {
            const auto count = saves::import_new(from, data, &why);
            if (!count) return refuse("the saves in " + utf8_path(from) + " weren't copied: " + why);
            log_out("%zu saves copied from %s (names already taken are left alone)\n", *count, utf8_path(from).c_str());
            all += *count;
        }
        (void)platform::atomic_write(data / kAskedOriginal, "The original game's saves were copied.\n");
        return all || !found.empty() ? 0 : 1;
    }
    fs::path from = native_path(command.value);
    if (command.what == What::Restore) {
        size_t n = 0;
        const std::string& v = command.value;
        if (const auto [end, error] = std::from_chars(v.data(), v.data() + v.size(), n);
            error == std::errc{} && end == v.data() + v.size()) {
            const std::vector<saves::Backup> backups = saves::backups(folder);
            if (!n || n > backups.size()) return refuse(strf("there's no backup %zu: --list-saves shows them", n));
            from = backups[n - 1].file;
        }
    }
    const auto put = saves::open(from, &why);
    if (!put) return refuse(utf8_path(from) + " can't be used: " + why);
    if (!put_back(data, *put, from, &why)) return refuse("the saves are left as they were: " + why);
    platform::cancel_restore(data);  // (one asked for earlier in the menu would undo this one)
    log_out("Put in place from %s:\n", utf8_path(from).c_str());
    for (const saves::Save& s : saves::list(*put)) log_out("    %s\n", s.name.c_str());
    return 0;
}

std::string watch_for_stops(const fs::path& data, bool box) {
    report_folder() = data;
    const auto last = kept_report::take(data / kNewReport, data / kReport);
    kept_report::keep_in(data / kNewReport);
    if (box)
        qilin::g_fatal_hook = [](const char* message) {
            if (qilin::g_leaving.load() >= 0) return;
            const fs::path file = report_folder() / kReport;
            const std::string report =
                (g_stop_details.empty() ? "qilin: " + std::string(message) + "\n" : std::string(g_stop_details)) +
                std::string(trouble_report());
            const bool kept = kept_report::stopped(file, report);
            const std::string advice(stop_advice(message));
            const std::string text = "The game had to stop.\n\n" + advice + (advice.empty() ? "" : "\n\nWhat was reported: ") + std::string(message) +
                                     (kept ? "\n\nThe report is in " + utf8_path(file) + "." : "");
            questions::tell(true, std::string(game::kTitle), text);
        };
    if (!last) return {};
    return "The last run ended in a crash on " + date(*last) + ": the report is " + std::string(kReport) +
           " in the data folder.";
}

}  // namespace qilin::host
