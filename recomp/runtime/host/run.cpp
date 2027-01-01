// qilin_run: loads the game's program and its lifted libraries into guest
// memory and runs the program from its entry point, as Windows would, until
// it ends or reaches something the runtime doesn't provide, which it names.
// Built with the generated code (-DQILIN_GEN_DIR=...).
//
// Runtime code: no std::format.
#if defined(__ANDROID__)
#include <SDL3/SDL_main.h>  // (the app calls main as SDL_main)
#endif

#include <SDL3/SDL_messagebox.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "build.hpp"
#include "clock.hpp"
#include "command_line.hpp"
#include "data_folder.hpp"
#include "fatal.hpp"
#include "game_file.hpp"
#include "game_addresses.hpp"
#include "host.hpp"
#include "load.hpp"
#include "mesh_work.hpp"
#include "miles_mixer.hpp"
#include "path.hpp"
#include "platform/file_store.hpp"
#include "platform/file_worker.hpp"
#include "platform/mods.hpp"
#include "platform/settings.hpp"
#include "questions.hpp"
#include "qilin/host/thread_priority.hpp"
#include "sched.hpp"
#include "shell.hpp"
#include "short_memory.hpp"
#include "start_began.hpp"
#include "start_up.hpp"
#include "threads.hpp"
#include "trouble.hpp"
#include "ui/menu.hpp"
#include "winhost.hpp"

using namespace qilin;

#if defined(QILIN_D3D9)
#include "aspect.hpp"
#include "aloud.hpp"
#include "chronicle.hpp"
#include "comfort.hpp"
#include "game_addresses.hpp"
#include "game_picture.hpp"
#include "game_repairs.hpp"
#include "game_texts.hpp"
#include "original_faults.hpp"
#include "pictures.hpp"
#include "wide_map.hpp"
#endif

namespace qilin::host {
namespace {
// (Neither in virtual time, which counts the work the game does.)
bool turn_piece(rt::Context& c) {
    namespace at = game::at;
    if (!(c.eax & 0xFF) || clock::is_virtual()) return false;
    const uint32_t piece = c.ecx, data = ld32(c, piece + at::kMeshData);
    uint32_t transform[13];
    for (uint32_t k = 0; k < 13; ++k) transform[k] = ld32(c, piece + at::kMeshTransform + 4 * k);
    const uint32_t count = ld16(c, data + at::kDataCount);
    if (!count || !mesh::changes_nothing(transform)) return false;
    if (!mesh::turn_by_nothing(win::range(c, ld32(c, data + at::kDataPoints), count * 12), win::range(c, ld32(c, data + at::kDataNormals), count * 12), count))
        return false;
    st16(c, data + at::kDataFlags, uint16_t(((ld16(c, data + at::kDataFlags) | 3) & 0xFFF) | 0x4000));
    ret(c, piece, 0);
    return true;
}
bool sphere_around(rt::Context& c) {
    const uint32_t count = arg(c, 0);
    float sphere[4];
    if (int32_t(count) <= 0 || count > 0x100000 || clock::is_virtual()) return false;
    if (!mesh::sphere_around(win::range(c, arg(c, 1), count * 12), count, c.fpcw, sphere)) return false;
    std::memcpy(win::range(c, c.ecx, 16), sphere, 16);
    ret(c, c.eax, 8);
    return true;
}
bool instead(rt::Context& c, uint32_t function) {
    switch (function) {
    case game::at::kArchiveRead: return win::read_archive(c);
    case game::at::kTurnPiece: return turn_piece(c);
    case game::at::kSphereAround: return sphere_around(c);
#if defined(QILIN_D3D9)
    case game::at::kMapPicture:
    case game::at::kMapUnderButtons: return wide_map::instead(c, function);
#endif
    default: return false;
    }
}
}  // namespace
}  // namespace qilin::host

