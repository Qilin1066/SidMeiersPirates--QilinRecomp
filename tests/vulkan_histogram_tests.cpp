#include "vulkan_color_blit.hpp"
#include "vulkan_replay_capture.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <type_traits>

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
constexpr Pixel destination_clear{191, 64, 128, 64};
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

Pixel interpolate_source(unsigned subpixel_x, unsigned subpixel_y, unsigned precision = 4) {
    const auto src_x = subpixel_x / precision;
    const auto src_y = subpixel_y / precision;
    const auto wx = subpixel_x % precision;
    const auto wy = subpixel_y % precision;
    const auto tl = reference_pixel(src_x, src_y, true, translucent_background);
    const auto tr = reference_pixel(src_x + 1, src_y, true, translucent_background);
    const auto bl = reference_pixel(src_x, src_y + 1, true, translucent_background);
    const auto br = reference_pixel(src_x + 1, src_y + 1, true, translucent_background);
    Pixel output{};
    for (std::size_t channel = 0; channel < output.size(); ++channel) {
        const auto left = (precision - wy) * tl[channel] + wy * bl[channel];
        const auto right = (precision - wy) * tr[channel] + wy * br[channel];
        const auto weight = precision * precision;
        output[channel] = static_cast<std::uint8_t>(((precision - wx) * left + wx * right + weight / 2) / weight);
    }
    return output;
}

Pixel linear_reference_pixel(unsigned x, unsigned y) {
    if (x < 12 || x >= 556 || y < 6 || y >= 246) {
        return destination_clear;
    }
    // Destination centers land on quarter positions between source texel centers.
    return interpolate_source(15u + 2u * (x - 12), 15u + 2u * (y - 6));
}

Pixel clipped_reference_pixel(unsigned x, unsigned y) {
    if (x < 2 || x >= 534 || y < 16) {
        return destination_clear;
    }
    // Use the original unclipped 2x transform and clamp before interpolating at the source edge.
    const auto quarter_x = std::max(0, 2 * static_cast<int>(x) - 5);
    const auto quarter_y = std::max(0, 2 * static_cast<int>(y) - 33);
    return interpolate_source(static_cast<unsigned>(quarter_x), static_cast<unsigned>(quarter_y));
}

Pixel flipped_reference_pixel(unsigned x, unsigned y) {
    if (x >= 522 || y < 20) {
        return destination_clear;
    }
    // Both coordinates decrease by one half texel per output pixel.
    const auto quarter_x = std::max(0, 1041 - 2 * static_cast<int>(x));
    const auto quarter_y = std::min(508, 549 - 2 * static_cast<int>(y));
    return interpolate_source(static_cast<unsigned>(quarter_x), static_cast<unsigned>(quarter_y));
}

Pixel fractional_reference_pixel(unsigned x, unsigned y) {
    if (x >= 537 || y < 6 || y >= 246) {
        return destination_clear;
    }
    // The nominal destination starts at (-7,6). Cropping seven columns leaves the original 2x phase.
    return interpolate_source(29u + 2u * x, 15u + 2u * (y - 6));
}

Pixel padded_reference_pixel(unsigned x, unsigned y) {
    // A center exactly on a leading edge is included. The last edge is exclusive.
    if (x < 9 || x >= 429 || y < 7 || y >= 199) {
        return destination_clear;
    }
    // Invert the requested 3:2 blit at each destination center, then clamp to the original edge texels.
    const auto sx = std::clamp(4 * static_cast<int>(x) - 39, 0, 279 * 6);
    const auto sy = std::clamp(4 * static_cast<int>(y) - 31, 0, 127 * 6);
    return interpolate_source(static_cast<unsigned>(sx), static_cast<unsigned>(sy), 6);
}

Pixel in_place_reference_pixel(unsigned x, unsigned y) {
    if (x < 70 || y < 16) {
        return reference_pixel(x, y, true, translucent_background);
    }
    // Read exclusively from the original image, including where the scaled copy overlaps its source.
    return interpolate_source(15u + 2u * (x - 70), 15u + 2u * (y - 16));
}

