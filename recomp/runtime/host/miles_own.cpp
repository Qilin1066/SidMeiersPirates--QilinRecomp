// Notes, and music at sea (see miles_own.hpp).
#include "miles_own.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <future>
#include <numbers>
#include <random>
#include <string>
#include <vector>

#include "../platform/file_store.hpp"
#include "clock.hpp"
#include "log.hpp"
#include "miles.hpp"
#include "miles_mixer.hpp"
#include "path.hpp"
#include "winhost.hpp"

namespace qilin::host::win::own_sounds {
namespace {

using Source = platform::Settings::SeaMusic;
using Time = clock::Clock::time_point;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

Source g_from = Source::Off;
fs::path g_folder;
std::vector<fs::path> g_pieces;  // in the order they come
size_t g_next = 0;
mixer::Voice g_voice = 0;
bool g_playing = false;
std::future<std::shared_ptr<const mixer::Sound>> g_coming;
Time g_quiet_since{}, g_last_at_sea{};

bool is_music(const fs::path& file) {
    std::string ending = utf8_path(file.extension());
    for (char& ch : ending) ch = char(ch | 32);
    return ending == ".mp3" || ending == ".flac" || ending == ".wav";
}
void list_pieces() {
    g_pieces.clear(), g_next = 0;
    const fs::path from = g_from == Source::Own ? g_folder : host_file(full_path("Assets\\Sounds\\carib\\music"));
    std::error_code ec;
    for (fs::recursive_directory_iterator it(from, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec))
        if (std::error_code none; it->is_regular_file(none) && is_music(it->path())) g_pieces.push_back(it->path());
    std::ranges::sort(g_pieces);
    std::shuffle(g_pieces.begin(), g_pieces.end(), std::minstd_rand(uint32_t(clock::now().time_since_epoch().count() >> 20)));
}
std::shared_ptr<const mixer::Sound> read_piece(const fs::path& file) {
    std::string bytes, why;
    if (!platform::read_file(file, bytes)) return nullptr;
    auto sound = mixer::read_sound({reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()}, &why);
    if (!sound) log_out("qilin_run: %s can't be played: %s\n", utf8_path(file).c_str(), why.c_str());
    else mixer::make_even(sound, true);
    return sound;
}
void end_music() {
    if (std::exchange(g_playing, false)) mixer::fade(g_voice);
    g_quiet_since = {};
}

}  // namespace

void note(float pitch, uint32_t milliseconds, float side, float volume, uint32_t after) {
    static std::array<mixer::Voice, 6> voices{};
    static size_t turn = 0;
    mixer::Voice& voice = voices[turn++ % voices.size()];
    if (!voice) voice = mixer::add_voice();
    auto sound = std::make_shared<mixer::Sound>();
    const uint32_t quiet = after * mixer::kRate / 1000, length = std::max(milliseconds, 20u) * mixer::kRate / 1000;
    sound->rate = mixer::kRate, sound->block = 2, sound->bytes_per_second = 2 * mixer::kRate, sound->frames = quiet + length;
    sound->bytes.resize(2 * size_t(sound->frames));
    for (uint32_t i = 0; i < length; ++i) {
        const double t = double(i) / mixer::kRate, in = std::min(1.0, t / 0.006), out = std::min(1.0, double(length - i) / (0.03 * mixer::kRate));
        const double wave = std::sin(2 * std::numbers::pi * double(pitch) * t) + 0.25 * std::sin(4 * std::numbers::pi * double(pitch) * t);
        const int value = int(std::lround(20000 * wave / 1.25 * in * out * std::exp(-3.0 * t)));
        sound->bytes[2 * size_t(quiet + i)] = uint8_t(value), sound->bytes[2 * size_t(quiet + i) + 1] = uint8_t(value >> 8);
    }
    mixer::set_sound(voice, std::move(sound));
    mixer::set_rate(voice, mixer::kRate);
    mixer::set_loops(voice, 1);
    const float right = std::clamp((side + 1) / 2, 0.0f, 1.0f);
    mixer::set_gains(voice, volume * std::sqrt(1 - right), volume * std::sqrt(right));
    mixer::start(voice);
}

void choose_sea_music(Source from, const fs::path& folder) {
    if (from == g_from && folder == g_folder) return;
    end_music();
    g_from = from, g_folder = folder;
    g_pieces.clear(), g_next = 0;
}

void at_sea(float volume) {
    const Time now = clock::now();
    if (g_from == Source::Off) return;
    g_last_at_sea = now;
    if (music_plays() || volume <= 0) return end_music();
    const float gain = 0.5f * std::pow(std::min(volume, 1.0f), 5.0f / 3.0f);
    if (g_playing) {
        mixer::set_gains(g_voice, gain, gain);
        if (mixer::state(g_voice) == mixer::State::playing) return;
        g_playing = false, g_quiet_since = now;  // (to its end)
    }
    if (g_quiet_since == Time{}) g_quiet_since = now;
    if (!g_coming.valid()) {
        if (now - g_quiet_since < 3s) return;
        if (g_next >= g_pieces.size()) list_pieces();
        if (g_pieces.empty()) return void(g_quiet_since = now);  // (looked for again after a while)
        g_coming = std::async(std::launch::async, read_piece, g_pieces[g_next++]);
    }
    if (now - g_quiet_since < 6s) return;
    if (clock::is_virtual()) g_coming.wait();
    if (g_coming.wait_for(0s) != std::future_status::ready) return;
    const auto sound = g_coming.get();
    if (!sound || !sound->frames) return;
    if (!g_voice) g_voice = mixer::add_voice();
    mixer::set_sound(g_voice, sound);
    mixer::set_music(g_voice, true);
    mixer::set_rate(g_voice, sound->rate);
    mixer::set_loops(g_voice, 1);
    mixer::set_gains(g_voice, gain, gain);
    mixer::start(g_voice);
    g_playing = true;
}
// (A question or a page at sea doesn't end it.)
void not_at_sea(bool at_once) {
    if (g_playing && (at_once || music_plays() || clock::now() - g_last_at_sea > 4s)) end_music();
}

}  // namespace qilin::host::win::own_sounds
