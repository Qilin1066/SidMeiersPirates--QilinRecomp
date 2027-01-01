// What is done to a photo once the picture is drawn (menu_photo.inc): cut to a shape, darker at the corners, a frame,
// a line of writing. All of it lies within the picture, so that the menu can show it over the window as it will be.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "present.hpp"

namespace qilin::ui {

struct PhotoDress {
    enum class Shape : uint8_t { Whole, Wide, Cinema, Print, Old, Square, Portrait, Phone };
    enum class Frame : uint8_t { None, White, Black, Postcard, Parchment, Bars };
    static constexpr int kShapes = 8, kFrames = 6;
    Shape shape = Shape::Whole;
    Frame frame = Frame::None;
    uint32_t corners = 0;  // how much darker, in percent
    bool operator==(const PhotoDress&) const = default;
};
struct PhotoBox {
    float left = 0, top = 0, right = 1, bottom = 1;
    float width() const { return right - left; }
    float height() const { return bottom - top; }
};
using PhotoColour = std::array<uint8_t, 3>;

inline float photo_shape(PhotoDress::Shape shape, float whole) {
    constexpr std::array<float, PhotoDress::kShapes> kAll = {0, 16.0f / 9, 21.0f / 9, 3.0f / 2, 4.0f / 3, 1, 4.0f / 5, 9.0f / 16};
    const float asked = kAll[size_t(shape)];
    return asked > 0 ? asked : whole;
}
// The part of a picture that the photo keeps: its middle, as large as its shape can be.
inline PhotoBox photo_cut(PhotoDress::Shape shape, float width, float height) {
    const float asked = photo_shape(shape, width / height), w = std::min(width, height * asked), h = std::min(height, width / asked);
    return {(width - w) / 2, (height - h) / 2, (width + w) / 2, (height + h) / 2};
}
// The frame's four sides, and a thin line inside it.
struct PhotoFrame {
    PhotoBox inner;  // what the frame leaves free
    PhotoColour colour{};
    float line = 0;  // how far inside the sheet's rim a thin line goes round; 0: none
    PhotoColour line_colour{};
    bool writes = false;  // the lower side has room for the writing
};
inline PhotoFrame photo_frame(PhotoDress::Frame frame, const PhotoBox& cut) {
    using Frame = PhotoDress::Frame;
    const float unit = std::min(cut.width(), cut.height()) / 100;
    const auto sides = [&](float side, float foot) { return PhotoBox{cut.left + side * unit, cut.top + side * unit, cut.right - side * unit, cut.bottom - foot * unit}; };
    switch (frame) {
    case Frame::White: return {sides(3, 3), {250, 249, 246}, 0, {}, false};
    case Frame::Black: return {sides(3, 3), {16, 15, 14}, 0, {}, false};
    case Frame::Postcard: return {sides(4, 11), {250, 249, 246}, 0, {}, true};
    case Frame::Parchment: return {sides(5, 11), {226, 205, 160}, 1.8f * unit, {120, 84, 46}, true};
    case Frame::Bars: {  // black above and below, for a picture 2.39 times as wide as high
        const float h = std::min(cut.height(), cut.width() / 2.39f), bar = (cut.height() - h) / 2;
        return {{cut.left, cut.top + bar, cut.right, cut.bottom - bar}, {0, 0, 0}, 0, {}, bar > 5 * unit};
    }
    case Frame::None: break;
    }
    return {cut, {}, 0, {}, false};
}
// How much of its light a place keeps, in parts of the way from the middle to a corner.
inline float photo_light(uint32_t corners, float across, float down) {
    const float r = std::min((across * across + down * down) / 2, 1.0f);
    return 1 - float(corners) / 100 * r * r * (3 - 2 * r);
}

// The writing: its size and where it stands. In the frame's foot in the middle, else over the picture at the lower left.
struct PhotoWriting {
    float size = 0, x = 0, y = 0;  // y: its upper edge
    bool middle = false;
    PhotoColour colour{255, 255, 255};
    bool shadow = true;
};
inline PhotoWriting photo_writing(const PhotoFrame& frame, const PhotoBox& cut) {
    const float unit = std::min(cut.width(), cut.height()) / 100;
    PhotoWriting w;
    w.size = 3.6f * unit;
    if (frame.writes) {
        w.middle = true, w.shadow = false, w.x = (cut.left + cut.right) / 2, w.y = (frame.inner.bottom + cut.bottom - w.size) / 2;
        if (frame.colour[0] < 100) w.colour = {235, 232, 225};
        else w.colour = {58, 44, 30};
    } else {
        w.x = frame.inner.left + 3 * unit, w.y = frame.inner.bottom - 3 * unit - w.size;
    }
    return w;
}

inline void dress_photo(gfx::Image& picture, const PhotoDress& dress) {
    if (!picture.width || !picture.height || picture.rgba.size() != size_t(picture.width) * picture.height * 4) return;
    const PhotoBox cut = photo_cut(dress.shape, float(picture.width), float(picture.height));
    const uint32_t left = uint32_t(std::lround(cut.left)), top = uint32_t(std::lround(cut.top));
    const uint32_t w = std::clamp(uint32_t(std::lround(cut.width())), 1u, picture.width - left), h = std::clamp(uint32_t(std::lround(cut.height())), 1u, picture.height - top);
    for (uint32_t y = 0; y < h && (w != picture.width || h != picture.height); ++y)  // (each row goes up, or stays)
        std::copy_n(picture.rgba.begin() + std::ptrdiff_t((size_t(top + y) * picture.width + left) * 4), size_t(w) * 4, picture.rgba.begin() + std::ptrdiff_t(size_t(y) * w * 4));
    picture.width = w, picture.height = h;
    picture.rgba.resize(size_t(w) * h * 4);

    const PhotoBox whole{0, 0, float(w), float(h)};
    const PhotoFrame frame = photo_frame(dress.frame, whole);
    const auto put = [](uint8_t* p, const PhotoColour& c) { p[0] = c[0], p[1] = c[1], p[2] = c[2]; };
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* const row = picture.rgba.data() + size_t(y) * w * 4;
        const float py = float(y) + 0.5f, down = py / float(h) * 2 - 1;
        const bool outside = py < frame.inner.top || py > frame.inner.bottom;
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t* const p = row + size_t(x) * 4;
            const float px = float(x) + 0.5f;
            if (dress.frame != PhotoDress::Frame::None && (outside || px < frame.inner.left || px > frame.inner.right)) {
                put(p, frame.colour);
                if (frame.line > 0) {
                    const float in = std::min({px, py, float(w) - px, float(h) - py}) - frame.line;
                    if (in >= 0 && in < std::max(frame.line / 8, 1.0f)) put(p, frame.line_colour);
                }
            } else if (dress.corners) {
                const float light = photo_light(dress.corners, px / float(w) * 2 - 1, down);
                for (size_t k = 0; k < 3; ++k) p[k] = uint8_t(float(p[k]) * light + 0.5f);
            }
        }
    }
}