void check_blit_geometry() {
    using pirates::smoke::clip_color_blit;
    const auto clipped = clip_color_blit({{-6, -4}, {266, 132}}, {280, 128},
                                         {{-10, 8}, {534, 280}}, {560, 256});
    if (!clipped || clipped->srcOffsets[0] != vk::Offset3D{0, 0, 0} ||
        clipped->srcOffsets[1] != vk::Offset3D{266, 120, 1} ||
        clipped->dstOffsets[0] != vk::Offset3D{2, 16, 0} ||
        clipped->dstOffsets[1] != vk::Offset3D{534, 256, 1}) {
        throw std::runtime_error("Affine clipping changed the source phase or destination coverage");
    }
    const auto flipped = clip_color_blit({{266, -4}, {-6, 132}}, {280, 128},
                                         {{-10, 284}, {534, 12}}, {560, 256});
    if (!flipped || flipped->srcOffsets[0] != vk::Offset3D{261, 10, 0} ||
        flipped->srcOffsets[1] != vk::Offset3D{0, 128, 1} ||
        flipped->dstOffsets[0] != vk::Offset3D{0, 256, 0} ||
        flipped->dstOffsets[1] != vk::Offset3D{522, 20, 1}) {
        throw std::runtime_error("Affine clipping reversed or shifted a flipped axis");
    }
    const auto reversed = clip_color_blit({{10, 12}, {-4, -2}}, {8, 10}, {{20, 24}, {-8, -4}}, {12, 14});
    if (!reversed || reversed->srcOffsets[0] != vk::Offset3D{6, 7, 0} ||
        reversed->srcOffsets[1] != vk::Offset3D{0, 0, 1} ||
        reversed->dstOffsets[0] != vk::Offset3D{12, 14, 0} ||
        reversed->dstOffsets[1] != vk::Offset3D{0, 0, 1}) {
        throw std::runtime_error("Affine clipping shifted jointly reversed axes");
    }
    if (clip_color_blit({{-10, 0}, {10, 10}}, {10, 10}, {{0, 0}, {20, 10}}, {8, 10}) ||
        clip_color_blit({{10, 0}, {-10, 10}}, {10, 10}, {{20, 0}, {0, 10}}, {8, 10}) ||
        clip_color_blit({{0, 0}, {0, 10}}, {10, 10}, {{0, 0}, {10, 10}}, {10, 10}) ||
        clip_color_blit({{0, 0}, {10, 10}}, {10, 10}, {{-1, 20}, {19, 30}}, {20, 10})) {
        throw std::runtime_error("An empty color blit produced a Vulkan region");
    }
    constexpr auto min_offset = std::numeric_limits<std::int32_t>::min();
    constexpr auto max_offset = std::numeric_limits<std::int32_t>::max();
    constexpr pirates::smoke::ColorBlitRect wide{{min_offset, min_offset}, {max_offset, max_offset}};
    constexpr pirates::smoke::ColorBlitRect backward{wide.end, wide.begin};
    const auto large = clip_color_blit(wide, {23, 29}, wide, {17, 19});
    const auto large_reversed = clip_color_blit(backward, {23, 29}, backward, {17, 19});
    if (!large || large->srcOffsets[1] != vk::Offset3D{17, 19, 1} ||
        large->dstOffsets[1] != vk::Offset3D{17, 19, 1} || !large_reversed ||
        large_reversed->srcOffsets[0] != vk::Offset3D{17, 19, 0} ||
        large_reversed->dstOffsets[0] != vk::Offset3D{17, 19, 0}) {
        throw std::runtime_error("Color blit clipping overflowed on distant rectangle endpoints");
    }
    bool fractional_rejected = false;
    try {
        static_cast<void>(clip_color_blit({{0, 0}, {10, 10}}, {10, 10}, {{-1, 0}, {19, 10}}, {20, 10}));
    } catch (const std::invalid_argument&) {
        fractional_rejected = true;
    }
    bool flipped_fraction_rejected = false;
    try {
        static_cast<void>(clip_color_blit({{10, 0}, {0, 10}}, {10, 10}, {{-1, 0}, {19, 10}}, {20, 10}));
    } catch (const std::invalid_argument&) {
        flipped_fraction_rejected = true;
    }
    if (!fractional_rejected || !flipped_fraction_rejected) {
        throw std::runtime_error("A fractional color blit was not rejected before recording");
    }
}

