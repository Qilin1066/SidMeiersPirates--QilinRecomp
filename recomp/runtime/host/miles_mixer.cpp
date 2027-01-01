#include "miles_mixer.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include "../audio/headphones.hpp"
#include "../audio/limiter.hpp"
#include "../audio/flac.hpp"
#include "../audio/mp3.hpp"
#include "../audio/night_mode.hpp"
#include "../audio/tone.hpp"
#include "../audio/sinc.hpp"
#include "clock.hpp"
#include "miles_record.hpp"
#include "strf.hpp"

namespace qilin::host::win::mixer {
namespace {

constexpr uint32_t kBlock = 256;  // frames mixed at a time
constexpr uint32_t kLetGo = 128, kRise = 48;  // those a sound fades out over at its end, or comes in over
constexpr int kStepTable[89] = {
    7,    8,    9,    10,   11,   12,   13,   14,   16,   17,   19,   21,   23,   25,    28,    31,    34,    37,
    41,   45,   50,   55,   60,   66,   73,   80,   88,   97,   107,  118,  130,  143,   157,   173,   190,   209,
    230,  253,  279,  307,  337,  371,  408,  449,  494,  544,  598,  658,  724,  796,   876,   963,   1060,  1166,
    1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428,  4871,  5358,  5894,  6484,
    7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
constexpr int kIndexTable[8] = {-1, -1, -1, -1, 2, 4, 6, 8};

// One IMA ADPCM block (Microsoft's layout: a header of 4 bytes a channel, then 4 bytes, 8 samples, a channel by turns)
// as left and right by turns.
void decode_block(const uint8_t* block, uint32_t bytes, uint32_t channels, uint32_t frames, int16_t* out) {
    int value[2] = {}, index[2] = {};
    for (uint32_t ch = 0; ch < channels; ++ch) {
        value[ch] = int16_t(block[4 * ch] | block[4 * ch + 1] << 8);
        index[ch] = std::min<int>(block[4 * ch + 2], 88);
        out[ch] = int16_t(value[ch]);
    }
    if (channels == 1) out[1] = out[0];
    const uint8_t* const data = block + 4 * channels;
    const uint32_t room = bytes - 4 * channels;
    for (uint32_t i = 0; i + 1 < frames; ++i) {
        const uint32_t word = i / 8, nibble = i % 8;
        for (uint32_t ch = 0; ch < channels; ++ch) {
            const uint32_t at = (word * channels + ch) * 4 + nibble / 2;
            const int code = at < room ? (data[at] >> (nibble % 2 ? 4 : 0) & 15) : 0;
            const int step = kStepTable[index[ch]];
            int change = step >> 3;
            if (code & 1) change += step >> 2;
            if (code & 2) change += step >> 1;
            if (code & 4) change += step;
            value[ch] = std::clamp(value[ch] + (code & 8 ? -change : change), -32768, 32767);
            index[ch] = std::clamp(index[ch] + kIndexTable[code & 7], 0, 88);
            out[2 * (i + 1) + ch] = int16_t(value[ch]);
        }
        if (channels == 1) out[2 * (i + 1) + 1] = out[2 * (i + 1)];
    }
}

void pcm_frame(const uint8_t* data, uint32_t channels, uint32_t bits, uint32_t frame, int16_t* out) {
    const auto sample = [&](uint32_t at) {
        if (bits == 8) return int16_t((int(data[at]) - 128) * 256);
        return int16_t(data[2 * at] | data[2 * at + 1] << 8);
    };
    out[0] = sample(frame * channels);
    out[1] = channels == 2 ? sample(frame * channels + 1) : out[0];
}

struct Playing {
    std::shared_ptr<const Sound> sound;
    const uint8_t* ring = nullptr;
    uint32_t ring_channels = 1, ring_bits = 16, frames = 0;
    State state = State::done;
    double rate = 22050;
    uint64_t at = 0;  // the frame's number and, below 32 bits, its part
    uint32_t loops = 1;
    bool looped = false;  // what comes before the first frame is the last ones
    // A ring: how often it has gone round, and the frame, counted over all rounds, up to which the program has written.
    // Past it lies what was heard before: a program held up for longer than the ring lasts is silent, not stuck.
    uint64_t rounds = 0, written = std::numeric_limits<uint64_t>::max();
    bool music = false;
    Kind kind = Kind::plain;
    uint32_t rise = 0;  // frames still to come in over: a sound that begins in the middle of a wave
    float gain[2] = {1, 1}, now[2] = {1, 1};  // asked for, and as mixed: on its way there over a block
    // The ADPCM blocks worked out last.
    std::array<std::vector<int16_t>, 2> block;
    std::array<uint32_t, 2> block_number{std::numeric_limits<uint32_t>::max(), std::numeric_limits<uint32_t>::max()};
    uint32_t block_next = 0;
    std::unique_ptr<audio::Mp3Decoder> mp3;
    uint32_t mp3_next = 0;  // the frame of the file the decoder would take next

    void decode_mp3(uint32_t number, int16_t* out) {
        const Sound& s = *sound;
        if (!mp3 || mp3_next != number) {
            if (!mp3) mp3 = std::make_unique<audio::Mp3Decoder>();
            mp3->reset();
            mp3_next = s.mp3->preroll(s.bytes, number);
        }
        for (; mp3_next <= number; ++mp3_next)
            mp3->decode(std::span(s.bytes).subspan(s.mp3->frames[mp3_next]), out);
    }
    void frame(uint32_t n, int16_t* out) {
        if (ring) return pcm_frame(ring, ring_channels, ring_bits, n, out);
        const Sound& s = *sound;
        if (s.plain()) return pcm_frame(s.bytes.data(), s.channels, s.bits, n, out);
        if (s.mp3) n += s.mp3->skip;
        const uint32_t number = n / s.block_frames;
        uint32_t k = block_number[0] == number ? 0 : 1;
        if (block_number[k] != number) {
            k = block_next;
            block_next ^= 1;
            block[k].resize(size_t(s.block_frames) * 2);
            block_number[k] = number;
            if (s.mp3) {
                decode_mp3(number, block[k].data());
            } else if (s.flac) {
                audio::decode_flac(*s.flac, s.bytes, number, block[k].data());
            } else {
                const size_t from = size_t(number) * s.block;
                decode_block(s.bytes.data() + from, uint32_t(std::min<size_t>(s.block, s.bytes.size() - from)),
                             s.channels, s.block_frames, block[k].data());
            }
        }
        std::memcpy(out, &block[k][size_t(n % s.block_frames) * 2], 4);
    }
    // Frame n of the sound as it is heard: round and round while it loops, silence outside it.
    void heard(int64_t n, float* out) {
        out[0] = out[1] = 0;
        const int64_t asked = std::max<int64_t>(n, 0);
        if (n < 0) {
            if (!looped) return;
            n += frames;
        }
        if (n >= int64_t(frames)) {
            if (loops == 1) return;
            n %= int64_t(frames);
        }
        if (n < 0) return;
        if (ring && rounds * frames + uint64_t(asked) >= written) return;
        int16_t s[2];
        frame(uint32_t(n), s);
        const float whole = sound ? sound->level / 32768.0f : 1.0f / 32768.0f;
        out[0] = float(s[0]) * whole;
        out[1] = float(s[1]) * whole;
    }
};

std::mutex g_mutex;
std::map<Voice, Playing> g_voices;
std::vector<Voice> g_ended;
Voice g_next = 0;

Output g_output = nullptr;
std::atomic<float> g_volume{1}, g_balance{0};
std::atomic<bool> g_mono{false}, g_night{false}, g_headphones{false}, g_soft_ends{false};
std::array<std::atomic<float>, size_t(Kind::kCount)> g_kinds{1.0f, 1.0f, 1.0f, 1.0f, 1.0f};
std::atomic<float> g_bass{0}, g_treble{0};
std::atomic<bool> g_swapped{false}, g_hushed{false};
audio::Tone g_tone;
float g_hush = 1;  // as mixed
std::atomic<bool> g_thumps{false};
std::atomic<float> g_thump{0};
audio::NightMode g_night_mode;
audio::Limiter g_limiter;
audio::Headphones g_headphones_on;
std::vector<float> g_history;
// What sounds that were cut off still have to give: a fade over the next block, so that no cut is a click.
float g_tail[2 * kBlock];
bool g_has_tail = false;
// Music that was broken off, and is on its way out.
struct Leaving {
    Voice id = 0;
    Playing v;
    float from[2] = {0, 0};
    uint32_t left = 0;  // blocks
};
constexpr uint32_t kLeaves = 48000 * 3 / 2 / kBlock;
std::vector<Leaving> g_leaving;
float g_sides[2] = {1, 1};  // the player's volume and balance as mixed, on its way over a block
float g_other = 0;  // and how much each side has of the other's (mono)
OutputHooks g_hooks;
bool g_fade_in = false;  // the next block, after a pause
std::unique_ptr<Recorder> g_record;
Statistics g_statistics;

// The clock the mix goes by: when it began, and the frames mixed since.
bool g_running = false, g_paused = false;
clock::Clock::time_point g_begin;
uint64_t g_mixed = 0;

std::thread g_thread;
std::condition_variable g_wake;
bool g_ending = false;

// The sound's end reached: round again, or done with (false).
bool go_round(Voice id, Playing& v, uint64_t end) {
    while (v.at >= end) {
        if (v.loops == 1) {
            v.at = end;
            v.looped = false;
            v.state = State::done;
            if (id) g_ended.push_back(id);
            if (id && g_record) g_record->log(g_mixed, strf("ended %u", id));
            return false;
        }
        if (v.loops) --v.loops;
        v.looped = true;
        ++v.rounds;
        v.at -= end;
    }
    return true;
}

// A sound came to its end away from silence, after `done` frames of this block: its last value, fading, for no click.
void let_go(const float last[2], float* out, uint32_t done, uint32_t frames) {
    for (uint32_t i = 0; i < kLetGo; ++i) {
        const float by = float(kLetGo - 1 - i) / float(kLetGo);
        const uint32_t at = done + i;
        float* const to = at < frames ? out + 2 * size_t(at) : at - frames < kBlock ? g_tail + 2 * size_t(at - frames) : nullptr;
        if (!to) break;
        if (at >= frames) g_has_tail = true;
        to[0] += last[0] * by, to[1] += last[1] * by;
    }
}

void mix_voice(Voice id, Playing& v, float* out, uint32_t frames) {
    if (v.state != State::playing || !v.frames) return;
    const uint64_t step = uint64_t(std::clamp(v.rate / kRate, 0.0, 64.0) * 4294967296.0);
    const bool same = step == uint64_t(1) << 32 && !(v.at & 0xFFFFFFFFu);
    const uint64_t end = uint64_t(v.frames) << 32;
    if (!go_round(id, v, end)) return;  // (started at its very end)
    const float kind = g_kinds[size_t(v.kind)], gain[2] = {v.gain[0] * kind, v.gain[1] * kind};
    if (gain[0] == 0 && gain[1] == 0 && v.now[0] == 0 && v.now[1] == 0) {
        v.at += step * frames;
        go_round(id, v, end);
        return;
    }
    const float change[2] = {(gain[0] - v.now[0]) / float(kBlock), (gain[1] - v.now[1]) / float(kBlock)};

    // The source's frames this block reaches, and those around them that the sinc takes.
    const audio::Sinc& sinc = audio::Sinc::get();
    const double pace = double(step) / 4294967296.0;
    const int half = same ? 1 : audio::Sinc::reach(pace);
    const int64_t first = int64_t(v.at >> 32) - (half - 1);
    const size_t reach = size_t(((v.at + step * frames) >> 32) - (v.at >> 32)) + 2 * size_t(half) + 1;
    g_history.resize(reach * 2);
    for (size_t i = 0; i < reach; ++i) v.heard(first + int64_t(i), &g_history[2 * i]);

    uint64_t from_start = v.at & 0xFFFFFFFFu;
    for (uint32_t i = 0; i < frames; ++i) {
        float s[2];
        const size_t base = size_t(from_start >> 32);
        if (same) {
            s[0] = g_history[2 * base], s[1] = g_history[2 * base + 1];
        } else {
            sinc.at(&g_history[2 * base], double(from_start & 0xFFFFFFFFu) / 4294967296.0, pace, s);
        }
        if (v.rise) {
            const float by = 1.0f - float(v.rise--) / float(kRise + 1);
            s[0] *= by, s[1] *= by;
        }
        v.now[0] += change[0], v.now[1] += change[1];
        const float heard[2] = {s[0] * v.now[0], s[1] * v.now[1]};
        out[2 * i] += heard[0];
        out[2 * i + 1] += heard[1];
        from_start += step;
        v.at += step;
        if (v.at >= end && !go_round(id, v, end)) {
            if (id) let_go(heard, out, i + 1, frames);
            return;
        }
    }
    if (frames == kBlock) v.now[0] = gain[0], v.now[1] = gain[1];
}

// A playing sound is about to break off, or to go on somewhere else: what would have come next, fading.
void cut(Voice id, Playing& v) {
    if (v.state != State::playing || (v.now[0] == 0 && v.now[1] == 0)) return;
    const uint64_t at = v.at;
    const uint32_t loops = v.loops;
    const bool looped = v.looped;
    const uint64_t rounds = v.rounds;
    const uint32_t rise = v.rise;
    const float gain[2] = {v.gain[0], v.gain[1]}, now[2] = {v.now[0], v.now[1]};
    float faded[2 * kBlock] = {};
    v.gain[0] = v.gain[1] = 0;
    mix_voice(0, v, faded, kBlock);
    for (uint32_t i = 0; i < 2 * kBlock; ++i) g_tail[i] += faded[i];
    g_has_tail = true;
    if (g_record && g_record->voices()) g_record->log(g_mixed, strf("tail %u", id));
    v.at = at, v.loops = loops, v.looped = looped, v.rounds = rounds, v.rise = rise;
    v.state = State::playing;
    v.gain[0] = gain[0], v.gain[1] = gain[1], v.now[0] = now[0], v.now[1] = now[1];
}

// The same for music, when it may take its time.
void break_off(Voice id, Playing& v, bool slowly = false) {
    if ((!slowly && (!g_soft_ends || !v.music)) || v.state != State::playing || (v.now[0] == 0 && v.now[1] == 0)) return cut(id, v);
    std::erase_if(g_leaving, [&](const Leaving& l) { return l.id == id; });
    if (g_leaving.size() >= 4) return cut(id, v);
    Leaving& l = g_leaving.emplace_back();
    l.id = id, l.left = kLeaves;
    l.v.sound = v.sound, l.v.frames = v.frames, l.v.state = State::playing, l.v.rate = v.rate;
    l.v.at = v.at, l.v.loops = v.loops, l.v.looped = v.looped, l.v.rise = v.rise;
    for (int side = 0; side < 2; ++side) l.from[side] = l.v.now[side] = v.now[side];
}
void mix_leaving(float* out, uint32_t frames) {
    for (Leaving& l : g_leaving) {
        --l.left;
        const float part = float(l.left) / float(kLeaves);
        for (int side = 0; side < 2; ++side) l.v.gain[side] = l.from[side] * part * part;
        mix_voice(0, l.v, out, frames);
    }
    std::erase_if(g_leaving, [](const Leaving& l) { return !l.left || l.v.state != State::playing; });
}

// The low part of the sounds, and how far it stands out from how it has been of late: a gun or a mast that falls, not the sea.
void hear_thump(const float* sounds, uint32_t frames) {
    static float low = 0, usual = 0;
    float most = 0;
    for (uint32_t i = 0; i < frames; ++i) {
        low += ((sounds[2 * i] + sounds[2 * i + 1]) / 2 - low) * 0.026f;  // (200 Hz)
        most = std::max(most, std::fabs(low));
    }
    const float over = std::clamp((most - 1.6f * usual - 0.02f) * 5.0f, 0.0f, 1.0f);
    usual += (most - usual) * 0.01f;
    const float before = g_thump * 0.965f;
    g_thump = over > before ? over : before < 0.04f ? 0.0f : before;
}

void mix_block(float* out, uint32_t frames) {
    std::memset(out, 0, sizeof(float) * 2 * frames);
    if (std::exchange(g_has_tail, false)) {
        std::memcpy(out, g_tail, sizeof(float) * 2 * frames);
        if (g_record && g_record->voices()) g_record->voice(g_mixed, 0, g_tail, frames);
        std::memset(g_tail, 0, sizeof g_tail);
    }
    if (!g_leaving.empty()) mix_leaving(out, frames);
    if (g_record && g_record->voices()) {
        for (auto& [id, v] : g_voices) {
            if (v.state != State::playing) continue;
            float alone[2 * kBlock] = {};
            mix_voice(id, v, alone, frames);
            g_record->voice(g_mixed, id, alone, frames);
            for (uint32_t i = 0; i < 2 * frames; ++i) out[i] += alone[i];
        }
        return;
    }
    if (!g_thumps) {
        for (auto& [id, v] : g_voices) mix_voice(id, v, out, frames);
        return;
    }
    float struck[2 * kBlock] = {};
    for (auto& [id, v] : g_voices)
        if (!v.music && !v.ring) mix_voice(id, v, struck, frames);
    hear_thump(struck, frames);
    for (auto& [id, v] : g_voices)
        if (v.music || v.ring) mix_voice(id, v, out, frames);
    for (uint32_t i = 0; i < 2 * frames; ++i) out[i] += struck[i];
}
void finish_block(float* out, uint32_t frames) {
    for (uint32_t i = 0; i < 2 * frames; ++i) {
        const float size = std::fabs(out[i]);
        g_statistics.peak = std::max(g_statistics.peak, size);
        g_statistics.clipped += size > 1.0f;
    }
    g_night_mode.process(out, frames, 2, g_night);
    g_tone.process(out, frames, g_bass, g_treble);
    if (g_swapped)
        for (uint32_t i = 0; i < frames; ++i) std::swap(out[2 * i], out[2 * i + 1]);
    g_headphones_on.process(out, frames, g_headphones && !g_mono);
    g_hush = std::clamp(g_hush + (g_hushed ? -0.02f : 0.01f), 0.35f, 1.0f);
    const float volume = g_volume * g_hush, balance = g_balance;
    const float to[2] = {volume * std::min(1.0f, 1.0f - balance), volume * std::min(1.0f, 1.0f + balance)};
    const float change[2] = {(to[0] - g_sides[0]) / float(frames), (to[1] - g_sides[1]) / float(frames)};
    // The other side's part of each: half of both in mono.
    const float other = g_mono ? 0.5f : 0.0f, other_change = (other - g_other) / float(frames);
    for (uint32_t i = 0; i < frames; ++i) {
        g_other += other_change;
        const float l = out[2 * i] * (1 - g_other) + out[2 * i + 1] * g_other;
        const float r = out[2 * i + 1] * (1 - g_other) + out[2 * i] * g_other;
        g_sides[0] += change[0], g_sides[1] += change[1];
        out[2 * i] = l * g_sides[0], out[2 * i + 1] = r * g_sides[1];
    }
    g_limiter.process(out, frames);
    for (uint32_t i = 0; i < 2 * frames; ++i) out[i] = std::clamp(out[i], -1.0f, 1.0f);
    g_sides[0] = to[0], g_sides[1] = to[1], g_other = other;
}

std::atomic<Output> g_also{nullptr};
// The next block, to whoever wants it.
void give_block(bool fade_out) {
    const auto began = std::chrono::steady_clock::now();
    float block[2 * kBlock];
    mix_block(block, kBlock);
    if (g_output || g_record) {
        finish_block(block, kBlock);
        const bool fade_in = std::exchange(g_fade_in, false);
        if (fade_in || fade_out)
            for (uint32_t i = 0; i < kBlock; ++i) {
                const float by = float(fade_in ? i : kBlock - 1 - i) / float(kBlock);
                block[2 * i] *= by, block[2 * i + 1] *= by;
            }
        if (g_record) g_record->mix(block, kBlock);
    }
    g_statistics.seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    if (g_output) g_output(block, kBlock);
    if (const Output also = g_also; also && g_output) also(block, kBlock);
    g_mixed += kBlock;
}

// The two notes try_out plays, while the game's own sound stands still (so this clock is apart from the mix's).
constexpr uint32_t kNote = kRate * 2 / 5;
uint32_t g_try_left = 0, g_try_given = 0;
bool g_try_again = false;  // asked for once more meanwhile
std::chrono::steady_clock::time_point g_try_began;
void give_try() {
    using namespace std::chrono;
    const uint64_t due = uint64_t(duration_cast<microseconds>(steady_clock::now() - g_try_began).count()) * kRate / 1000000;
    while (g_try_left && g_try_given <= due) {
        float block[2 * kBlock] = {};
        for (uint32_t i = 0; i < kBlock; ++i, ++g_try_given, --g_try_left) {
            const uint32_t at = 2 * kNote - g_try_left;
            const bool right = at >= kNote;
            const double t = double(at % kNote) / kRate, pitch = right ? 659.26 : 523.25;
            const double in = std::min(1.0, t / 0.005), out = std::min(1.0, double(kNote - at % kNote) / (0.02 * kRate));
            const double wave = std::sin(6.283185307 * pitch * t) + 0.3 * std::sin(12.566370614 * pitch * t);
            block[2 * i + (right ? 1 : 0)] = float(0.22 * wave * in * out * std::exp(-6.0 * t));
            if (g_try_left == 1) break;
        }
        if (g_try_left == 1) g_try_left = std::exchange(g_try_again, false) ? 2 * kNote : 0;
        finish_block(block, kBlock);
        if (g_output) g_output(block, kBlock);
    }
}

void mix_to_now() {
    if (!g_running || g_paused) return;
    using namespace std::chrono;
    const auto passed = duration_cast<microseconds>(clock::now() - g_begin).count();
    uint64_t due = uint64_t(std::max<int64_t>(passed, 0)) * kRate / 1000000;
    // After the computer slept, or stood in a debugger, the sound goes on from where it was.
    if (due > g_mixed + 2 * kRate && !clock::is_virtual()) {
        g_begin += microseconds((due - g_mixed) * 1000000 / kRate);
        due = g_mixed;
    }
    if (g_output && g_hooks.coming && g_mixed + kBlock <= due) g_hooks.coming((due - g_mixed) / kBlock * kBlock);
    while (g_mixed + kBlock <= due) give_block(false);
}

// What a voice's own clock is ahead of the last whole block mixed, in frames of the mix.
uint64_t since_block() {
    if (!g_running || g_paused) return 0;
    using namespace std::chrono;
    const auto passed = duration_cast<microseconds>(clock::now() - g_begin).count();
    const uint64_t due = uint64_t(std::max<int64_t>(passed, 0)) * kRate / 1000000;
    return due > g_mixed ? std::min<uint64_t>(due - g_mixed, kBlock) : 0;
}

Playing* find(Voice v) {
    const auto it = g_voices.find(v);
    return it == g_voices.end() ? nullptr : &it->second;
}
// What the game sees and changes is as of now: in virtual time there is no thread to have mixed it.
class Held {
public:
    Held() : lock_(g_mutex) { mix_to_now(); }

private:
    std::lock_guard<std::mutex> lock_;
};

void run() {
    if (g_hooks.thread_began) g_hooks.thread_began();
    std::unique_lock lock(g_mutex);
    while (!g_ending) {
        mix_to_now();
        // (Nothing to do while the game is paused: the processor may rest.)
        if (g_paused && g_try_left) give_try();
        if (g_paused && !g_try_left) g_wake.wait(lock, [] { return g_ending || !g_paused || g_try_left; });
        else g_wake.wait_for(lock, std::chrono::milliseconds(3));
    }
}

uint32_t u16_at(std::span<const uint8_t> b, size_t at) { return uint32_t(b[at] | b[at + 1] << 8); }
uint32_t u32_at(std::span<const uint8_t> b, size_t at) { return u16_at(b, at) | u16_at(b, at + 2) << 16; }

void log(const char* what, Voice v, const std::string& more = {}) {
    if (g_record) g_record->log(g_mixed, strf("%s %u", what, v) + more);
}
// Samples of 24 and 32 bits, and floats, as 16: what sound editors of today write, in a player's own sounds.
void as_16_bits(Sound& s, bool floats) {
    const size_t wide = s.bits / 8, count = s.bytes.size() / wide;
    for (size_t i = 0; i < count; ++i) {
        const uint8_t* const at = &s.bytes[i * wide];
        int32_t value = int32_t(uint32_t(at[wide - 1]) << 24 | uint32_t(at[wide - 2]) << 16 | uint32_t(at[wide - 3]) << 8);
        if (floats) {
            float f = 0;
            std::memcpy(&f, at, 4);
            value = f == f ? int32_t(std::clamp(double(f), -1.0, 0.99999) * 2147483648.0) : 0;
        }
        value = int32_t(std::min<int64_t>(int64_t(value) + 0x8000, 0x7FFFFFFF)) >> 16;
        s.bytes[2 * i] = uint8_t(value), s.bytes[2 * i + 1] = uint8_t(value >> 8);
    }
    s.bytes.resize(2 * count);
    s.bits = 16, s.block = 2 * s.channels, s.bytes_per_second = s.rate * s.block;
}
// The sound itself by its bytes, so that the file it came from can be found.
std::string told_of(const Sound& s) {
    uint64_t hash = 14695981039346656037u;
    for (const uint8_t b : s.bytes) hash = (hash ^ b) * 1099511628211u;
    return strf(" %016llx frames %u rate %u channels %u %s", static_cast<unsigned long long>(hash), s.frames, s.rate,
                s.channels, s.mp3 ? "mp3" : s.flac ? "flac" : s.adpcm ? "adpcm" : "pcm");
}

}  // namespace

std::shared_ptr<const Sound> read_mp3(std::span<const uint8_t> file, std::string* why) {
    auto s = std::make_shared<Sound>();
    auto mp3 = std::make_shared<audio::Mp3File>();
    if (!audio::read_mp3(file, mp3.get(), why)) return nullptr;
    s->bytes.assign(file.begin(), file.end());
    s->channels = mp3->channels, s->rate = mp3->rate;
    s->block_frames = mp3->frame_samples, s->frames = mp3->samples;
    // Where its bytes matter, they are those of the sound it comes to.
    s->bytes_per_second = s->rate * s->channels * 2;
    s->mp3 = std::move(mp3);
    return s;
}
static std::shared_ptr<const Sound> read_flac(std::span<const uint8_t> file, std::string* why) {
    auto s = std::make_shared<Sound>();
    auto flac = std::make_shared<audio::FlacFile>();
    if (!audio::read_flac(file, flac.get(), why)) return nullptr;
    s->bytes.assign(file.begin(), file.end());
    s->channels = flac->channels, s->rate = flac->rate;
    s->block_frames = flac->block, s->frames = flac->samples;
    s->bytes_per_second = s->rate * s->channels * 2;
    s->flac = std::move(flac);
    return s;
}
std::shared_ptr<const Sound> read_sound(std::span<const uint8_t> file, std::string* why) {
    const bool riff = file.size() >= 4 && std::memcmp(file.data(), "RIFF", 4) == 0;
    const bool flac = file.size() >= 4 && std::memcmp(file.data(), "fLaC", 4) == 0;
    return riff ? read_wav(file, why) : flac ? read_flac(file, why) : read_mp3(file, why);
}
std::shared_ptr<const Sound> read_wav(std::span<const uint8_t> file, std::string* why) {
    const auto no = [&](std::string reason) {
        *why = std::move(reason);
        return std::shared_ptr<const Sound>();
    };
    if (file.size() < 12 || std::memcmp(file.data(), "RIFF", 4) != 0 || std::memcmp(file.data() + 8, "WAVE", 4) != 0)
        return no("not a WAV file");
    auto s = std::make_shared<Sound>();
    bool format = false, data = false, mp3 = false, floats = false;
    for (size_t at = 12; at + 8 <= file.size() && !data;) {
        const size_t size = u32_at(file, at + 4), from = at + 8, room = file.size() - from;
        if (std::memcmp(file.data() + at, "fmt ", 4) == 0) {
            if (size < 16 || room < 16) return no("a WAV file without its format");
            uint32_t tag = u16_at(file, from);
            // (Many editors write "extensible": the format itself stands further on.)
            if (tag == 0xFFFE && size >= 40 && room >= 40) tag = u16_at(file, from + 24);
            s->channels = u16_at(file, from + 2);
            s->rate = u32_at(file, from + 4);
            s->bytes_per_second = u32_at(file, from + 8);
            s->block = u16_at(file, from + 12);
            s->bits = u16_at(file, from + 14);
            s->adpcm = tag == 17;
            mp3 = tag == 85;
            floats = tag == 3;
            if (tag != 1 && tag != 17 && !mp3 && !floats) return no(strf("a WAV file in the format %u", tag));
            if (s->channels < 1 || s->channels > 2 || !s->rate)
                return no(strf("a WAV file of %u channels", s->channels));
            if (s->adpcm) {
                const uint32_t header = 4 * s->channels;
                if (s->bits != 4 || s->block <= header) return no("an ADPCM file in blocks of no size");
                s->block_frames = (s->block - header) * 2 / s->channels + 1;
                if (size >= 20 && room >= 20)
                    s->block_frames = std::min(s->block_frames, std::max(1u, u16_at(file, from + 18)));
            } else if (!mp3 && (floats ? s->bits != 32 : s->bits != 8 && s->bits != 16 && s->bits != 24 && s->bits != 32)) {
                return no(strf("a WAV file of %u bits", s->bits));
            }
            format = true;
        } else if (std::memcmp(file.data() + at, "data", 4) == 0) {
            if (!format) return no("a WAV file whose data comes before its format");
            const size_t n = std::min(size, room);
            s->bytes.assign(file.begin() + std::ptrdiff_t(from), file.begin() + std::ptrdiff_t(from + n));
            data = true;
        }
        if (size > room) break;
        at = from + size + (size & 1);
    }
    if (!data) return no("a WAV file without data");
    if (mp3) return read_mp3(s->bytes, why);
    if (!s->adpcm && s->bits > 16) as_16_bits(*s, floats);
    const uint32_t bytes = uint32_t(s->bytes.size());
    if (s->adpcm) {
        const uint32_t header = 4 * s->channels, left = bytes % s->block;
        s->frames = bytes / s->block * s->block_frames;
        if (left > header) s->frames += std::min(s->block_frames, (left - header) * 2 / s->channels + 1);
        // (What a "fact" chunk says there is isn't looked at: the library plays the blocks to their end.)
    } else {
        s->frames = bytes / (s->channels * s->bits / 8);
    }
    return s;
}

std::shared_ptr<const Sound> as_mono_pcm(const std::shared_ptr<const Sound>& from) {
    if (from->channels == 1 && from->plain()) return from;
    std::vector<int16_t> both(2 * size_t(from->frames));
    decode(*from, 0, from->frames, both.data());
    auto s = std::make_shared<Sound>();
    s->rate = from->rate, s->frames = from->frames;
    s->block = 2, s->bytes_per_second = 2 * s->rate;
    s->bytes.resize(2 * size_t(s->frames));
    for (size_t i = 0; i < s->frames; ++i) {
        const int one = (both[2 * i] + both[2 * i + 1]) / 2;
        s->bytes[2 * i] = uint8_t(one), s->bytes[2 * i + 1] = uint8_t(one >> 8);
    }
    return s;
}

// By pieces from all over it: a whole song takes too long while the game waits.
static double power_of(const Sound& s) {
    constexpr uint32_t kPieces = 48, kFrames = 1152;
    std::array<int16_t, 2 * size_t(kFrames)> piece;
    double sum = 0;
    uint64_t count = 0;
    for (uint32_t k = 0; k < kPieces && s.frames; ++k) {
        const auto first = uint32_t(uint64_t(s.frames) * k / kPieces);
        const uint32_t n = std::min(kFrames, s.frames - first);
        decode(s, first, n, piece.data());
        for (uint32_t i = 0; i < 2 * n; ++i) sum += double(piece[i]) * piece[i];
        count += 2 * size_t(n);
    }
    return count ? sum / double(count) : 0;
}
void as_loud_as(const std::shared_ptr<const Sound>& own, const Sound& other) {
    const double has = power_of(*own), wanted = power_of(other);
    if (has < 100 || wanted < 100) return;  // (as good as silent)
    auto& s = *std::const_pointer_cast<Sound>(own);
    s.level = s.own_level = float(std::clamp(std::sqrt(wanted / has), 0.1, 2.0));
}
void make_even(const std::shared_ptr<const Sound>& piece, bool even) {
    constexpr double kWanted = 0.1 * 32768 * 0.1 * 32768;  // (-20 dB: the middle of the ports' pieces)
    auto& s = *std::const_pointer_cast<Sound>(piece);
    const double has = even ? power_of(s) : 0;
    s.level = has < 100 ? s.own_level : float(std::clamp(std::sqrt(kWanted / has), 0.2, 2.5));
}

void decode(const Sound& sound, uint32_t first, uint32_t count, int16_t* out) {
    Playing p;
    p.sound = std::shared_ptr<const Sound>(std::shared_ptr<const Sound>(), &sound);
    for (uint32_t i = 0; i < count; ++i) p.frame(first + i, out + 2 * size_t(i));
}

Voice add_voice() {
    const Held held;
    g_voices[++g_next];
    return g_next;
}
void remove_voice(Voice id) {
    const Held held;
    if (Playing* v = find(id)) break_off(id, *v), log("remove", id);
    g_voices.erase(id);
    std::erase(g_ended, id);
}
void set_sound(Voice id, std::shared_ptr<const Sound> sound) {
    const Held held;
    Playing* v = find(id);
    if (!v) return;
    cut(id, *v);
    v->mp3.reset();
    v->music = false, v->kind = Kind::plain;
    v->sound = std::move(sound);
    if (v->sound && g_record) log("sound", id, told_of(*v->sound));
    v->ring = nullptr;
    v->frames = v->sound ? v->sound->frames : 0;
    v->at = 0;
    v->looped = false;
    v->state = State::done;
    v->block_number.fill(std::numeric_limits<uint32_t>::max());
}
std::shared_ptr<const Sound> sound_of(Voice id) {
    const Held held;
    const Playing* v = find(id);
    return v ? v->sound : nullptr;
}
void set_ring(Voice id, const uint8_t* memory, uint32_t bytes, uint32_t channels, uint32_t bits) {
    const Held held;
    Playing* v = find(id);
    if (!v) return;
    v->sound.reset();
    v->kind = Kind::film;
    v->ring = memory;
    v->rounds = 0, v->written = std::numeric_limits<uint64_t>::max();
    v->ring_channels = channels;
    v->ring_bits = bits;
    v->frames = bytes / (channels * bits / 8);
    v->at = 0;
    v->state = State::done;
    if (g_record) log("ring", id, strf(" frames %u channels %u bits %u", v->frames, channels, bits));
}
void ring_written(Voice id, uint32_t from, uint32_t count) {
    const Held held;
    Playing* v = find(id);
    if (!v || !v->ring || !v->frames || !count) return;
    const uint64_t at = v->at >> 32, now = v->rounds * v->frames + at;
    uint64_t to = v->rounds * v->frames + uint64_t(from) + count;
    if (to <= now) to += v->frames;
    // (A part written again that lies before the end of what is there changes nothing about that.)
    if (v->written <= now || v->written > now + v->frames || to > v->written) v->written = to;
}
void start(Voice id) {
    const Held held;
    Playing* v = find(id);
    if (!v || !v->frames) return;
    cut(id, *v);
    log("start", id);
    v->at = 0;
    v->looped = false;
    v->state = State::playing;
    v->now[0] = v->gain[0] * g_kinds[size_t(v->kind)], v->now[1] = v->gain[1] * g_kinds[size_t(v->kind)];
    float first[2];
    v->heard(0, first);
    v->rise = std::max(std::fabs(first[0]), std::fabs(first[1])) > 0.01f ? kRise : 0;
    std::erase(g_ended, id);
}
void stop(Voice id) {
    const Held held;
    if (Playing* v = find(id); v && v->state == State::playing) {
        break_off(id, *v);
        v->state = State::stopped;
        log("stop", id);
    }
}
void resume(Voice id) {
    const Held held;
    if (Playing* v = find(id); v && v->state != State::playing && v->frames) {
        v->state = State::playing;
        for (Leaving& l : g_leaving)  // (on its way out still: no longer)
            if (l.id == id) cut(0, l.v), l.left = 0;
        std::erase_if(g_leaving, [](const Leaving& l) { return !l.left; });
        if (v->at) v->now[0] = v->now[1] = 0;  // in from silence: it starts in the middle of a wave
        log("resume", id);
    }
}
void end(Voice id) {
    const Held held;
    if (Playing* v = find(id)) {
        break_off(id, *v);
        v->state = State::done;
        log("end", id);
    }
    std::erase(g_ended, id);
}
State state(Voice id) {
    const Held held;
    const Playing* v = find(id);
    return v ? v->state : State::done;
}
void set_rate(Voice id, double rate) {
    const Held held;
    Playing* const v = find(id);
    if (!v || v->rate == rate) return;
    v->rate = rate;
    if (g_record) log("rate", id, strf(" %.9g", rate));
}
void set_gains(Voice id, float left, float right) {
    const Held held;
    Playing* v = find(id);
    if (!v) return;
    if (g_record && (v->gain[0] != left || v->gain[1] != right)) log("gains", id, strf(" %.9g %.9g", left, right));
    v->gain[0] = left, v->gain[1] = right;
    if (v->state != State::playing) v->now[0] = left, v->now[1] = right;
}
void set_loops(Voice id, uint32_t count) {
    const Held held;
    if (Playing* v = find(id)) {
        if (g_record && v->loops != count) log("loops", id, strf(" %u", count));
        v->loops = count;
    }
}
uint32_t loops_left(Voice id) {
    const Held held;
    const Playing* v = find(id);
    return v ? v->loops : 1;
}
uint32_t position(Voice id) {
    const Held held;
    const Playing* v = find(id);
    if (!v || !v->frames) return 0;
    uint64_t at = v->at;
    if (v->state == State::playing) at += uint64_t(double(since_block()) * v->rate / kRate * 4294967296.0);
    const uint32_t frame = uint32_t(at >> 32);
    if (v->state != State::playing) return frame;  // (the sound's length where it came to its end)
    return frame < v->frames ? frame : v->loops == 1 ? v->frames - 1 : frame % v->frames;
}
void set_position(Voice id, uint32_t frame) {
    const Held held;
    Playing* v = find(id);
    if (!v || !v->frames) return;
    cut(id, *v);
    v->at = uint64_t(std::min(frame, v->frames)) << 32;
    v->looped = false;
    if (v->written != std::numeric_limits<uint64_t>::max()) v->written = v->rounds * v->frames + v->frames;
    if (v->state == State::playing) v->now[0] = v->now[1] = 0;
    if (g_record) log("position", id, strf(" %u", frame));
}
std::vector<Voice> take_ended() {
    const Held held;
    return std::exchange(g_ended, {});
}

void start_output(Output output) {
    {
        const std::lock_guard lock(g_mutex);
        g_output = output;
        if (g_running) return;
        g_running = true;
        // Where the game opens its driver again the count goes on, and a recording has the time between as silence.
        const auto length = std::chrono::microseconds(g_mixed * 1000000 / kRate);
        if (g_record && g_mixed) {
            const auto between = clock::now() - g_begin - length;
            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(between).count();
            const uint64_t blocks = uint64_t(std::max<int64_t>(us, 0)) * kRate / 1000000 / kBlock;
            g_record->silence(blocks * kBlock);
            g_mixed += blocks * kBlock;
            g_record->log(g_mixed, "opened again");
        } else {
            g_begin = clock::now() - length;
        }
        g_ending = false;
    }
    if (!clock::is_virtual()) g_thread = std::thread(run);
}
void also_to(Output output) { g_also = output; }
void stop_output() {
    {
        const std::lock_guard lock(g_mutex);
        if (g_running && !g_paused && (g_output || g_record)) give_block(true);
        if (g_record) g_record->log(g_mixed, "closed");
        g_has_tail = false;
        g_leaving.clear();
        std::memset(g_tail, 0, sizeof g_tail);
        g_fade_in = true;
        g_running = false;
        g_ending = true;
        g_output = nullptr;
    }
    g_wake.notify_all();
    if (g_thread.joinable()) g_thread.join();
}
void catch_up() { const Held held; }
void pause(bool paused) {
    const Held held;
    if (paused == g_paused) return;
    static clock::Clock::time_point since;
    if (paused) {
        since = clock::now();
        // The next block goes out now, to silence; those after it wait until the clock has come that far.
        if (g_running && (g_output || g_record)) give_block(true);
        g_fade_in = true;
    } else {
        g_begin += clock::now() - since;
        if (g_output && g_hooks.woke) g_hooks.woke();
    }
    g_try_left = 0, g_try_again = false;
    if (g_record) g_record->log(g_mixed, paused ? "pause" : "go on");
    g_paused = paused;
    g_wake.notify_all();
}
void set_volume(float volume) { g_volume = std::clamp(volume, 0.0f, 4.0f); }
void set_sides(bool mono, float balance) {
    g_mono = mono;
    g_balance = std::clamp(balance, -1.0f, 1.0f);
}
void listen_for_thumps(bool on) {
    g_thumps = on;
    if (!on) g_thump = 0;
}
float thump() { return g_thump; }
void set_night_mode(bool on) { g_night = on; }
void set_soft_ends(bool on) { g_soft_ends = on; }
void set_music(Voice id, bool music) {
    const Held held;
    if (Playing* v = find(id)) v->music = music;
}
void set_headphones(bool on) { g_headphones = on; }
void set_kind(Voice id, Kind kind) {
    const Held held;
    if (Playing* v = find(id)) v->kind = kind;
}
void set_kind_volume(Kind kind, float volume) { g_kinds[size_t(kind)] = std::clamp(volume, 0.0f, 4.0f); }
void set_tone(float bass, float treble) { g_bass = bass, g_treble = treble; }
void set_swapped(bool on) { g_swapped = on; }
void set_hushed(bool on) { g_hushed = on; }
void fade(Voice id) {
    const Held held;
    Playing* const v = find(id);
    if (!v) return;
    break_off(id, *v, true);
    v->state = State::done;
}
void try_out() {
    const std::lock_guard lock(g_mutex);
    if (!g_running || !g_paused || !g_output || g_record) return;
    if (g_try_left) {
        g_try_again = true;
        return;
    }
    if (g_hooks.woke) g_hooks.woke();
    g_try_left = 2 * kNote, g_try_given = 0;
    g_try_began = std::chrono::steady_clock::now();
    g_wake.notify_all();
}
void set_output_hooks(const OutputHooks& hooks) {
    const std::lock_guard lock(g_mutex);
    g_hooks = hooks;
}
void between_blocks(void (*what)()) {
    const std::lock_guard lock(g_mutex);
    what();
}

bool record(const std::filesystem::path& file, bool voices, std::string* why) {
    auto recorder = std::make_unique<Recorder>();
    if (!recorder->open(file, kRate, voices, why)) return false;
    const std::lock_guard lock(g_mutex);
    g_record = std::move(recorder);
    return true;
}
void note(const std::string& words) {
    const Held held;
    if (g_record) g_record->log(g_mixed + since_block(), words);
}
Statistics finish_record() {
    const std::lock_guard lock(g_mutex);
    if (g_record) g_record->close();
    g_record.reset();
    g_statistics.frames = g_mixed;
    return g_statistics;
}

void mix_for_test(float* out, uint32_t frames) {
    const std::lock_guard lock(g_mutex);
    for (uint32_t done = 0; done < frames; done += kBlock)
        mix_block(out + 2 * size_t(done), std::min(kBlock, frames - done));
}

}  // namespace qilin::host::win::mixer
