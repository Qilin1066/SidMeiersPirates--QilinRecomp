#pragma once

#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>

namespace pirates::smoke {

struct Fsr3PixelOffset {
    float x;
    float y;
};

struct Fsr3ClipPosition {
    float x;
    float y;
    float w;
};

enum class Fsr3ViewportY { positive_height, negative_height };

namespace fsr3_detail {

inline double radical_inverse(std::uint64_t index, std::uint32_t base) noexcept {
    const double inverse_base = 1.0 / base;
    double scale = inverse_base;
    double offset = 0.0;
    while (index != 0) {
        offset += static_cast<double>(index % base) * scale;
        index /= base;
        scale *= inverse_base;
    }
    return offset;
}

inline bool valid_clip(Fsr3ClipPosition clip) noexcept {
    return std::isfinite(clip.x) && std::isfinite(clip.y) && std::isfinite(clip.w) && clip.w > 0.f;
}

} // namespace fsr3_detail

// FSR's centered Halton (2, 3) sequence in render pixels. The first frame uses sample one.
inline std::optional<Fsr3PixelOffset> fsr3_jitter(std::uint64_t frame_index, std::uint32_t render_width,
                                                std::uint32_t output_width) noexcept {
    if (render_width == 0 || output_width < render_width) {
        return std::nullopt;
    }
    const double ratio = static_cast<double>(output_width) / render_width;
    const double phases = 8.0 * ratio * ratio;
    if (phases > std::numeric_limits<std::int32_t>::max()) {
        return std::nullopt;
    }
    const auto sample = frame_index % static_cast<std::uint32_t>(phases) + 1;
    return Fsr3PixelOffset{
        static_cast<float>(fsr3_detail::radical_inverse(sample, 2) - 0.5),
        static_cast<float>(fsr3_detail::radical_inverse(sample, 3) - 0.5),
    };
}

// Both clips come from unjittered projections of the same point. Invalid history,
// points behind the eye, and unrepresentable motion have no valid reprojection.
inline std::optional<Fsr3PixelOffset> fsr3_motion_pixels(
    Fsr3ClipPosition current_unjittered_clip, Fsr3ClipPosition previous_unjittered_clip,
    std::uint32_t width, std::uint32_t height, bool history_valid,
    Fsr3ViewportY viewport_y = Fsr3ViewportY::positive_height) noexcept {
    if (!history_valid || width == 0 || height == 0 ||
        !fsr3_detail::valid_clip(current_unjittered_clip) ||
        !fsr3_detail::valid_clip(previous_unjittered_clip)) {
        return std::nullopt;
    }

    const auto& current = current_unjittered_clip;
    const auto& previous = previous_unjittered_clip;
    const double dx = (static_cast<double>(previous.x) / previous.w -
                       static_cast<double>(current.x) / current.w) * width * 0.5;
    const double dy = (static_cast<double>(previous.y) / previous.w -
                       static_cast<double>(current.y) / current.w) * height * 0.5;
    if (std::abs(dx) > std::numeric_limits<float>::max() ||
        std::abs(dy) > std::numeric_limits<float>::max()) {
        return std::nullopt;
    }
    return Fsr3PixelOffset{static_cast<float>(dx),
                          static_cast<float>(viewport_y == Fsr3ViewportY::positive_height ? dy : -dy)};
}

} // namespace pirates::smoke
