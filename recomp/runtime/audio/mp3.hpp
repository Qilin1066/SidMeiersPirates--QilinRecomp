// MPEG audio layer III (ISO/IEC 11172-3, 13818-3 and the 2.5 extension to them), for the MP3 files a player gives the
// game in place of its own sounds. Written from the standard; no other decoder's code is in it.
//
// A file is looked through once for where its frames are; they are decoded as they are played. What a decoder gives
// for a frame depends on the few before it: one that starts in the middle takes those first (Mp3File::preroll).
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace qilin::audio {

struct Mp3File {
    std::vector<uint32_t> frames;  // where each begins
    uint32_t rate = 0, channels = 0;
    uint32_t frame_samples = 0;  // that a frame gives a channel: 1152 or 576
    uint32_t skip = 0;           // samples at the start that are the encoder's and the decoder's delay
    uint32_t samples = 0;        // after those
    // Where to begin decoding for frame n to come out whole.
    uint32_t preroll(std::span<const uint8_t> file, uint32_t n) const;
};
// False, with the reason, for what isn't an MP3 file.
bool read_mp3(std::span<const uint8_t> file, Mp3File* out, std::string* why);

class Mp3Decoder {
public:
    // As at a file's start.
    void reset();
    // One frame, as left and right by turns (a mono file's twice): frame_samples of each. A damaged one is silence.
    void decode(std::span<const uint8_t> frame, int16_t* out);

private:
    struct Granule;
    void read_granule(Granule& g, uint32_t channel, uint32_t granule, uint32_t part_end);
    void synthesise(uint32_t channel, const float* lines, int16_t* out);

    std::vector<uint8_t> main_;  // the main data kept from the frames before, and this one's
    uint32_t bit_ = 0;           // read up to, in main_
    std::array<std::array<uint8_t, 39>, 2> factors_{};
    std::array<std::array<float, 576>, 2> overlap_{};
    std::array<std::array<float, 1024>, 2> wave_{};  // the synthesis' V, round and round
    std::array<uint32_t, 2> wave_at_{};
    uint32_t bits(uint32_t n);
};

}  // namespace qilin::audio
