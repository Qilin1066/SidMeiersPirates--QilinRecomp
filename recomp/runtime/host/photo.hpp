// The photo mode's other camera: what it makes of the numbers a kept draw has for its programs. The game stands still
// and knows nothing of it: its last step, kept as between.hpp keeps it, is drawn again with each of these changed.
//
// Everything is in Direct3D's order, row vectors: a point of the world times the game's view is where its camera sees
// it, and times `turn` where the photo's does; times the game's lens and `lens` it is in the picture.
#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <numbers>
#include <span>

#include "photo_sight.hpp"
#include "scene_motion.hpp"

namespace qilin::host::photo {

using scene_motion::Mat;
using Vec = std::array<double, 3>;

inline Mat product(const Mat& a, const Mat& b) { return scene_motion::mul(a, b); }
inline Mat identity() { return {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}; }
inline Mat wide(const std::array<float, 16>& m) {
    Mat r{};
    for (size_t k = 0; k < 16; ++k) r[k] = double(m[k]);
    return r;
}
inline Mat moved(double x, double y, double z) {
    Mat m = identity();
    m[12] = x, m[13] = y, m[14] = z;
    return m;
}
// Around `axis`, which is as long as 1: with (0, 1, 0), what is ahead (0, 0, 1) goes to the right.
inline Mat turned(const Vec& axis, double angle) {
    const double c = std::cos(angle), s = std::sin(angle), t = 1 - c;
    const auto [x, y, z] = axis;
    return {t * x * x + c,     t * x * y + s * z, t * x * z - s * y, 0, t * x * y - s * z, t * y * y + c,     t * y * z + s * x, 0,
            t * x * z + s * y, t * y * z - s * x, t * z * z + c,     0, 0,                 0,                 0,                 1};
}

// The world's up as the camera sees it: the axis that is most upright in its picture.
inline Vec upright(const Mat& view) {
    Vec best{0, 1, 0};
    double most = 0.1;
    for (const size_t axis : {size_t(1), size_t(2)}) {
        const double sign = view[axis * 4 + 1] < 0 ? -1 : 1;
        const Vec seen{sign * view[axis * 4], sign * view[axis * 4 + 1], sign * view[axis * 4 + 2]};
        const double length = std::hypot(seen[0], seen[1], seen[2]);
        if (!(length > 1e-9)) continue;
        if (const double good = (seen[1] - 2 * std::abs(seen[0])) / length; good > most)
            most = good, best = {seen[0] / length, seen[1] / length, seen[2] / length};
    }
    return best;
}

struct Change {
    Mat turn = identity(), back = identity(), rotation = identity();  // back: turn's inverse; rotation: turn without the way
    Mat lens = identity();
};

// `distance`: to what the scene's camera looks at. `stays`: for a camera that only gives directions, as a sky's: it is
// turned, and doesn't move.
inline Change change(const ui::PhotoSight& s, const Mat& view, const Mat& projection, double distance, bool stays = false) {
    constexpr double kDegree = std::numbers::pi / 180;
    const double ahead = projection[11] < 0 ? -1 : 1;  // (a camera that looks along -z)
    const Vec up = upright(view);
    const Mat around_up = turned(up, -ahead * double(s.turn) * kDegree);
    const Mat tilt = turned({1, 0, 0}, ahead * double(s.tilt) * kDegree), lean = turned({0, 0, 1}, ahead * double(s.lean) * kDegree);
    Change c;
    c.rotation = product(product(around_up, tilt), lean);
    c.turn = c.rotation;
    if (!stays) {
        const Mat way = moved(-double(s.across) * distance, -double(s.up) * distance, -ahead * double(s.ahead) * distance);
        const Mat there = moved(0, 0, ahead * distance), from = moved(0, 0, -ahead * distance);
        c.turn = s.around ? product(product(product(from, c.rotation), there), way) : product(way, c.rotation);
    }
    (void)scene_motion::invert(c.turn, &c.back);
    // clip' = (zoom x + X w, zoom y + Y w, z, w): the middle of the piece goes to the picture's. (y up: the first is the
    // top left one.)
    const double n = s.parts ? s.parts : 1;
    c.lens[0] = c.lens[5] = double(s.zoom) * n;
    c.lens[12] = n - 1 - 2 * double(s.part_x), c.lens[13] = 2 * double(s.part_y) - (n - 1);
    return c;
}

// ---- Registers as the programs have them: a matrix's columns, one each.
inline float float_at(const std::byte* at) {
    float v;
    std::memcpy(&v, at, sizeof v);
    return v;
}
inline void put_float(std::byte* at, double v) {
    const float f = float(v);
    std::memcpy(at, &f, sizeof f);
}
inline void put_columns(std::byte* out, const Mat& m, size_t columns) {
    for (size_t c = 0; c < columns; ++c)
        for (size_t r = 0; r < 4; ++r) put_float(out + (c * 4 + r) * 4, m[r * 4 + c]);
}
inline Mat from_columns(const std::byte* from, size_t columns) {
    Mat m = identity();
    for (size_t c = 0; c < columns; ++c)
        for (size_t r = 0; r < 4; ++r) m[r * 4 + c] = double(float_at(from + (c * 4 + r) * 4));
    return m;
}
// The normals' matrix, whose last row and column say nothing.
inline void turn_normals(std::byte* at, const Change& c) {
    Mat m = from_columns(at, 3);
    for (const size_t k : {size_t(3), size_t(7), size_t(11), size_t(12), size_t(13), size_t(14)}) m[k] = 0;
    m = product(m, c.rotation);
    for (size_t column = 0; column < 3; ++column)
        for (size_t row = 0; row < 3; ++row) put_float(at + (column * 4 + row) * 4, m[row * 4 + column]);
}
// A light's place or direction, three numbers as the camera sees them.
inline void turn_point(std::byte* at, const Mat& by, bool place) {
    Vec v{};
    for (size_t k = 0; k < 3; ++k) v[k] = double(float_at(at + k * 4));
    for (size_t k = 0; k < 3; ++k) put_float(at + k * 4, v[0] * by[k] + v[1] * by[4 + k] + v[2] * by[8 + k] + (place ? by[12 + k] : 0));
}
// A plane as the camera sees it: `back` takes the photo's places to the game's.
inline void turn_plane(std::byte* at, const Mat& back) {
    std::array<double, 4> p{};
    for (size_t k = 0; k < 4; ++k) p[k] = double(float_at(at + k * 4));
    for (size_t r = 0; r < 4; ++r) put_float(at + r * 4, back[r * 4] * p[0] + back[r * 4 + 1] * p[1] + back[r * 4 + 2] * p[2] + back[r * 4 + 3] * p[3]);
}
// Four registers that take a point of an object to the picture, each a row for a column vector; `carry`: from a place in
// the game's picture to the one in the photo, for column vectors.
inline void carry_rows(std::byte* at, const Mat& carry) {
    Mat m{}, r{};
    for (size_t k = 0; k < 16; ++k) m[k] = double(float_at(at + k * 4));
    r = product(carry, m);
    for (size_t k = 0; k < 16; ++k) put_float(at + k * 4, r[k]);
}

}  // namespace qilin::host::photo
