#include "vulkan_replay_capture.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>

namespace {

using Pixel = std::array<std::uint8_t, 4>;

struct Rectangle {
    unsigned left;
    unsigned top;
    unsigned right;
    unsigned bottom;
    Pixel color;
};

constexpr Pixel background{64, 128, 191, 255};
constexpr Pixel translucent_background{64, 128, 191, 128};
constexpr std::array reference{
    Rectangle{8, 8, 252, 108, {4, 5, 7, 255}},
    Rectangle{16, 99, 244, 100, {89, 102, 122, 255}},
    Rectangle{16, 15, 29, 99, {26, 209, 163, 255}},
    Rectangle{86, 57, 99, 99, {237, 156, 38, 255}},
    Rectangle{184, 78, 197, 99, {227, 59, 59, 255}},
};

Pixel reference_pixel(unsigned x, unsigned y, bool histogram, Pixel clear) {
    auto color = clear;
    if (histogram) {
        for (const auto& rect : reference) {
            if (x >= rect.left && x < rect.right && y >= rect.top && y < rect.bottom) {
                color = rect.color;
            }
        }
    }
    return color;
}

Pixel linear_reference_pixel(unsigned x, unsigned y) {
    if (x < 12 || x >= 556 || y < 6 || y >= 246) {
        return {191, 64, 128, 64};
    }

    // The source rectangle begins at (4,4). With 2x scaling, destination pixel
    // centers land one quarter or three quarters of the way between source centers.
    const auto quarter_x = 15u + 2u * (x - 12);
    const auto quarter_y = 15u + 2u * (y - 6);
    const auto src_x = quarter_x / 4;
    const auto src_y = quarter_y / 4;
    const auto wx = quarter_x % 4;
    const auto wy = quarter_y % 4;
    const auto tl = reference_pixel(src_x, src_y, true, translucent_background);
    const auto tr = reference_pixel(src_x + 1, src_y, true, translucent_background);
    const auto bl = reference_pixel(src_x, src_y + 1, true, translucent_background);
    const auto br = reference_pixel(src_x + 1, src_y + 1, true, translucent_background);
    Pixel output{};
    for (std::size_t channel = 0; channel < output.size(); ++channel) {
        const auto left = (4 - wy) * tl[channel] + wy * bl[channel];
        const auto right = (4 - wy) * tr[channel] + wy * br[channel];
        output[channel] = static_cast<std::uint8_t>(((4 - wx) * left + wx * right + 8) / 16);
    }
    return output;
}

void check_pixels(const pirates::smoke::ReplayFrame& frame, const char* name, unsigned width, unsigned height,
                  const auto& expected_pixel, int tolerance = 1) {
    if (frame.width != width || frame.height != height || frame.rgba.size() != width * height * 4u) {
        throw std::runtime_error("Unexpected histogram image dimensions");
    }
    for (unsigned y = 0; y < frame.height; ++y) {
        for (unsigned x = 0; x < frame.width; ++x) {
            const auto expected = expected_pixel(x, y);
            const auto* actual = frame.rgba.data() + (y * frame.width + x) * 4u;
            const bool matches = std::equal(expected.begin(), expected.end(), actual,
                [tolerance](std::uint8_t want, std::uint8_t got) {
                    return std::abs(static_cast<int>(want) - static_cast<int>(got)) <= tolerance;
                });
            if (!matches) {
                std::fprintf(stderr, "Histogram %s, pixel (%u,%u): expected (%u,%u,%u,%u), got (%u,%u,%u,%u)\n",
                             name, x, y,
                             static_cast<unsigned>(expected[0]), static_cast<unsigned>(expected[1]),
                             static_cast<unsigned>(expected[2]), static_cast<unsigned>(expected[3]),
                             static_cast<unsigned>(actual[0]), static_cast<unsigned>(actual[1]),
                             static_cast<unsigned>(actual[2]), static_cast<unsigned>(actual[3]));
                throw std::runtime_error("Histogram pixels differ from the reference");
            }
        }
    }
}

} // namespace

int main() {
    try {
        const std::array<std::uint32_t, 16> bins{8, 0, 0, 0, 0, 4, 0, 0, 0, 0, 0, 0, 2};
        check_pixels(pirates::smoke::capture_frame_histogram(bins), "colored", 280, 128,
                     [](unsigned x, unsigned y) { return reference_pixel(x, y, true, background); });
        check_pixels(pirates::smoke::capture_frame_histogram({}), "empty", 280, 128,
                     [](unsigned, unsigned) { return background; });
        std::puts("PASS: all 71,680 pixels matched the histogram and empty references");
        check_pixels(pirates::smoke::capture_scaled_histogram(bins), "nearest blit", 560, 256,
                     [](unsigned x, unsigned y) { return reference_pixel(x / 2, y / 2, true, translucent_background); });
        std::puts("PASS: 143,360 RGBA pixels matched the 2x nearest BGRA blit reference");
        check_pixels(pirates::smoke::capture_linear_histogram(bins), "linear subrectangle blit", 560, 256,
                     linear_reference_pixel, 2);
        std::puts("PASS: 143,360 RGBA pixels matched the linear blit and preserved border reference");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