// The lifter calls these around the functions game.hpp names (Conventions).
namespace qilin::rt {
#if defined(QILIN_D3D9)
void before_entry(Context& c, uint32_t function) {
    bool text_drawn = false;
    if (function == game::at::kText) host::settle_one(c), host::comfort::text(c), text_drawn = true;
    host::faults::before(c, function);
    host::game_view().before(c, function);
    host::wide_map::before(c, function);
    host::say_game_text(c, function);
    if (text_drawn) host::aloud::drawn(c);
    if (function == game::at::kShowText) host::comfort::said(c);
}
void after_return(Context& c, uint32_t function) {
    host::faults::after(c, function);
    host::game_view().after(c, function);
}
#else
void before_entry(Context&, uint32_t) {}
void after_return(Context&, uint32_t) {}
#endif
bool instead_of(Context& c, uint32_t function) { return host::instead(c, function); }
}  // namespace qilin::rt

#if defined(QILIN_D3D9)
#include "comfort.hpp"
#include "d3d9_game.hpp"
#include "port_desk.hpp"
#include "present.hpp"
#endif

#if defined(QILIN_IOS)
#define main qilin_run_main  // (the system's is ios_main.cpp's)
int qilin_run_main(int argc, char** argv);
#endif

namespace {

constexpr const char* kLastGame = "last-game.txt";  // in the data folder: where the game is that was played last
// --prepare-shaders: the launcher allows 18 seconds. The films are skipped, so that the menu and its scene are drawn.
constexpr int kPrepareSeconds = 12;
constexpr const char* kPrepareScript = "ms:1000:Escape,+1000:Escape,+1000:Escape,+1000:Escape";

struct Options {
    const char* game = nullptr;
    const char* data = nullptr;
    bool headless = false, virtual_time = false;
    int virtual_rate = 0;
    const char* state_log = nullptr;
    int seconds = 0;
    const char* dump = nullptr;
    const char* record = nullptr;
    const char* record_dir = nullptr;
    int dump_every = 1, frames = 0, gpu = -1;
    bool times = false;
    bool hidden = false, unseen = false, mute = false;
    const char* answers = nullptr;
    const char* documents = nullptr;
    std::optional<bool> fullscreen;
    const char* press = nullptr;
    const char* shots = nullptr;
    const char* sound = nullptr;
    bool voices = false;
    host::SavesCommand saves;
};

void usage(std::FILE* to) {
    std::fprintf(to,
                 "usage: qilin_run [options] [--] <game>\n"
                 "  <game>           the game's folder, or its Pirates!.exe\n"
                 "  --data-dir DIR   saves, settings and everything else the game writes\n"
                 "                   (default: qilin/pirates in the system's folder for programs' data)\n"
                 "  --fullscreen, --windowed  in place of the settings' choice\n"
                 "  --mute           no sound\n"
                 "  --list-saves     the saved games and their backups\n"
                 "  --export-saves FILE.zip   all saved games in one file\n"
                 "  --import-saves [FILE]     that file's in place of these; without FILE the original game's,\n"
                 "                   copied beside them\n"
                 "  --restore-saves N         a backup by its number in the list\n"
                 "  --prepare-shaders DIR     the game's start drawn without a window, for the graphics driver's cache\n"
                 "For tests:\n"
                 "  --headless       no window and no sound\n"
                 "  --hidden         a window that is never shown, and no sound\n"
                 "  --unseen         the same, but all else as for a player: the script's input comes as SDL's events, with a\n"
                 "                   controller of its own, and questions are answered by --answers and never shown\n"
                 "  --answers A,B    the buttons pressed in the game's and the program's questions, by their labels\n"
                 "  --documents DIR  looked through for the original game's saves, in place of the player's own\n"
                 "  --press SCRIPT   the player's input: frame:key,... or @FILE (host/input_script.hpp)\n"
                 "  --shots DIR      where the script's pictures go\n"
                 "  --record-sound FILE.wav  the sound as it goes to the device; beside it, in FILE.txt, what made it\n"
                 "  --record-voices  with that, each voice's part by itself, in FILE-N.wav\n"
                 "  --virtual-time   time passes as the game's own work does: the same run every time\n"
                 "  --virtual-rate N with that, N pictures a second where the frame rate setting isn't the original's\n"
                 "  --state-log FILE a line for each of the game's frames with a hash of its memory\n"
                 "  --seconds N      end after N seconds, saying where the game's threads are\n"
                 "  --frames N       end after N frames\n"
                 "  --dump-frames DIR  write the frames shown there, as frame_NNNNNN.png\n"
                 "  --dump-every N   only every Nth of them\n"
                 "  --record FRAMES  the Direct3D calls of these, as 140,400-403,500-9000/500, for tools/d3d9_replay\n"
                 "  --record-dir DIR   where\n"
                 "  --times          say at the end how long the frames took\n"
                 "  --gpu N          the graphics card by its number\n"
                 "  --version, --help\n");
}

// The game looks Direct3D up by name while it runs, and would call the null
// answer. A build without the renderer says so instead.
void no_direct3d(rt::Context& c) { host::win::stop(c, "the game called d3d9 Direct3DCreate9, which the runtime doesn't have"); }

// For a crash's report (host::g_lifted_function_at): the lifted function
// starting nearest at or before a host code address. Past 256 KB it's some
// other code, linked after the game's.
uint32_t lifted_function_at(uintptr_t pc, uintptr_t* offset) {
    uintptr_t best = 0;
    uint32_t function = 0;
    for (size_t k = 0; k < gen::kFunctionCount; ++k)
        if (const auto at = reinterpret_cast<uintptr_t>(gen::kFunctions[k].fn); at <= pc && at > best)
            best = at, function = gen::kFunctions[k].addr;
    *offset = pc - best;
    return best && pc - best < 0x40000 ? function : 0;
}
// The lifted function a guest code address is in (host::g_guest_function_at):
// the table is sorted by address. Past 64 KB it's something else.
uint32_t guest_function_at(uint32_t address) {
    const gen::Entry* const end = gen::kFunctions + gen::kFunctionCount;
    const gen::Entry* const next =
        std::upper_bound(gen::kFunctions, end, address, [](uint32_t a, const gen::Entry& e) { return a < e.addr; });
    if (next == gen::kFunctions) return 0;
    const uint32_t start = next[-1].addr;
    return address - start < 0x10000 ? start : 0;
}

bool g_sound_recorded = false;
void finish_sound() {
    if (!std::exchange(g_sound_recorded, false)) return;
    const auto s = host::win::mixer::finish_record();
    const double length = double(s.frames) / host::win::mixer::kRate;
    std::printf("qilin_run: %.1f seconds of sound, mixed in %.3f; the loudest sample %.3f, %llu over full scale\n",
                length, s.seconds, double(s.peak), static_cast<unsigned long long>(s.clipped));
}

bool g_asks = false;  // somebody is there to answer
// A save the disk has no room for is lost with the program: as long as the player wants to, it is tried again.
void ask_for_room() {
    for (;;) {
        (void)platform::file_writes().wait(std::chrono::seconds(10));
        const std::string save = host::win::save_without_room();
        if (save.empty() || !g_asks) return;
        const std::string title(game::kTitle),
            text = "There is still no room for the save " + save + ". Make room on the disk and try again: without it this save is lost.";
        const SDL_MessageBoxButtonData buttons[] = {{SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "Give it up"},
                                                    {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "Try again"}};
        const SDL_MessageBoxData box = {SDL_MESSAGEBOX_WARNING, nullptr, title.c_str(), text.c_str(), 2, buttons, nullptr};
        int pressed = 0;
        if (!host::questions::ask(box, &pressed) || pressed != 1) return;
    }
}

[[noreturn]] void leave(uint32_t code) {
    ask_for_room();
    host::begin_leaving(int(code), true);
    host::stop_shell();
#if defined(QILIN_D3D9)
    host::leaving_at("the career's record and the films");
    host::chronicle::finish();
    host::finish_pictures();
#endif
    host::leaving_at("the sound");
    finish_sound();
    host::leaving_at("the settings' files");
    platform::file_writes().wait();
    host::leaving_at("the window");
    host::quit_done();
#if defined(QILIN_D3D9)
    host::leaving_at("the renderer's programs and the screenshots");
    host::win::finish_d3d9();
#endif
    std::printf("qilin_run: the game ended with %u after %llu frames\n", unsigned(code), static_cast<unsigned long long>(host::frames_shown()));
    host::leaving_at("open files");
    std::fflush(nullptr);
    platform::mods::end_well();
    host::leaving_at("the process's end");
    host::end_at_once(int(code));
}

int start(const Options& o) {
    const bool window = !o.headless, seen = window && (!o.hidden || o.unseen);  // seen: there is a player to ask
    if (o.unseen || o.answers) host::questions::answer_with(o.answers ? o.answers : "");
    const std::filesystem::path data = o.data ? native_path(o.data) : platform::default_data_folder();
    if (o.saves.what != host::SavesCommand::What::None)
        return host::run_saves_command(o.saves, data, o.game ? native_path(o.game) : std::filesystem::path());
    if (seen) ui::choose_language(platform::menu_language_of(data));  // (for what is said before there is a menu)
    const auto program = find_executable(native_path(o.game));
    if (!program) {
        host::tell_player("The game's files weren't found. Were they moved, or is their drive not connected? What was reported: " + program.error(), seen);
        return 2;
    }
    if (!gen::kBuildName[0]) std::fprintf(stderr, "qilin_run: the game was lifted with --any-build: nothing about it is known to be right\n");

    std::error_code ec;
    std::filesystem::create_directories(data, ec);
    if (ec) {
        host::tell_player("The data folder " + utf8_path(data) + " can't be made: " + ec.message(), seen);
        return 2;
    }
    if (const host::Claim claimed = host::claim_data_folder(data, seen); claimed != host::Claim::Ours) return claimed == host::Claim::Shown ? 0 : 3;
    if (seen) {
        const std::string now = utf8_path(std::filesystem::absolute(*program, ec));
        std::string before;
        if (!ec && (!platform::read_file(data / kLastGame, before) || before != now)) (void)platform::atomic_write(data / kLastGame, now);
    }
    host::ShellOptions shell;
    shell.banner = host::watch_for_stops(data, seen);
    if (shell.banner.empty() && seen) shell.banner = host::little_space(data);
    const bool stopped = platform::mods::stopped_with_mods(data);
    if (window) host::begin_start(data);
#if defined(QILIN_D3D9)
    gfx::load_driver_ahead();  // while the rest of this and the window are made
#endif
    host::log_computer();
    host::look_after_saves(data, seen);
    if (seen) host::offer_original_saves(data, program->parent_path(), native_path(o.documents ? o.documents : ""));
    host::catch_quit_requests(window);

    if (const std::string word = platform::mods::begin(data, program->parent_path(), stopped); !word.empty() && seen) shell.banner = word;
    start_step("the data folder");

    std::string error;
    rt::Context c{};
    c.mem = host::map_guest_ram(&error);
    c.mem_size = uint64_t(1) << 32;
    if (!c.mem) {
        host::tell_player("There is no memory for the game. Close other programs, and start it again. What was reported: " + error, seen);
        return 3;
    }
    host::vm().init(c.mem, host::kUserLo, host::kUserHi, true);
    host::set_current(&c);

    host::win::Config config;
    config.game = program->parent_path();
    config.user = data;
    config.program = std::string(game::kExecutable);
    host::win::register_all(config);
#if defined(QILIN_D3D9)
    host::load_game_texts();
#endif
    start_step("the game's memory");
    shell.data = data;
    shell.window = window, shell.hidden = o.hidden, shell.unseen = o.unseen;
    shell.sound = seen && !o.mute;
    shell.fullscreen = o.fullscreen;
    shell.gpu = o.gpu;
    if (o.press) shell.script = o.press;
    if (o.shots) shell.shots = native_path(o.shots);
    if (!host::start_shell(shell, &error)) {
        host::tell_player(error, seen);
        return 3;
    }
    start_step("the window");
    if (seen) host::ask_for_game_mode();
    if (o.sound) {
        if (!host::win::mixer::record(native_path(o.sound), o.voices, &error)) {
            std::fprintf(stderr, "qilin_run: %s\n", error.c_str());
            return 2;
        }
        g_sound_recorded = true;
    }
    if (seen) host::watch_session_end(std::chrono::milliseconds(4800), data);
    g_asks = seen;
#if defined(QILIN_D3D9)
    auto& video = host::win::d3d9_options();
    video.configure = host::configure_presenter;
    video.made = [](gfx::Presenter& presenter) {
        host::tell_if_unwritable(g_asks);
        host::presenter_made(presenter);
    };
    video.present = host::show_frame;
    video.present_between = host::show_between;
    video.step_over = host::step_over;
    video.lost = host::presenter_lost;
    video.waiting = host::wait_for_card;
    video.cursor = host::show_direct3d_cursor;
    const host::win::Size desktop = host::desktop_size();
    video.desktop_width = desktop.width, video.desktop_height = desktop.height;
    video.cache_dir = config.user;
    video.max_frames = uint32_t(o.frames);
    video.dump_every = uint32_t(o.dump_every);
    video.times = o.times;
    if (o.state_log) video.state_log = native_path(o.state_log);
    if (o.dump) {
        video.dump_dir = native_path(o.dump);
        std::filesystem::create_directories(video.dump_dir, ec);
        if (ec) {
            std::fprintf(stderr, "qilin_run: the folder %s can't be made: %s\n", o.dump, ec.message().c_str());
            return 2;
        }
    }
    if (o.record || o.record_dir) {
        if (!o.record || !o.record_dir || !host::win::record_d3d9(o.record, native_path(o.record_dir))) return usage(stderr), 2;
    }
    host::win::register_d3d9();
    host::game_picture().set_data_dir(config.user);
    host::game_picture().connect(host::game_hooks());
    host::comfort::set_data_dir(config.user);
    host::connect_pictures(host::game_hooks());
    host::chronicle::set_data_dir(config.user);
    host::game_hooks().moment = host::chronicle::take_moment;
    host::game_hooks().career = host::chronicle::now;
    host::game_hooks().pictures = [films = host::game_hooks().pictures](const platform::Settings::Pictures& s) { films(s), host::chronicle::choose(s); };
    host::game_hooks().play = host::comfort::choose;
    host::game_hooks().hurry = host::comfort::hurry;
    host::game_hooks().status = host::comfort::status;
    host::game_hooks().hint = host::comfort::hint;
    host::game_hooks().beat = host::aloud::beat;
    host::game_hooks().compass = host::aloud::compass;
    host::game_hooks().pointer = host::aloud::pointer;
    host::game_hooks().read_again = host::aloud::again;
    host::game_hooks().where = host::aloud::where;
    host::game_hooks().crew = host::comfort::crew;
    host::game_hooks().unsaved = host::comfort::unsaved;
    host::game_hooks().save_now = host::comfort::save_now;
    host::game_hooks().saves_soon = host::comfort::saves_soon;
    host::game_hooks().sea_log = host::comfort::sea_log;
    host::game_hooks().talk_log = host::comfort::talk_log;
    host::game_hooks().book = host::comfort::captains_book;
    host::game_hooks().land = host::comfort::land;
    host::game_hooks().course = host::comfort::set_course;
    host::game_hooks().remind = host::comfort::remind;
    host::game_hooks().reminders = host::comfort::reminders;
    host::game_hooks().forget = host::comfort::forget;
    host::game_hooks().trade_hint = host::comfort::trade_hint;
    host::game_hooks().trade_all = host::comfort::trade_all;
    host::game_hooks().port = host::desk::now;
    host::game_hooks().trade = host::desk::trade;
    host::game_hooks().untrade = host::desk::untrade;
    host::game_hooks().provision = host::desk::provision;
    host::game_hooks().order = host::desk::order;
    host::game_hooks().can_show = host::desk::can_show;
    host::game_hooks().show_port = host::desk::show;
    host::game_hooks().shown_port = host::desk::shown_port;
    host::game_hooks().reload_texts = host::load_game_texts;
    host::game_hooks().list_texts = host::list_game_texts;
    host::game_hooks().access = host::aloud::choose;
    host::comfort::choose(host::shell_settings().play);
#endif
    if (!host::import_address("d3d9.dll", "Direct3DCreate9")) host::register_import("d3d9.dll", "Direct3DCreate9", no_direct3d);
    host::win::at_process_exit(leave);
    host::at_stop([](const char*) { host::win::finish(); });

    // The modules first, at their own bases; the first thread's stack and
    // block go where there is room.
    if (!host::load_modules(c, {gen::kModules, gen::kModuleCount}, *program, &error)) {
        std::fprintf(stderr, "qilin_run: %s\n", error.c_str());
        return 4;
    }
    start_step("the modules");
    host::sched::init_thread_block(c, 0x200000, 0);
    host::sched::init_main(c);
    if (!host::start_libraries(c, &error)) {
        std::fprintf(stderr, "qilin_run: %s\n", error.c_str());
        return 3;
    }
    if (o.seconds)
        std::thread([seconds = o.seconds] {
            std::this_thread::sleep_for(std::chrono::seconds(seconds));
            static char text[16384];
            const size_t n = host::sched::describe_threads(text, sizeof text);
            std::printf("qilin_run: %d seconds are over, after %llu frames. The game's threads:\n%.*s", seconds,
                        static_cast<unsigned long long>(host::frames_shown()), int(n), text);
#if defined(QILIN_D3D9)
            // The game's own thread ends the run, at its next call of Direct3D. One that makes none isn't waited for.
            host::win::d3d9_options().over = true;
            std::this_thread::sleep_for(std::chrono::seconds(3));
            if (qilin::g_leaving.load() >= 0) std::this_thread::sleep_for(std::chrono::minutes(10));
            (void)gfx::finish_png_writes(std::chrono::seconds(10));
#endif
            (void)platform::file_writes().wait(std::chrono::seconds(10));
            finish_sound();
            std::fflush(nullptr);
            std::_Exit(0);
        }).detach();
    start_step("the libraries");
    const host::Module& game = host::modules().front();
    std::printf("qilin_run: %s starts at %08X\n", game.name.c_str(), unsigned(game.entry));
    const uint32_t code = host::call_guest(c, game.entry, {});
    host::win::end_process(code);  // (the entry of a program that returns ends its process with the value)
}

}  // namespace

