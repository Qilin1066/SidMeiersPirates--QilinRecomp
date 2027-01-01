// FLAC files (RFC 9639) a player gives the game in place of its own music. Written from the standard; no other decoder's
// code is in it. Blocks of one size, 8 to 24 bits, one or two channels: what every encoder makes by itself.
//
// A file is looked through once for where its frames are; they are decoded as they are played, each by itself.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace qilin::audio {

struct FlacFile {
    std::vector<uint32_t> frames;  // where each begins
    uint32_t rate = 0, channels = 0, bits = 0;
    uint32_t block = 0;    // samples a frame gives a channel, but for the last
    uint32_t samples = 0;  // in all
};
// False, with the reason, for what isn't a FLAC file, or one of another kind.
bool read_flac(std::span<const uint8_t> file, FlacFile* out, std::string* why);
// Frame n as left and right by turns, in 16 bits (a mono file's twice): `block` of each, silence where a damaged one
// or the last has none.
void decode_flac(const FlacFile& flac, std::span<const uint8_t> file, uint32_t n, int16_t* out);

}  // namespace qilin::audio
