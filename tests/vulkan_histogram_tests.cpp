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
constexpr std::array reference{
    Rectangle{8, 8, 252, 108, {4, 5, 7, 255}},
    Rectangle{16, 99, 244, 100, {89, 102, 122, 255}},
    Rectangle{16, 15, 29, 99, {26, 209, 163, 255}},
    Rectangle{86, 57, 99, 99, {237, 156, 38, 255}},
    Rectangle{184, 78, 197, 99, {227, 59, 59, 255}},
};

Pixel reference_pixel(unsigned x, unsigned y, bool histogram) {
    auto color = background;
    if (histogram) {
        for (const auto& rect : reference) {
            if (x >= rect.left && x < rect.right && y >= rect.top && y < rect.bottom) {
                color = rect.color;
            }
        }
    }
    return color;
}

void check_pixels(const pirates::smoke::ReplayFrame& frame, bool histogram) {
    if (frame.width != 280 || frame.height != 128 || frame.rgba.size() != 280 * 128 * 4) {
        throw std::runtime_error("Unexpected histogram image dimensions");
    }
    for (unsigned y = 0; y < frame.height; ++y) {
        for (unsigned x = 0; x < frame.width; ++x) {
            const auto expected = reference_pixel(x, y, histogram);
            const auto* actual = frame.rgba.data() + (y * frame.width + x) * 4u;
            const bool matches = std::equal(expected.begin(), expected.end(), actual,
                [](std::uint8_t want, std::uint8_t got) {
                    return std::abs(static_cast<int>(want) - static_cast<int>(got)) <= 1;
                });
            if (!matches) {
                std::fprintf(stderr, "Histogram %s pixel (%u,%u): expected (%u,%u,%u,%u), got (%u,%u,%u,%u)\n",
                             histogram ? "enabled" : "empty", x, y,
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
        check_pixels(pirates::smoke::capture_frame_histogram(bins), true);
        check_pixels(pirates::smoke::capture_frame_histogram({}), false);
        std::puts("PASS: all 71,680 pixels matched the histogram and empty references");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