int main(int argc, char** argv) try {
    start_began();
    for (int k = 1; k < argc; ++k)
        if (std::string_view(argv[k]) == "--version") {
            std::printf("%s\n", QILIN_VERSION);
            return 0;
        }
    host::announce_build(std::string(game::kTitle).c_str());
    host::report_crashes();
    host::watch_memory();
    host::g_lifted_function_at = lifted_function_at;
    host::g_guest_function_at = guest_function_at;
    const CommandLine line(argc, argv);
    Options o;
    bool options = true;
    for (int k = 1; k < line.count(); ++k) {
        const std::string_view word = line.values()[k];
        const auto value = [&]() -> const char* { return k + 1 < line.count() ? line.values()[++k] : nullptr; };
        if (options && word == "--") {
            options = false;
        } else if (options && word == "--help") {
            usage(stdout);
            return 0;
        } else if (options && word == "--headless") {
            o.headless = true;
        } else if (options && word == "--hidden") {
            o.hidden = true;
        } else if (options && word == "--unseen") {
            o.hidden = o.unseen = true;
        } else if (options && (word == "--answers" || word == "--documents")) {
            const char*& to = word == "--answers" ? o.answers : o.documents;
            to = value();
            if (!to) return usage(stderr), 2;
        } else if (options && word == "--mute") {
            o.mute = true;
        } else if (options && (word == "--fullscreen" || word == "--windowed")) {
            o.fullscreen = word == "--fullscreen";
        } else if (options && (word == "--press" || word == "--shots")) {
            const char*& to = word == "--press" ? o.press : o.shots;
            to = value();
            if (!to) return usage(stderr), 2;
        } else if (options && word == "--record-sound") {
            o.sound = value();
            if (!o.sound) return usage(stderr), 2;
        } else if (options && word == "--record-voices") {
            o.voices = true;
        } else if (options && word == "--list-saves") {
            o.saves.what = host::SavesCommand::What::List;
        } else if (options && word == "--import-saves") {
            o.saves.what = host::SavesCommand::What::Import;
            if (k + 1 < line.count() && !std::string_view(line.values()[k + 1]).starts_with("--")) o.saves.value = value();
        } else if (options && (word == "--export-saves" || word == "--restore-saves")) {
            o.saves.what = word == "--export-saves" ? host::SavesCommand::What::Export : host::SavesCommand::What::Restore;
            const char* const v = value();
            if (!v) return usage(stderr), 2;
            o.saves.value = v;
        } else if (options && word == "--prepare-shaders") {
            o.data = value();
            if (!o.data) return usage(stderr), 2;
            o.headless = true;
            o.seconds = kPrepareSeconds;
            o.press = kPrepareScript;
        } else if (options && word == "--virtual-time") {
            o.virtual_time = true;
        } else if (options && word == "--state-log") {
            o.state_log = value();
            if (!o.state_log) return usage(stderr), 2;
        } else if (options && word == "--data-dir") {
            o.data = value();
            if (!o.data) return usage(stderr), 2;
        } else if (options && word == "--seconds") {
            const char* n = value();
            o.seconds = n ? std::atoi(n) : 0;
            if (o.seconds <= 0) return usage(stderr), 2;
        } else if (options && word == "--times") {
            o.times = true;
        } else if (options && (word == "--record" || word == "--record-dir")) {
            const char*& to = word == "--record" ? o.record : o.record_dir;
            to = value();
            if (!to) return usage(stderr), 2;
        } else if (options && word == "--dump-frames") {
            o.dump = value();
            if (!o.dump) return usage(stderr), 2;
        } else if (options && (word == "--frames" || word == "--dump-every" || word == "--gpu" || word == "--virtual-rate")) {
            int& number = word == "--frames" ? o.frames : word == "--gpu" ? o.gpu : word == "--virtual-rate" ? o.virtual_rate : o.dump_every;
            const char* n = value();
            number = n ? std::atoi(n) : -1;
            if (number < (word == "--gpu" ? 0 : 1)) return usage(stderr), 2;
        } else if (options && word.starts_with("--")) {
            std::fprintf(stderr, "qilin_run: no option %s\n", line.values()[k]);
            usage(stderr);
            return 2;
        } else if (o.game) {
            std::fprintf(stderr, "qilin_run: one game, not two\n");
            return 2;
        } else {
            o.game = line.values()[k];
        }
    }
    if (!o.game && o.saves.what == host::SavesCommand::What::None) {
        // Started by itself (pinned to the taskbar or the Dock as it ran, a shortcut of its own): the last game played.
        static std::string last;
        const auto data = o.data ? native_path(o.data) : platform::default_data_folder();
        std::error_code ec;
        if (!platform::read_file(data / kLastGame, last) || !std::filesystem::exists(native_path(last), ec)) return usage(stderr), 2;
        o.game = last.c_str();
    }
    if (o.virtual_time || o.virtual_rate) host::clock::use_virtual(uint32_t(o.virtual_rate));
    host::raise_through_desktop();  // (Linux: few players have the right to it themselves)
    host::sched::run_above_background();
    host::keep_timer_resolution();
    return start(o);
} catch (const std::exception& e) {
    std::fprintf(stderr, "qilin_run: %s\n", e.what());
    return 2;
}