// The picture smaller, each pixel what its part of it is on the whole, to fit into most_w x most_h; never larger.
inline gfx::Image shrunk(const gfx::Image& from, uint32_t most_w, uint32_t most_h) {
    if (!from.width || !from.height) return {};
    const double by = std::min({1.0, double(most_w) / from.width, double(most_h) / from.height});
    gfx::Image to;
    to.width = std::max(uint32_t(from.width * by), 1u), to.height = std::max(uint32_t(from.height * by), 1u);
    to.rgba.resize(size_t(to.width) * to.height * 4);
    for (uint32_t y = 0; y < to.height; ++y) {
        const uint32_t y0 = uint32_t(uint64_t(y) * from.height / to.height), y1 = std::max(uint32_t(uint64_t(y + 1) * from.height / to.height), y0 + 1);
        for (uint32_t x = 0; x < to.width; ++x) {
            const uint32_t x0 = uint32_t(uint64_t(x) * from.width / to.width), x1 = std::max(uint32_t(uint64_t(x + 1) * from.width / to.width), x0 + 1);
            std::array<uint64_t, 3> sum{};
            for (uint32_t v = y0; v < y1; ++v)
                for (uint32_t u = x0; u < x1; ++u)
                    for (size_t k = 0; k < 3; ++k) sum[k] += from.rgba[(size_t(v) * from.width + u) * 4 + k];
            const uint64_t count = uint64_t(y1 - y0) * (x1 - x0);
            uint8_t* const p = to.rgba.data() + (size_t(y) * to.width + x) * 4;
            for (size_t k = 0; k < 3; ++k) p[k] = uint8_t((sum[k] + count / 2) / count);
            p[3] = 255;
        }
    }
    return to;
}

// A letter's picture laid over the photo: how much of each pixel it covers, 0 to 255.
inline void print_letter(gfx::Image& picture, std::span<const uint8_t> cover, uint32_t width, uint32_t height, float left, float top, const PhotoColour& colour) {
    const int32_t x0 = int32_t(std::lround(left)), y0 = int32_t(std::lround(top));
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) {
            const int32_t at_x = x0 + int32_t(x), at_y = y0 + int32_t(y);
            const uint32_t a = cover[size_t(y) * width + x];
            if (!a || at_x < 0 || at_y < 0 || at_x >= int32_t(picture.width) || at_y >= int32_t(picture.height)) continue;
            uint8_t* const p = picture.rgba.data() + (size_t(at_y) * picture.width + size_t(at_x)) * 4;
            for (size_t k = 0; k < 3; ++k) p[k] = uint8_t((p[k] * (255 - a) + colour[k] * a + 127) / 255);
        }
}

// The looks to choose from: the picture's own colours, changed for the photo alone.
struct PhotoLook {
    const char* name = "";
    int32_t brightness = 100, contrast = 100, saturation = 100, warmth = 0, sepia = 0;  // as the menu's own, in percent
    bool operator==(const PhotoLook& o) const {
        return brightness == o.brightness && contrast == o.contrast && saturation == o.saturation && warmth == o.warmth && sepia == o.sepia;
    }
};
inline constexpr std::array<PhotoLook, 8> kPhotoLooks = {{
    {"As it is"},
    {"Bright day", 108, 106, 118, 8, 0},
    {"Evening sun", 98, 108, 112, 55, 8},
    {"Cold morning", 104, 96, 82, -45, 0},
    {"Moonlight", 78, 112, 45, -70, 0},
    {"Old print", 102, 92, 40, 20, 75},
    {"Black and white", 102, 115, 0, 0, 0},
    {"Faded colours", 108, 82, 65, 12, 10},
}};

}  // namespace qilin::ui
