// The mix to the player's sound device (platform::AudioOut). In its own file: what has no device (the tests) links
// without SDL.
#include <string>
#include <utility>

#include "../platform/audio_out.hpp"
#include "miles.hpp"
#include "miles_mixer.hpp"

namespace qilin::host::win {
namespace {
platform::AudioOut* g_out = nullptr;
std::string g_device;

void push(const float* frames, uint32_t count) { g_out->push(frames, count); }
// (raise_mixer_priority's answer is no matter: then it plays as the other threads do.)
constexpr mixer::OutputHooks kHooks = {[] { (void)platform::raise_mixer_priority(); },
                                       [](uint64_t frames) { g_out->prepare_catch_up(frames); },
                                       [] { g_out->prime(); }};
void open() {
    if (!g_out) {
        g_out = new platform::AudioOut;
        g_out->start(mixer::kRate, 2, g_device);
        g_out->prime();
    }
    mixer::set_output_hooks(kHooks);
    mixer::start_output(push);
}
void close() {
    mixer::stop_output();
    mixer::set_output_hooks({});
    delete std::exchange(g_out, nullptr);
}
}  // namespace

void use_sound_device(const char* device) {
    g_device = device ? device : "";
    set_sound_output(open, close);
}
void change_sound_device(const char* device) {
    g_device = device ? device : "";
    // (Not while the mixing thread gives the old one its next frames.)
    mixer::between_blocks([] {
        if (g_out) g_out->select_device(g_device);
    });
}

}  // namespace qilin::host::win
