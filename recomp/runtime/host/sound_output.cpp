// The mix to the player's sound device (platform::AudioOut). In its own file: what has no device (the tests) links
// without SDL.
#include <string>
#include <system_error>
#include <thread>
#include <utility>

#include "../platform/audio_out.hpp"
#include "miles.hpp"
#include "miles_mixer.hpp"

namespace qilin::host::win {
namespace {
platform::AudioOut* g_out = nullptr;
std::string g_device;
// The device opening while the game loads: a headset or a driver waking up takes up to half a second, and the start waited
// for it. (Never destroyed: the process may end meanwhile.)
std::thread& opening() {
    static auto& thread = *new std::thread;
    return thread;
}
void opened() {
    if (opening().joinable()) opening().join();
}

void push(const float* frames, uint32_t count) { g_out->push(frames, count); }
// (raise_mixer_priority's answer is no matter: then it plays as the other threads do.)
constexpr mixer::OutputHooks kHooks = {[] { (void)platform::raise_mixer_priority(); },
                                       [](uint64_t frames) { g_out->prepare_catch_up(frames); },
                                       [] { g_out->prime(); }};
void open() {
    opened();
    if (!g_out) {
        g_out = new platform::AudioOut;
        g_out->start(mixer::kRate, 2, g_device);
        g_out->prime();
    }
    mixer::set_output_hooks(kHooks);
    mixer::start_output(push);
}
void close() {
    opened();
    mixer::stop_output();
    mixer::set_output_hooks({});
    delete std::exchange(g_out, nullptr);
}
}  // namespace

void use_sound_device(const char* device) {
    g_device = device ? device : "";
    set_sound_output(open, close);
    try {
        opening() = std::thread([chosen = g_device] {
            auto* const out = new platform::AudioOut;
            out->start(mixer::kRate, 2, chosen);
            g_out = out;
        });
    } catch (const std::system_error&) {  // (no thread to be had: opened when the game asks)
    }
    set_sound_delay([] {
        static uint32_t ms;
        ms = 0;
        mixer::between_blocks([] { ms = g_out ? g_out->heard_after() : 0; });
        return ms;
    });
}
void change_sound_device(const char* device) {
    g_device = device ? device : "";
    opened();
    // (Aside: a headset takes half a second, and the menu stood still for it. Not while the mixing thread gives the old
    // one its next frames.)
    const auto change = [chosen = g_device] {
        static std::string to;
        to = chosen;
        mixer::between_blocks([] {
            if (g_out) g_out->select_device(to);
        });
        mixer::try_out();
    };
    try {
        opening() = std::thread(change);
    } catch (const std::system_error&) {
        change();
    }
}

}  // namespace qilin::host::win
