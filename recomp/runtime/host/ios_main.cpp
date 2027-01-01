// iPadOS and iOS (QILIN_IOS builds only): the system's start of the game. SDL's own main starts UIKit and calls this
// file's (renamed SDL_main) on the main thread; the desktops' is run.cpp's, renamed qilin_run_main, which is called
// with the game's folder from the app's Documents.
//
// Runtime code: no std::format.
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "build.hpp"
#include "gfx/present.hpp"
#include "gfx/test_card.hpp"
#include "host.hpp"
#include "log.hpp"
#include "path.hpp"
#include "platform/file_store.hpp"
#include "platform/ios.hpp"
#include "platform/settings.hpp"
#include "platform/window.hpp"

int qilin_run_main(int argc, char** argv);

namespace {
using namespace qilin;

// There's no command line: the game is the folder in Documents that holds Pirates!.exe, where the Mac app's "Play on
// iPad" copies it and the Files app shows it. None: a message saying what to do, and "Check again". More than one: a
// button for each, and the one chosen is taken from then on. Empty in the self test.
std::string game_folder_in_documents(const std::filesystem::path& data) {
    using platform::ios::say;
    using platform::ios::Text;
    const std::filesystem::path kept = data / "game-folder.txt";
    const auto within = [](const std::filesystem::path& folder) {
        return utf8_path(folder.lexically_relative(platform::ios::documents()));
    };
    for (;;) {
        std::vector<std::filesystem::path> found = platform::ios::disc_folders();
        if (found.size() == 1) return utf8_path(found[0]);
        if (platform::ios::self_test()) {
            log_error("QILIN_IOS_SELFTEST: no game: %zu folders\n", found.size());
            return {};
        }
        if (found.empty()) {
            if (!platform::ios::ask(say(Text::NoGame).c_str(), say(Text::NoGameMore).c_str(), say(Text::CheckAgain).c_str(),
                                    say(Text::Quit).c_str()))
                std::_Exit(0);
            continue;
        }
        std::string before;
        if (platform::read_file(kept, before))
            for (const auto& folder : found)
                if (within(folder) == before) return utf8_path(folder);
        if (found.size() > 6) found.resize(6);  // (as many as an alert shows on a phone)
        std::vector<std::string> names;
        for (const auto& folder : found) names.push_back(within(folder));
        const int chosen = platform::ios::choose(say(Text::Several), say(Text::SeveralMore), names);
        if (chosen < 0 || size_t(chosen) >= found.size()) continue;
        (void)platform::atomic_write(kept, names[size_t(chosen)]);
        return utf8_path(found[size_t(chosen)]);
    }
}

// The self test's look at the guest's address space, which the game makes first thing: 4 GB reserved, pages committed
// low and high, written, read and freed. (Through a volatile pointer, so that the memory is what answers.)
bool self_test_memory() {
    std::string why;
    volatile uint8_t* const base = host::map_guest_ram(&why);
    if (!base) {
        log_error("QILIN_IOS_SELFTEST: guest memory: %s\n", why.c_str());
        return false;
    }
    uint8_t value = 0x5A;
    for (const uint32_t at : {0x00400000u, 0x7FF00000u}) {
        host::commit_guest_pages(at, 0x10000);
        base[at] = ++value;
        base[at + 0xFFFF] = uint8_t(~value);
        if (base[at] != value || base[at + 0xFFFF] != uint8_t(~value)) {
            log_error("QILIN_IOS_SELFTEST: guest memory: the pages at %08X don't keep a write\n", unsigned(at));
            return false;
        }
        host::free_guest_pages(at, 0x10000);
    }
    log_error("QILIN_IOS_SELFTEST: guest memory: 4 GB reserved\n");
    return true;
}

// The second half (CI, in the Simulator): the window, MoltenVK's device and a few pictures presented as the game's are.
int self_test_display() {
    std::string why;
    const std::unique_ptr<platform::Window> window =
        platform::Window::create(std::string(game::kTitle), 640, 480, true, &why);
    if (!window) {
        log_error("QILIN_IOS_SELFTEST: no window: %s\n", why.c_str());
        return 1;
    }
    platform::Window* const w = window.get();
    gfx::Config config;
    config.surface.instance_extensions = w->vulkan_instance_extensions();
    config.surface.loader = w->vulkan_loader();
    config.surface.create = [w](void* instance, std::string* error) { return w->create_surface(instance, error); };
    config.surface.size = [w](uint32_t* width, uint32_t* height) { w->pixel_size(width, height); };
    const std::unique_ptr<gfx::Presenter> presenter = gfx::Presenter::create(config, &why);
    if (!presenter) {
        log_error("QILIN_IOS_SELFTEST: no renderer: %s\n", why.c_str());
        return 1;
    }
    log_error("QILIN_IOS_SELFTEST: drawing with %s\n", presenter->device_name().c_str());
    gfx::TestCard card(*presenter);
    for (int k = 0; k < 60; ++k) {
        w->pump();
        if (w->quit_requested()) {
            log_error("QILIN_IOS_SELFTEST: the window was closed at frame %d\n", k);
            break;
        }
        if (k < 3 || k % 20 == 0) log_error("QILIN_IOS_SELFTEST: frame %d\n", k);
        presenter->present(card.draw(uint64_t(k)));
    }
    log_error("QILIN_IOS_SELFTEST: passed\n");
    std::fflush(nullptr);
    std::_Exit(0);  // what a quit does: no teardown
}

std::string g_program, g_folder;
char* g_args[3];
constexpr size_t kStack = size_t(16) << 20;  // as the desktops' main thread has: lifted code runs on it

}  // namespace

int main(int argc, char** argv) {
    host::announce_build(std::string(game::kTitle).c_str());
    const auto data = platform::default_data_folder();
    platform::ios::start(game::kTitle, data);
    log_out("qilin_run: for iOS and iPadOS; data folder %s\n", utf8_path(data).c_str());
    g_folder = game_folder_in_documents(data);
    platform::ios::watch_headphones();
    if (platform::ios::self_test()) {
        platform::ios::log_endings();
        platform::ios::run_on_big_stack([](void*) { return self_test_memory() ? self_test_display() : 1; }, nullptr,
                                        kStack);
        // (A pass ends the program itself. Returning would leave UIKit's app running.)
        log_error("QILIN_IOS_SELFTEST: ended by a failed check\n");
        std::fflush(nullptr);
        std::_Exit(1);
    }
    g_program = argc > 0 && argv[0] ? argv[0] : "qilin_run";
    g_args[0] = g_program.data(), g_args[1] = g_folder.data(), g_args[2] = nullptr;
    const int code = platform::ios::run_on_big_stack(
        [](void*) {
            try {
                return qilin_run_main(2, g_args);
            } catch (const std::exception& e) {  // nothing may be thrown past the stack's switch
                log_error("qilin_run: %s\n", e.what());
            } catch (...) {
                log_error("qilin_run: an exception nobody caught\n");
            }
            return 70;
        },
        nullptr, kStack);
    std::fflush(nullptr);
    if (code != 0) {
        const std::string text = platform::ios::say(platform::ios::Text::NotStarted, std::to_string(code));
        platform::ios::show_fatal(text.c_str());
    }
    std::_Exit(code);
}
