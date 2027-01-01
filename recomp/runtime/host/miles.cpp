// Miles Sound System (mss32.dll), as the game uses it: one digital driver, samples and streams from WAV and MP3
// files, 3D samples through the "Miles Fast 2D Positional Audio" provider, whose laws of distance, direction and
// doppler these are, measured from the library itself. The sound is mixed in miles_mixer.cpp.
//
// Written natively rather than lifted: the DLL is mostly DirectSound and waveOut drivers, mixers that rewrite
// themselves for the processor, and providers loaded from more DLLs, all of which would need emulating to reach a
// sound that these few pages make at a better quality.
//
// Callbacks come on a guest thread of their own, as the DLL's timer does.
#include "miles.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <iterator>
#include <map>
#include <utility>

#include "miles_mixer.hpp"
#include "miles_names.hpp"
#include "path.hpp"
#include "sched.hpp"
#include "strf.hpp"
#include "win32_files.hpp"
#include "winhost.hpp"

namespace qilin::host::win {
namespace {

// A sample's states, as the library gives them.
constexpr uint32_t kFree = 1, kDone = 2, kPlaying = 4, kStopped = 8;
constexpr uint32_t kNone = 0xFFFFFFFFu;
constexpr float kMiddle = 0.8122523963562355f;  // 0.5^0.3: what each side has of a sound in the middle

struct Vector {
    float x = 0, y = 0, z = 0;
    Vector operator-(const Vector& o) const { return {x - o.x, y - o.y, z - o.z}; }
    Vector operator+(const Vector& o) const { return {x + o.x, y + o.y, z + o.z}; }
    float dot(const Vector& o) const { return x * o.x + y * o.y + z * o.z; }
    float length() const { return std::sqrt(dot(*this)); }
};

enum class Kind { sample, sample_3d, stream };
struct Sample {
    Kind kind = Kind::sample;
    mixer::Voice voice = 0;
    bool used = false;
    bool started = false;  // since its sound was set; only then is it stopped rather than done
    float volume = 1, pan = 0.5f;
    int32_t rate = 11025;
    uint32_t callback = 0;
    std::string music;  // a stream of music: its file
    // 3D
    Vector position, velocity, face{0, 0, 1}, up{0, 1, 0};
    float most = 200, least = 1;
    sounds::About about;
    float sides[2] = {0, 0};  // how loud it is on each
    bool untold = false;      // it began, but hasn't been loud enough yet for its words
};
std::map<uint32_t, Sample> g_samples;  // by handle: an address in guest memory of its own
// Where pieces of music were broken off, by their files, when they are to go on from there.
std::map<std::string, uint32_t> g_music_left;
std::atomic<bool> g_music_goes_on{false}, g_music_even{false};
constexpr uint32_t kHandles = 64;      // of samples, 3D samples and streams together

uint32_t g_driver = 0, g_listener = 0, g_error_at = 0;
Sample g_ear;
float g_doppler = 1, g_rolloff = 1, g_distance = 1;
bool g_provider_open = false;
std::string g_error;
bool g_callbacks = false;
uint32_t g_callback_thread = 0;  // its number: one of before a shutdown ends, even if the library was started again

// A handle the game may look at: a few words of zeros.
uint32_t new_handle(rt::Context& c) {
    const uint32_t at = heap_alloc(64);
    if (!at) stop(c, "no room for a sound's handle");
    std::memset(c.mem + at, 0, 64);
    return at;
}
Sample* find(uint32_t handle) {
    const auto it = g_samples.find(handle);
    return it == g_samples.end() || !it->second.used ? nullptr : &it->second;
}

float loudness(float volume) { return std::pow(std::clamp(volume, 0.0f, 1.0f), 5.0f / 3.0f); }

// How loud a 3D sample is on each side, and how fast it runs by its and the listener's speed.
// Its words, once each time it is played: some begin silent and come near.
void tell(Sample& s) {
    if (s.untold && sounds::heard(s.about, s.sides[0], s.sides[1])) s.untold = false;
}
void place(Sample& s) {
    if (s.kind != Kind::sample_3d) return;
    Vector to = s.position - g_ear.position;
    const float distance = to.length();
    float volume = loudness(s.volume), pan = 0.5f;
    if (distance > s.most) {
        volume = 0;
    } else {
        const float least = std::max(s.least, 1e-4f);
        if (distance > least + 1e-4f) volume *= least / (least + g_rolloff * (distance - least));
        if (distance > 1e-4f) {
            to = {to.x / distance, to.y / distance, to.z / distance};
            const Vector &f = g_ear.face, &u = g_ear.up;
            const Vector right{f.z * u.y - f.y * u.z, f.x * u.z - f.z * u.x, f.y * u.x - f.x * u.y};
            pan = std::acos(std::clamp(right.dot(to), -1.0f, 1.0f)) / 3.14159265f;
            if (f.dot(to) < 0) volume *= 0.75f;
        }
    }
    s.sides[0] = std::min(pan * volume, 1.0f), s.sides[1] = std::min((1 - pan) * volume, 1.0f);
    mixer::set_gains(s.voice, s.sides[0], s.sides[1]);
    tell(s);

    // Speeds are in units a millisecond; sound's own in air is 0.355 of the library's.
    double rate = s.rate;
    const Vector moving = s.velocity - g_ear.velocity;
    if (float speed = moving.length(); speed > 0) {
        const float next = ((s.position + s.velocity) - (g_ear.position + g_ear.velocity)).length();
        if (next < distance) speed = -speed;
        const float against = 0.355f + g_doppler * g_distance * speed;
        rate = against > 0.01f ? rate * 0.355f / against : rate * 35.5f;
    }
    mixer::set_rate(s.voice, rate);
}
void set_gains(Sample& s) {
    if (s.kind == Kind::sample_3d) return place(s);
    const float volume = loudness(s.volume);
    float left = volume * kMiddle, right = left;
    if (const float pan = std::clamp(s.pan, 0.0f, 1.0f); pan != 0.5f) {
        left = std::pow(1.0f - pan, 0.3f) * volume;
        right = std::pow(pan, 0.3f) * volume;
    }
    s.sides[0] = std::min(left, 1.0f), s.sides[1] = std::min(right, 1.0f);
    mixer::set_gains(s.voice, s.sides[0], s.sides[1]);
    tell(s);
}
void set_rate(Sample& s, int32_t rate) {
    s.rate = rate;
    if (s.kind == Kind::sample_3d) place(s);
    else mixer::set_rate(s.voice, rate);
}
void begin(Sample& s) {
    s.volume = 1, s.pan = 0.5f, s.callback = 0;
    s.started = false;
    s.position = s.velocity = {};
    s.face = {0, 0, 1}, s.up = {0, 1, 0};
    s.most = 200, s.least = 1;
    s.about = {}, s.untold = false;
    mixer::set_sound(s.voice, nullptr);
    mixer::set_loops(s.voice, 1);
    set_rate(s, 11025);
    set_gains(s);
}
uint32_t status(const Sample& s) {
    switch (mixer::state(s.voice)) {
    case mixer::State::playing: return kPlaying;
    case mixer::State::stopped: return kStopped;
    case mixer::State::done: break;
    }
    return kDone;
}
// An end by the game's own word calls back at once, on the thread that gave it.
void end(rt::Context& c, uint32_t handle, Sample& s) {
    if (status(s) == kDone) return;
    mixer::end(s.voice);
    mixer::set_loops(s.voice, 1);
    if (s.callback) call_guest(c, s.callback, {handle});
}

// The library's timer: every 10 ms it tells of the sounds that came to their end.
void callback_thread(rt::Context& c) {
    const uint32_t me = arg(c, 0);
    for (;;) {
        sched::sleep(c, 10);
        if (!g_callbacks || me != g_callback_thread) break;
        for (const mixer::Voice voice : mixer::take_ended()) {
            uint32_t handle = 0, callback = 0;
            for (const auto& [h, s] : g_samples)
                if (s.voice == voice && s.used) handle = h, callback = s.callback;
            // (Started again since, by another thread or callback: it hasn't ended.)
            if (callback && mixer::state(voice) == mixer::State::done) call_guest(c, callback, {handle});
        }
    }
    ret(c, 0, 4);
}
void want_callbacks(rt::Context& c) {
    if (g_callbacks) return;
    g_callbacks = true;
    uint32_t id = 0;
    const uint32_t thread =
        sched::create_thread(c, native_callback("Miles' timer thread", callback_thread), ++g_callback_thread, 0x40000,
                             false, &id);
    if (!thread) stop(c, "no room for Miles' timer thread");
    sched::set_priority(thread, 15);
    sched::close_handle(thread);
}

bool fail_with(const std::string& why) {
    g_error = why;
    warn("Miles: %s\n", why.c_str());
    return false;
}

// ------------------------------------------------------------ the library and its driver
void (*g_open_output)() = nullptr;
void (*g_close_output)() = nullptr;

template <uint32_t Result, uint32_t Arguments>
void answer(rt::Context& c) {
    ret(c, Result, 4 * Arguments);
}
void shutdown(rt::Context& c) {
    g_callbacks = false;
    for (auto& [h, s] : g_samples) mixer::remove_voice(s.voice), heap_free(h);
    g_samples.clear();
    ret(c, c.eax, 0);
}
void set_redist_directory(rt::Context& c) { ret(c, arg(c, 0), 4); }
void last_error_text(rt::Context& c) {
    if (!g_error_at) g_error_at = guest_alloc(256);
    put_text(c, g_error_at, std::string_view(g_error).substr(0, 255));
    ret(c, g_error_at, 0);
}
void open_digital_driver(rt::Context& c) {
    if (!g_driver) g_driver = new_handle(c);
    if (g_open_output) g_open_output();
    else mixer::start_output(nullptr);
    ret(c, g_driver, 16);
}
void close_digital_driver(rt::Context& c) {
    if (arg(c, 0) == g_driver && g_driver) {
        if (g_close_output) g_close_output();
        mixer::stop_output();
        heap_free(std::exchange(g_driver, 0));
    }
    ret(c, c.eax, 4);
}
void get_direct_sound_info(rt::Context& c) {
    if (const uint32_t out = arg(c, 1)) st32(c, out, direct_sound_object(c));
    if (const uint32_t out = arg(c, 2)) st32(c, out, 0);
    ret(c, c.eax, 12);
}

// ------------------------------------------------------------ samples
uint32_t allocate(rt::Context& c, Kind kind) {
    uint32_t in_use = 0;
    uint32_t free = 0;
    for (const auto& [h, s] : g_samples) {
        if (s.used) ++in_use;
        else if (s.kind == kind && !free) free = h;
    }
    if (in_use >= kHandles) return 0;
    const uint32_t h = free ? free : new_handle(c);
    if (free) {
        g_samples[h].used = true;
        begin(g_samples[h]);
        return h;
    }
    Sample& s = g_samples[h];
    s.kind = kind;
    s.voice = mixer::add_voice();
    s.used = true;
    begin(s);
    return h;
}
void allocate_sample(rt::Context& c) {
    const uint32_t h = g_driver && arg(c, 0) == g_driver ? allocate(c, Kind::sample) : 0;
    if (!h) g_error = "Out of sample handles.";
    ret(c, h, 4);
}
void allocate_3d_sample(rt::Context& c) {
    const uint32_t h = g_provider_open ? allocate(c, Kind::sample_3d) : 0;
    if (!h) g_error = "Out of sample handles.";
    ret(c, h, 4);
}
void release_sample(rt::Context& c) {
    const uint32_t h = arg(c, 0);
    if (Sample* s = find(h)) {
        end(c, h, *s);
        mixer::set_sound(s->voice, nullptr);
        s->callback = 0;
        s->used = false;
    }
    ret(c, c.eax, 4);
}
void init_sample(rt::Context& c) {
    if (Sample* s = find(arg(c, 0))) begin(*s);
    ret(c, c.eax, 4);
}
void sample_status(rt::Context& c) {
    const Sample* s = find(arg(c, 0));
    ret(c, s ? status(*s) : arg(c, 0) ? kFree : 0, 4);
}
bool set_file(rt::Context& c, Sample& s, uint32_t at, uint32_t size) {
    if (!at) return false;
    // The RIFF header has the size where the game doesn't give it.
    if (!size) size = ld32(c, at) == 0x46464952 ? ld32(c, at + 4) + 8 : 0;
    if (!size) return fail_with("a sound that isn't a WAV file was given without its size");
    if (!guest_readable(at, size)) {  // a file cut short has more in its header than there is
        uint32_t there = 0;
        while (there < size && guest_readable(at + there, 1)) there += 0x1000 - ((at + there) & 0xFFF);
        size = std::min(size, there);
    }
    std::string why;
    auto sound = mixer::read_sound({range(c, at, size), size}, &why);
    if (!sound) return fail_with("the game played " + why);
    // (The library's provider refused anything but uncompressed mono: a player's own sound in stereo was silence.)
    if (s.kind == Kind::sample_3d) sound = mixer::as_mono_pcm(sound);
    mixer::set_sound(s.voice, sound);
    s.about = sounds::about(std::span<const uint8_t>(range(c, at, size), size));
    mixer::set_kind(s.voice, s.about.kind);
    set_rate(s, int32_t(sound->rate));
    return true;
}
// (sample, file name or type, the file in memory, its size, block)
void set_named_sample_file(rt::Context& c) {
    Sample* s = find(arg(c, 0));
    ret(c, s && set_file(c, *s, arg(c, 2), arg(c, 3)), 20);
}
void set_3d_sample_file(rt::Context& c) {
    Sample* s = find(arg(c, 0));
    ret(c, s && set_file(c, *s, arg(c, 1), 0), 8);
}
void start_sample(rt::Context& c) {
    if (Sample* s = find(arg(c, 0))) {
        place(*s);
        const auto left = g_music_goes_on && !s->music.empty() ? g_music_left.find(s->music) : g_music_left.end();
        s->untold = true;
        tell(*s);
        if (left == g_music_left.end()) {
            mixer::start(s->voice);
        } else {
            mixer::end(s->voice);
            mixer::set_position(s->voice, left->second);
            g_music_left.erase(left);
            mixer::resume(s->voice);
        }
    }
    ret(c, c.eax, 4);
}
void stop_sample(rt::Context& c) {
    if (Sample* s = find(arg(c, 0))) mixer::stop(s->voice), s->untold = false;
    ret(c, c.eax, 4);
}
void resume_sample(rt::Context& c) {
    if (Sample* s = find(arg(c, 0))) mixer::resume(s->voice);
    ret(c, c.eax, 4);
}
void end_sample(rt::Context& c) {
    const uint32_t h = arg(c, 0);
    if (Sample* s = find(h)) end(c, h, *s);
    ret(c, c.eax, 4);
}
void register_callback(rt::Context& c) {
    Sample* s = find(arg(c, 0));
    const uint32_t before = s ? s->callback : 0;
    if (s) {
        s->callback = arg(c, 1);
        if (s->callback) want_callbacks(c);
    }
    ret(c, before, 8);
}
// (Without a handle the answer is 0, or -1 where the library gives that.)
template <uint32_t None>
void playback_rate(rt::Context& c) {
    const Sample* s = find(arg(c, 0));
    ret(c, s ? uint32_t(s->rate) : None, 4);
}
void set_playback_rate(rt::Context& c) {
    // One of 0 or less changes nothing.
    if (Sample* s = find(arg(c, 0)); s && int32_t(arg(c, 1)) > 0) set_rate(*s, int32_t(arg(c, 1)));
    ret(c, c.eax, 8);
}
template <uint32_t None>
void loop_count(rt::Context& c) {
    const Sample* s = find(arg(c, 0));
    ret(c, s ? mixer::loops_left(s->voice) : None, 4);
}
void set_loop_count(rt::Context& c) {
    if (Sample* s = find(arg(c, 0))) mixer::set_loops(s->voice, arg(c, 1));
    ret(c, c.eax, 8);
}
void volume_pan(rt::Context& c) {
    const Sample* s = find(arg(c, 0));
    if (const uint32_t out = arg(c, 1)) st32(c, out, std::bit_cast<uint32_t>(s ? s->volume : 0.0f));
    if (const uint32_t out = arg(c, 2)) st32(c, out, std::bit_cast<uint32_t>(s ? s->pan : 0.0f));
    ret(c, c.eax, 12);
}
void set_volume_pan(rt::Context& c) {
    if (Sample* s = find(arg(c, 0))) {
        s->volume = arg_float(c, 1), s->pan = arg_float(c, 2);  // given back as they are
        set_gains(*s);
    }
    ret(c, c.eax, 12);
}
void volume_3d(rt::Context& c) {
    const Sample* s = find(arg(c, 0));
    ret_float(c, s ? s->volume : 0.0f, 4);
}
void set_volume_3d(rt::Context& c) {
    if (Sample* s = find(arg(c, 0))) {
        s->volume = std::clamp(arg_float(c, 1), 0.0f, 1.0f);
        place(*s);
    }
    ret(c, c.eax, 8);
}
// Positions are in bytes of the file's data, as it is there: whole samples of PCM, whole blocks of ADPCM, the nearest.
uint32_t unit(const mixer::Sound& s) { return s.adpcm ? s.block : s.channels * (s.mp3 ? 16 : s.bits) / 8; }
uint32_t bytes_to(const mixer::Sound& s, uint32_t frame) {
    if (s.adpcm) return frame < s.frames ? frame / s.block_frames * s.block : uint32_t(s.bytes.size());
    return frame * unit(s);
}
uint32_t frame_at(const mixer::Sound& s, uint32_t bytes) {
    const uint32_t units = uint32_t((uint64_t(bytes) + unit(s) / 2) / unit(s));
    return s.adpcm ? units * s.block_frames : units;
}
// How many bytes it plays in a second, at the rate it is played at now.
double bytes_in_second(const mixer::Sound& s, int32_t rate) {
    const double own = s.adpcm && s.bytes_per_second ? s.bytes_per_second
                       : s.adpcm                     ? double(s.rate) * s.block / s.block_frames
                                                     : double(s.rate) * unit(s);
    return own * std::max(1, rate) / s.rate;
}
void sample_position(rt::Context& c) {
    const Sample* s = find(arg(c, 0));
    const auto sound = s ? mixer::sound_of(s->voice) : nullptr;
    ret(c, sound ? bytes_to(*sound, mixer::position(s->voice)) : 0, 4);
}
void set_sample_position(rt::Context& c) {
    const Sample* s = find(arg(c, 0));
    if (const auto sound = s ? mixer::sound_of(s->voice) : nullptr)
        mixer::set_position(s->voice, frame_at(*sound, arg(c, 1)));
    ret(c, c.eax, 8);
}
// (sample, total*, current*), in milliseconds at the rate it plays at
void ms_position(rt::Context& c) {
    const Sample* s = find(arg(c, 0));
    const auto sound = s ? mixer::sound_of(s->voice) : nullptr;
    const auto ms = [&](uint32_t frame) {
        if (!sound) return 0u;
        return uint32_t(std::lround(bytes_to(*sound, frame) * 1000.0 / bytes_in_second(*sound, s->rate)));
    };
    if (const uint32_t out = arg(c, 1)) st32(c, out, sound ? ms(sound->frames) : 0);
    if (const uint32_t out = arg(c, 2)) st32(c, out, sound ? ms(mixer::position(s->voice)) : 0);
    ret(c, c.eax, 12);
}
void set_ms_position(rt::Context& c) {
    const Sample* s = find(arg(c, 0));
    if (const auto sound = s ? mixer::sound_of(s->voice) : nullptr) {
        const double bytes = arg(c, 1) * bytes_in_second(*sound, s->rate) / 1000.0;
        mixer::set_position(s->voice, frame_at(*sound, uint32_t(std::min(std::round(bytes), 4e9))));
    }
    ret(c, c.eax, 8);
}

// ------------------------------------------------------------ streams
// The sounds of the streams open now, so that one file opened many times is read once.
// A player's own MP3 or FLAC file in a "custom" folder, in the place of the game's WAV file of that name: the game itself tries the
// name as an MP3 only where there is no WAV at all. 0: there is none. (A WAV from such a folder is the player's word.)
uint32_t own_music(const std::string& wav) {
    const size_t slash = wav.rfind('\\');
    if (slash == std::string::npos || wav.size() < slash + 6 || !same_name(wav.substr(wav.size() - 4), ".wav")) return 0;
    const std::string folder = wav.substr(0, slash), file = wav.substr(slash + 1, wav.size() - slash - 5);
    if (const size_t up = folder.rfind('\\'); up != std::string::npos && same_name(folder.substr(up + 1), "custom")) return 0;
    const std::string games = documents_path() + "\\My Games\\";
    for (const std::string& own : {full_path("custom\\"), games + "Pirates\\Custom\\", games + "Sid Meier's Pirates!\\Custom\\"}) {
        uint32_t error = 0;
        for (const char* const ending : {".mp3", ".flac"})
            if (const uint32_t at = open_guest_file(own + file + ending, true, false, Disposition::open_existing, &error)) return at;
    }
    return 0;
}
std::shared_ptr<const mixer::Sound> read_stream_file(const std::string& name, std::string* why) {
    static std::map<std::string, std::weak_ptr<const mixer::Sound>> open;
    const std::string key = full_path(name);
    if (auto sound = open[key].lock()) return sound;
    open.erase(key);
    uint32_t error = 0;
    const uint32_t own = own_music(key), file = open_guest_file(name, true, false, Disposition::open_existing, &error);
    if (!file && !own) return *why = "there is no such file", nullptr;
    const auto read = [&](uint32_t from) {
        std::vector<uint8_t> bytes(size_t(std::max<int64_t>(open_file_size(from), 0)));
        uint32_t done = 0;
        read_open_file(from, bytes.data(), uint32_t(bytes.size()), &done);
        close_open_file(from);
        bytes.resize(done);
        return mixer::read_sound(bytes, why);
    };
    auto sound = file ? read(file) : nullptr;
    if (own)
        if (auto theirs = read(own)) {
            if (sound) mixer::as_loud_as(theirs, *sound);
            sound = std::move(theirs);
        }
    if (sound) open[key] = sound;
    return sound;
}
void open_stream(rt::Context& c) {
    const std::string name = guest_string(c, arg(c, 1));
    std::string why;
    const auto sound = g_driver && arg(c, 0) == g_driver ? read_stream_file(name, &why) : nullptr;
    if (!sound) {
        // The game tries names of files that needn't be there: only a file it can't play is worth a line.
        if (why == "there is no such file") g_error = why;
        else fail_with(name + " can't be played: " + why);
        return ret(c, 0, 12);
    }
    const uint32_t h = allocate(c, Kind::stream);
    if (!h) return g_error = "Out of sample handles.", ret(c, 0, 12);
    Sample& s = g_samples[h];
    if (sounds::of_a_port(name)) mixer::make_even(sound, g_music_even);
    mixer::set_sound(s.voice, sound);
    s.about = sounds::about(name);
    mixer::set_kind(s.voice, s.about.kind);
    set_rate(s, int32_t(sound->rate));
    if (sound->frames / std::max(1u, sound->rate) >= 8) {  // (shorter: somebody speaks)
        s.music = full_path(name);
        mixer::set_music(s.voice, true);
    }
    ret(c, h, 12);
}
void close_stream(rt::Context& c) {
    const uint32_t h = arg(c, 0);
    if (Sample* s = find(h); s && s->kind == Kind::stream) {
        if (!s->music.empty() && g_music_goes_on)
            if (const auto sound = mixer::sound_of(s->voice); sound && mixer::state(s->voice) != mixer::State::done) {
                const uint32_t at = mixer::position(s->voice), second = sound->rate;
                if (at > 2 * second && at + 5 * second < sound->frames) g_music_left[s->music] = at;
            }
        mixer::remove_voice(s->voice);
        g_samples.erase(h);
        heap_free(h);
    }
    ret(c, c.eax, 4);
}
void pause_stream(rt::Context& c) {
    if (Sample* s = find(arg(c, 0))) {
        if (arg(c, 1)) mixer::stop(s->voice);
        else mixer::resume(s->voice);
    }
    ret(c, c.eax, 8);
}
void service_stream(rt::Context& c) { ret(c, 0, 8); }  // nothing to do: a stream is never short of data

// ------------------------------------------------------------ 3D
// The game keeps whether a provider could be opened one place too far on in its list, so the first one's answer stands
// for the second and the second's is lost; with a single provider its audio settings find none and read through a null
// pointer. The original's folder has files for a dozen. Two are enough: the first is never offered to the player, for
// it has no answer of its own, and plays by the same laws if Config.ini asks for it by name.
constexpr const char* kProviders[] = {"DirectSound3D Software Emulation", "Miles Fast 2D Positional Audio"};
// enumerate(next*, provider*, name*)
void enumerate_providers(rt::Context& c) {
    static uint32_t names[std::size(kProviders)] = {};
    const uint32_t next = arg(c, 0), i = ld32(c, next);
    if (i >= std::size(kProviders)) return ret(c, 0, 12);
    if (!names[i]) names[i] = guest_alloc(64), put_text(c, names[i], kProviders[i]);
    st32(c, next, i + 1);
    st32(c, arg(c, 1), i + 1);
    st32(c, arg(c, 2), names[i]);
    ret(c, 1, 12);
}
void open_provider(rt::Context& c) {
    g_provider_open = arg(c, 0) - 1 < std::size(kProviders);
    ret(c, g_provider_open ? 0 : 1, 4);  // M3D_NOERR
}
void close_provider(rt::Context& c) {
    g_provider_open = false;
    ret(c, c.eax, 4);
}
void open_listener(rt::Context& c) {
    if (!g_listener) g_listener = new_handle(c);
    g_ear = {};
    ret(c, g_listener, 4);
}
void close_listener(rt::Context& c) { ret(c, c.eax, 4); }
// A 3D sample, or the listener.
template <typename Change>
void change_object(rt::Context& c, Change change) {
    const uint32_t h = arg(c, 0);
    if (h && h == g_listener) {
        change(g_ear);
        for (auto& [handle, s] : g_samples)
            if (s.used) place(s);
    } else if (Sample* s = find(h)) {
        change(*s);
        place(*s);
    }
}
Vector vector_at(const rt::Context& c, int i) { return {arg_float(c, i), arg_float(c, i + 1), arg_float(c, i + 2)}; }
void set_position_3d(rt::Context& c) {
    change_object(c, [&](Sample& s) { s.position = vector_at(c, 1); });
    ret(c, c.eax, 16);
}
void set_velocity_3d(rt::Context& c) {
    change_object(c, [&](Sample& s) { s.velocity = vector_at(c, 1); });
    ret(c, c.eax, 16);
}
void set_orientation_3d(rt::Context& c) {
    change_object(c, [&](Sample& s) { s.face = vector_at(c, 1), s.up = vector_at(c, 4); });
    ret(c, c.eax, 28);
}
void set_distances_3d(rt::Context& c) {
    change_object(c, [&](Sample& s) { s.most = arg_float(c, 1), s.least = arg_float(c, 2); });
    ret(c, c.eax, 12);
}
template <float* Factor>
void set_factor(rt::Context& c) {
    *Factor = arg_float(c, 1);
    for (auto& [handle, s] : g_samples)
        if (s.used) place(s);
    ret(c, c.eax, 8);
}

}  // namespace

void set_sound_output(void (*open)(), void (*close)()) {
    g_open_output = open;
    g_close_output = close;
}

void set_music_goes_on(bool on) { g_music_goes_on = on; }
void set_music_even(bool on) { g_music_even = on; }
bool music_plays() {
    return std::ranges::any_of(g_samples, [](const auto& each) { return each.second.used && !each.second.music.empty() && status(each.second) == kPlaying; });
}
void register_miles() {
    static constexpr Import imports[] = {
        {"_AIL_startup@0", answer<1, 0>},
        {"_AIL_shutdown@0", shutdown},
        {"_AIL_set_redist_directory@4", set_redist_directory},
        // The library would take its memory with these; what it needs here is the host's.
        {"_AIL_mem_use_malloc@4", answer<0, 1>},
        {"_AIL_mem_use_free@4", answer<0, 1>},
        {"_AIL_last_error@0", last_error_text},
        {"_AIL_open_digital_driver@16", open_digital_driver},
        {"_AIL_close_digital_driver@4", close_digital_driver},
        {"_AIL_get_DirectSound_info@12", get_direct_sound_info},
        {"_AIL_enumerate_3D_providers@12", enumerate_providers},
        {"_AIL_open_3D_provider@4", open_provider},
        {"_AIL_close_3D_provider@4", close_provider},
        {"_AIL_open_3D_listener@4", open_listener},
        {"_AIL_close_3D_listener@4", close_listener},
        {"_AIL_set_3D_position@16", set_position_3d},
        {"_AIL_set_3D_orientation@28", set_orientation_3d},
        {"_AIL_set_3D_velocity_vector@16", set_velocity_3d},
        {"_AIL_set_3D_sample_distances@12", set_distances_3d},
        // The provider has no cones, and the library then does nothing.
        {"_AIL_set_3D_sample_cone@16", answer<0, 4>},
        {"_AIL_set_3D_distance_factor@8", set_factor<&g_distance>},
        {"_AIL_set_3D_rolloff_factor@8", set_factor<&g_rolloff>},
        {"_AIL_set_3D_doppler_factor@8", set_factor<&g_doppler>},
        {"_AIL_allocate_sample_handle@4", allocate_sample},
        {"_AIL_allocate_3D_sample_handle@4", allocate_3d_sample},
        {"_AIL_release_sample_handle@4", release_sample},
        {"_AIL_release_3D_sample_handle@4", release_sample},
        {"_AIL_init_sample@4", init_sample},
        {"_AIL_sample_status@4", sample_status},
        {"_AIL_3D_sample_status@4", sample_status},
        {"_AIL_set_named_sample_file@20", set_named_sample_file},
        {"_AIL_set_3D_sample_file@8", set_3d_sample_file},
        {"_AIL_start_sample@4", start_sample},
        {"_AIL_start_3D_sample@4", start_sample},
        {"_AIL_start_stream@4", start_sample},
        {"_AIL_stop_sample@4", stop_sample},
        {"_AIL_stop_3D_sample@4", stop_sample},
        {"_AIL_resume_sample@4", resume_sample},
        {"_AIL_resume_3D_sample@4", resume_sample},
        {"_AIL_end_sample@4", end_sample},
        {"_AIL_end_3D_sample@4", end_sample},
        {"_AIL_register_EOS_callback@8", register_callback},
        {"_AIL_register_3D_EOS_callback@8", register_callback},
        {"_AIL_register_stream_callback@8", register_callback},
        {"_AIL_sample_playback_rate@4", playback_rate<0>},
        {"_AIL_3D_sample_playback_rate@4", playback_rate<0>},
        {"_AIL_stream_playback_rate@4", playback_rate<kNone>},
        {"_AIL_set_sample_playback_rate@8", set_playback_rate},
        {"_AIL_set_3D_sample_playback_rate@8", set_playback_rate},
        {"_AIL_set_stream_playback_rate@8", set_playback_rate},
        {"_AIL_sample_loop_count@4", loop_count<kNone>},
        {"_AIL_3D_sample_loop_count@4", loop_count<0>},
        {"_AIL_stream_loop_count@4", loop_count<kNone>},
        {"_AIL_set_sample_loop_count@8", set_loop_count},
        {"_AIL_set_3D_sample_loop_count@8", set_loop_count},
        {"_AIL_set_stream_loop_count@8", set_loop_count},
        {"_AIL_sample_volume_pan@12", volume_pan},
        {"_AIL_stream_volume_pan@12", volume_pan},
        {"_AIL_set_sample_volume_pan@12", set_volume_pan},
        {"_AIL_set_stream_volume_pan@12", set_volume_pan},
        {"_AIL_3D_sample_volume@4", volume_3d},
        {"_AIL_set_3D_sample_volume@8", set_volume_3d},
        {"_AIL_sample_position@4", sample_position},
        {"_AIL_3D_sample_offset@4", sample_position},
        {"_AIL_set_sample_position@8", set_sample_position},
        {"_AIL_set_3D_sample_offset@8", set_sample_position},
        {"_AIL_sample_ms_position@12", ms_position},
        {"_AIL_stream_ms_position@12", ms_position},
        {"_AIL_set_stream_ms_position@8", set_ms_position},
        {"_AIL_open_stream@12", open_stream},
        {"_AIL_close_stream@4", close_stream},
        {"_AIL_pause_stream@8", pause_stream},
        {"_AIL_service_stream@8", service_stream},
    };
    register_imports("mss32.dll", imports);
}

}  // namespace qilin::host::win