void check_scratch_plan() {
    using pirates::smoke::ColorBlitScratchPlan;
    using pirates::smoke::plan_color_blit;
    if (!std::holds_alternative<vk::ImageBlit2>(
            plan_color_blit({{0, 0}, {4, 4}}, {4, 4}, {{0, 0}, {8, 8}}, {8, 8}, {})) ||
        !std::holds_alternative<std::monostate>(
            plan_color_blit({{0, 0}, {4, 4}}, {4, 4}, {{9, 9}, {17, 17}}, {8, 8}, {}))) {
        throw std::runtime_error("Direct and fully clipped blits unexpectedly require scratch storage");
    }

    const auto plan = plan_color_blit({{0, 0}, {4, 4}}, {4, 4}, {{7, 8}, {-1, 0}}, {6, 6}, {8, 8});
    const auto* scratch = std::get_if<ColorBlitScratchPlan>(&plan);
    if (!scratch || scratch->source_padding || scratch->extent != vk::Extent2D{8, 8} ||
        scratch->blit.srcOffsets[0] != vk::Offset3D{0, 0, 0} ||
        scratch->blit.srcOffsets[1] != vk::Offset3D{4, 4, 1} ||
        scratch->blit.dstOffsets[0] != vk::Offset3D{8, 8, 0} ||
        scratch->blit.dstOffsets[1] != vk::Offset3D{0, 0, 1} ||
        scratch->copy.srcOffset != vk::Offset3D{1, 0, 0} ||
        scratch->copy.dstOffset != vk::Offset3D{0, 0, 0} || scratch->copy.extent != vk::Extent3D{6, 6, 1}) {
        throw std::runtime_error("Fractional scratch blit changed the full transform or copied the wrong crop");
    }
    bool limit_rejected = false;
    try {
        static_cast<void>(plan_color_blit({{0, 0}, {4, 4}}, {4, 4}, {{7, 8}, {-1, 0}}, {6, 6}, {7, 8}));
    } catch (const std::length_error&) {
        limit_rejected = true;
    }
    bool source_rejected = false;
    try {
        static_cast<void>(plan_color_blit({{-1, 0}, {3, 4}}, {4, 4}, {{0, 0}, {7, 8}}, {8, 8}, {8, 8}));
    } catch (const std::invalid_argument&) {
        source_rejected = true;
    }
    if (!limit_rejected || !source_rejected) {
        throw std::runtime_error("Scratch planning accepted an oversized image or unsupported clipped source");
    }
}

void check_padded_plan() {
    using pirates::smoke::ColorBlitScratchPlan;
    using pirates::smoke::plan_color_blit;
    const auto plan = plan_color_blit({{-1, -1}, {281, 129}}, {280, 128},
                                      {{8, 6}, {431, 201}}, {560, 256}, {560, 256}, vk::Extent2D{282, 130});
    const auto* scratch = std::get_if<ColorBlitScratchPlan>(&plan);
    if (!scratch || !scratch->source_padding || scratch->blit.srcOffsets[0] != vk::Offset3D{0, 0, 0} ||
        scratch->blit.srcOffsets[1] != vk::Offset3D{282, 130, 1} ||
        scratch->copy.srcOffset != vk::Offset3D{1, 1, 0} || scratch->copy.dstOffset != vk::Offset3D{9, 7, 0} ||
        scratch->copy.extent != vk::Extent3D{420, 192, 1}) {
        throw std::runtime_error("Padded blit changed the full transform or the half-open pixel-center crop");
    }
    const auto& padding = *scratch->source_padding;
    if (padding.extent != vk::Extent2D{282, 130} || padding.center.dstOffset != vk::Offset3D{1, 1, 0} ||
        padding.center.extent != vk::Extent3D{280, 128, 1} || padding.border_count != 8 ||
        padding.border[7].srcOffsets[0] != vk::Offset3D{279, 127, 0} ||
        padding.border[7].dstOffsets[0] != vk::Offset3D{281, 129, 0}) {
        throw std::runtime_error("Padded blit does not cover the image and replicate its edge texels");
    }
    const auto no_centers = plan_color_blit({{-100, 0}, {100, 1}}, {1, 1}, {{0, 0}, {2, 1}}, {2, 1}, {});
    if (!std::holds_alternative<std::monostate>(no_centers)) {
        throw std::runtime_error("A fractional source crop with no covered centers allocated scratch images");
    }
    bool rejected = false;
    try {
        static_cast<void>(plan_color_blit({{-1, -1}, {281, 129}}, {280, 128},
                                          {{8, 6}, {431, 201}}, {560, 256}, {560, 256}, vk::Extent2D{281, 130}));
    } catch (const std::length_error&) {
        rejected = true;
    }
    if (!rejected) {
        throw std::runtime_error("Padded source exceeded its independent extent limit");
    }
}

