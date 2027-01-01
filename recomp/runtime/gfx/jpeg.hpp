// JPEG files of our own: for screenshots, and for the pictures of a film (host/film.hpp). Baseline, with the tables the
// standard gives as examples (ITU T.81, annex K), colours at half the size from a quality of 90 down.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qilin::gfx {

// `rgba`: width x height x 4 bytes, without padding; the fourth of each is not looked at. quality: 1 to 100.
std::string jpeg(const uint8_t* rgba, uint32_t width, uint32_t height, uint32_t quality);
// The pixels of a baseline JPEG file. False: it is none, damaged,
// or of a kind other programs make that isn't read here.
bool jpeg_pixels(std::string_view file, uint32_t& width, uint32_t& height, std::vector<uint8_t>& rgba);

}  // namespace qilin::gfx
