// The sound: every voice the game has (Miles' samples, 3D samples and streams, and the DirectSound buffer Bink plays a
// film's sound through), mixed in software to 48 kHz stereo.
//
// Sounds are kept as the files have them (PCM, or 4-bit IMA ADPCM or MP3, which are worked out block by block as they
// are played), so a long piece of music takes no time to open. The mix runs on a host thread of its own, by the clock;
// under virtual time it runs when the game asks for something, so a run is the same every time. Every function here
// may be called from any thread.
#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace qilin::audio {
struct FlacFile;
struct Mp3File;
}

namespace qilin::host::win::mixer {

inline constexpr uint32_t kRate = 48000;

// A sound's data. Shared by the voices that play it.
struct Sound {
    std::vector<uint8_t> bytes;  // its data chunk: PCM samples or ADPCM blocks; an MP3 or FLAC file whole
    uint32_t channels = 1, rate = 22050, bits = 16;
    bool adpcm = false;
    uint32_t block = 0, block_frames = 0;  // ADPCM: bytes in a block, frames it gives (MP3: those of its frames)
    std::shared_ptr<const audio::Mp3File> mp3;  // null for others
    std::shared_ptr<const audio::FlacFile> flac;  // the same
    bool plain() const { return !adpcm && !mp3 && !flac; }  // samples as they are
    uint32_t frames = 0;
    uint32_t bytes_per_second = 0;  // of the data as it is in the file
    float level = 1;                // how much louder it is mixed than it is (as_loud_as, make_even)
    float own_level = 1;            // the same without make_even
};
// A WAV file read into a sound. Null with the reason.
std::shared_ptr<const Sound> read_wav(std::span<const uint8_t> file, std::string* why);
// Any file the game can play: a WAV, MP3 or FLAC file.
std::shared_ptr<const Sound> read_sound(std::span<const uint8_t> file, std::string* why);
// `own`, just read, to be mixed as loud as `other` is on the whole: a player's music is mastered far louder than the game's.
void as_loud_as(const std::shared_ptr<const Sound>& own, const Sound& other);
// A piece of music brought to one loudness that is the same for all, or back to its own.
void make_even(const std::shared_ptr<const Sound>& piece, bool even);
// Frames from `first` on, of which there must be `count`, as left and right by turns.
void decode(const Sound& sound, uint32_t first, uint32_t count, int16_t* out);

// The same sound in one channel of 16-bit samples, which is all a place in the world can be given.
std::shared_ptr<const Sound> as_mono_pcm(const std::shared_ptr<const Sound>& from);

enum class State : uint8_t { done, playing, stopped };

// What a sound is, for the player's volumes: music and the rest have the game's own.
enum class Kind : uint8_t { plain, voice, around, sign, film, kCount };

using Voice = uint32_t;  // 0: none
Voice add_voice();
void remove_voice(Voice v);
void set_sound(Voice v, std::shared_ptr<const Sound> sound);  // from its start, done until started
std::shared_ptr<const Sound> sound_of(Voice v);
// A DirectSound buffer: `bytes` of memory the game writes while it is played round and round.
void set_ring(Voice v, const uint8_t* memory, uint32_t bytes, uint32_t channels, uint32_t bits);
// So many frames of it from `from` on have been written. From the first such word on, what was written before the last
// round isn't heard again.
void ring_written(Voice v, uint32_t from, uint32_t count);
void start(Voice v);   // from the beginning
void stop(Voice v);    // where it is, if it plays
void resume(Voice v);  // from where it is
void end(Voice v);
State state(Voice v);
void set_rate(Voice v, double rate);
void set_gains(Voice v, float left, float right);
void set_loops(Voice v, uint32_t count);  // 0: for ever
uint32_t loops_left(Voice v);
uint32_t position(Voice v);  // in frames, to the moment; the sound's length where it came to its end
void set_position(Voice v, uint32_t frame);
// The voices that came to their end by themselves since the last call, each once.
std::vector<Voice> take_ended();

// ---- The mix.
using Output = void (*)(const float* frames, uint32_t count);  // interleaved, on the mixing thread
void start_output(Output output);   // null: nothing hears it, the clock runs all the same
void also_to(Output output);         // the same frames, for a film of the game; null: nobody else
void stop_output();                 // the thread has ended on return
void catch_up();                    // mixes up to now
void pause(bool paused);            // the menu: everything stands still
void set_volume(float volume);      // the player's own, 1: as the game has it
void set_sides(bool mono, float balance);  // -1 left .. 1 right
// How hard the sounds strike now, without the music: 0 to 1, gone again in a quarter of a second. Listened for only while
// asked to (a controller's rumble by what is heard).
void listen_for_thumps(bool on);
float thump();
void set_night_mode(bool on);
// A voice of music, broken off, fades for a second or so while this is on; the voice itself is over at once all the same.
void set_soft_ends(bool on);
void set_music(Voice v, bool music);  // (until its next sound)
void set_headphones(bool on);
void set_kind(Voice v, Kind kind);          // (until its next sound; a DirectSound buffer is a film)
void set_kind_volume(Kind kind, float volume);  // 1: as the game has it
void set_tone(float bass, float treble);    // decibels
void set_swapped(bool on);                  // left and right the other way round
void set_hushed(bool on);                   // all of it quieter, while something is read aloud
void fade(Voice v);                         // over at once, and out in a second or so
// While paused, under the settings menu: two soft notes, the left side's and then the right's, by the settings above, to
// hear what they do. One under way goes on.
void try_out();  // a little of each side for the other ear (audio/headphones.hpp)
// What the output is told besides, on the mixing thread or under its lock.
struct OutputHooks {
    void (*thread_began)() = nullptr;
    void (*coming)(uint64_t frames) = nullptr;  // so many are about to be given
    void (*woke)() = nullptr;                   // the pause is over: nothing came for a while on purpose
};
void set_output_hooks(const OutputHooks& hooks);
void between_blocks(void (*what)());  // while nothing is given to the output

// ---- Written down (miles_record.hpp).
bool record(const std::filesystem::path& file, bool voices, std::string* why);
void note(const std::string& words);  // a line in the log, at this moment
struct Statistics {
    uint64_t frames = 0, clipped = 0;  // mixed, and samples of them over full scale
    float peak = 0;                    // before the player's volume
    double seconds = 0;                // the mixing took
};
Statistics finish_record();

// For the tests: `frames` mixed into `out` at once, the clock left aside.
void mix_for_test(float* out, uint32_t frames);

}  // namespace qilin::host::win::mixer