template<typename Handle>
Handle fake_handle(std::uintptr_t value) {
    if constexpr (std::is_pointer_v<Handle>) {
        return reinterpret_cast<Handle>(value);
    } else {
        return static_cast<Handle>(value);
    }
}

void check_in_place_recording_contract() {
    using namespace pirates::smoke;
    // Validation and empty-plan handling must complete without a live Vulkan recorder.
    const vk::raii::CommandBuffer no_command{nullptr};
    const vk::Image image{fake_handle<VkImage>(1)};
    if (record_in_place_color_blit(no_command, image, {4, 4}, {}, {}, vk::Filter::eNearest)) {
        throw std::runtime_error("An empty in-place blit required Vulkan commands");
    }
    const auto plan = plan_color_blit({{0, 0}, {4, 4}}, {4, 4}, {{0, 0}, {4, 4}}, {4, 4}, {});
    bool direct_alias_rejected = false;
    try {
        static_cast<void>(record_color_blit(no_command, image, image, {}, plan, vk::Filter::eNearest));
    } catch (const std::invalid_argument&) {
        direct_alias_rejected = true;
    }
    bool snapshot_alias_rejected = false;
    try {
        static_cast<void>(record_in_place_color_blit(no_command, image, {4, 4}, image, plan, vk::Filter::eNearest));
    } catch (const std::invalid_argument&) {
        snapshot_alias_rejected = true;
    }
    if (!direct_alias_rejected || !snapshot_alias_rejected) {
        throw std::runtime_error("An incompatible same-subresource alias reached Vulkan recording");
    }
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
        check_blit_geometry();
        std::puts("PASS: forward and flipped affine blit geometry, empty intersections and fractional rejection");
        check_scratch_plan();
        std::puts("PASS: scratch blit geometry preserves scale, reversal and integer crop");
        check_padded_plan();
        std::puts("PASS: padded blit geometry replicates source edges and covers the half-open center crop");
        check_in_place_recording_contract();
        std::puts("PASS: empty in-place recording and incompatible alias rejection");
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
        check_pixels(pirates::smoke::capture_clipped_histogram(bins), "clipped linear blit", 560, 256,
                     clipped_reference_pixel, 2);
        std::puts("PASS: 143,360 RGBA pixels matched the source/destination-clipped linear blit reference");
        check_pixels(pirates::smoke::capture_flipped_histogram(bins), "flipped clipped linear blit", 560, 256,
                     flipped_reference_pixel, 2);
        std::puts("PASS: 143,360 RGBA pixels matched the flipped, source/destination-clipped linear blit reference");
        check_pixels(pirates::smoke::capture_fractional_histogram(bins), "fractional scratch blit", 560, 256,
                     fractional_reference_pixel, 2);
        std::puts("PASS: 143,360 RGBA pixels matched the phase-preserving fractional scratch blit reference");
        check_pixels(pirates::smoke::capture_padded_histogram(bins), "fractional padded source blit", 560, 256,
                     padded_reference_pixel, 2);
        std::puts("PASS: 143,360 RGBA pixels matched the fractional padded source and half-open crop reference");
        check_pixels(pirates::smoke::capture_in_place_histogram(bins), "overlapping in-place blit", 280, 128,
                     in_place_reference_pixel, 2);
        check_pixels(pirates::smoke::capture_in_place_histogram(bins, true), "fully clipped in-place blit", 280, 128,
                     [](unsigned x, unsigned y) { return reference_pixel(x, y, true, translucent_background); });
        std::puts("PASS: 71,680 RGBA pixels matched the overlapping snapshot and empty in-place references");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
