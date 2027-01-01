// A body whose corners the game works out anew at each step (bent by its bones), on its way from one step to the next
// (between.hpp).
//
// Its corners and the matrix they stand in both change, and what the one does the other may take back: a sabre's frame
// swings round while its corners go the other way. Mixed each by itself they threw it across the picture. So the step
// before is carried into the last one's matrix first. What is common to all corners is then one turn and one move, made
// at an even pace; the rest, the bending, goes straight. (Straight alone, a sabre would shrink halfway through a stroke.)
#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <optional>

namespace qilin::host::body_way {

using Mat = std::array<double, 16>;  // for row vectors, as in turning.hpp
using Point = std::array<double, 3>;
using Floats = std::array<float, 3>;

inline constexpr double kBends = 0.4;    // of its size a body bends in one step at most; further it is another one
inline constexpr double kLargest = 2.1;  // radians: a wider turn in one step could have been the other way round

// The inverse of a matrix whose last column is 0 0 0 1.
inline bool invert(const Mat& m, Mat& out) {
    const double a = m[5] * m[10] - m[6] * m[9], b = m[6] * m[8] - m[4] * m[10], c = m[4] * m[9] - m[5] * m[8];
    const double det = m[0] * a + m[1] * b + m[2] * c;
    const double size = std::hypot(m[0], m[1], m[2]) * std::hypot(m[4], m[5], m[6]) * std::hypot(m[8], m[9], m[10]);
    if (!(std::abs(det) > 1e-6 * size) || !(size > 0)) return false;
    out = {a / det, (m[2] * m[9] - m[1] * m[10]) / det, (m[1] * m[6] - m[2] * m[5]) / det, 0,
           b / det, (m[0] * m[10] - m[2] * m[8]) / det, (m[2] * m[4] - m[0] * m[6]) / det, 0,
           c / det, (m[1] * m[8] - m[0] * m[9]) / det, (m[0] * m[5] - m[1] * m[4]) / det, 0, 0, 0, 0, 1};
    for (size_t k = 0; k < 3; ++k) out[12 + k] = -(m[12] * out[k] + m[13] * out[4 + k] + m[14] * out[8 + k]);
    return true;
}

// Column vectors: r[row][column].
using Turn = std::array<Point, 3>;
inline Point turned(const Turn& r, const Point& p) {
    return {r[0][0] * p[0] + r[0][1] * p[1] + r[0][2] * p[2], r[1][0] * p[0] + r[1][1] * p[1] + r[1][2] * p[2],
            r[2][0] * p[0] + r[2][1] * p[1] + r[2][2] * p[2]};
}
inline Point turned_back(const Turn& r, const Point& p) {
    return {r[0][0] * p[0] + r[1][0] * p[1] + r[2][0] * p[2], r[0][1] * p[0] + r[1][1] * p[1] + r[2][1] * p[2],
            r[0][2] * p[0] + r[1][2] * p[1] + r[2][2] * p[2]};
}
inline Turn turn(const Point& axis, double angle) {
    const auto [x, y, z] = axis;
    const double s = std::sin(angle), c = std::cos(angle), v = 1 - c;
    return {{{c + x * x * v, x * y * v - z * s, x * z * v + y * s},
             {x * y * v + z * s, c + y * y * v, y * z * v - x * s},
             {x * z * v - y * s, y * z * v + x * s, c + z * z * v}}};
}

struct Fit {
    Mat carry{};                     // from the step before's corners into the last one's matrix
    Point middle_before{}, middle{};  // there
    Point axis{0, 0, 1};
    double angle = 0;

    // At a part of the way.
    struct At {
        Mat carry;
        Point middle_before, middle, now;
        Turn whole, some;
        double part;

        Point between(const Point& a, const Point& b) const {
            const Point back = turned_back(whole, b);
            return turned(some, {a[0] + (back[0] - a[0]) * part, a[1] + (back[1] - a[1]) * part, a[2] + (back[2] - a[2]) * part});
        }
        Point place(const Floats& was, const Floats& is) const {
            const Point a = carried(carry, was, 1);
            const Point p = between({a[0] - middle_before[0], a[1] - middle_before[1], a[2] - middle_before[2]},
                                    {double(is[0]) - middle[0], double(is[1]) - middle[1], double(is[2]) - middle[2]});
            return {p[0] + now[0], p[1] + now[1], p[2] + now[2]};
        }
        Point direction(const Floats& was, const Floats& is) const { return between(carried(carry, was, 0), {double(is[0]), double(is[1]), double(is[2])}); }
    };
    At at(double part) const {
        At r{carry, middle_before, middle, {}, turn(axis, angle), turn(axis, angle * part), part};
        for (size_t k = 0; k < 3; ++k) r.now[k] = middle_before[k] + (middle[k] - middle_before[k]) * part;
        return r;
    }
    static Point carried(const Mat& m, const Floats& p, double w) {
        Point r{};
        for (size_t k = 0; k < 3; ++k) r[k] = double(p[0]) * m[k] + double(p[1]) * m[4 + k] + double(p[2]) * m[8 + k] + w * m[12 + k];
        return r;
    }
};

// Of `count` corners, was(k) and is(k) their places in both steps. None: it is another body, or bends too far.
template <typename Was, typename Is>
std::optional<Fit> fit(size_t count, const Mat& carry, const Was& was, const Is& is) {
    if (!count) return std::nullopt;
    Fit f;
    f.carry = carry;
    const auto last = [&](size_t k) {
        const Floats p = is(k);
        return Point{double(p[0]), double(p[1]), double(p[2])};
    };
    for (size_t k = 0; k < count; ++k) {
        const Point a = Fit::carried(carry, was(k), 1), b = last(k);
        for (size_t i = 0; i < 3; ++i) f.middle_before[i] += a[i], f.middle[i] += b[i];
    }
    for (size_t i = 0; i < 3; ++i) f.middle_before[i] /= double(count), f.middle[i] /= double(count);
    double s[3][3] = {}, size = 0;
    for (size_t k = 0; k < count; ++k) {
        const Point a = Fit::carried(carry, was(k), 1), b = last(k);
        double square = 0;
        for (size_t i = 0; i < 3; ++i) {
            const double off = b[i] - f.middle[i];
            square += off * off;
            for (size_t j = 0; j < 3; ++j) s[i][j] += (a[i] - f.middle_before[i]) * (b[j] - f.middle[j]);
        }
        size = std::fmax(size, square);
    }
    size = std::sqrt(size);
    if (!std::isfinite(size) || !std::isfinite(s[0][0] + s[1][1] + s[2][2])) return std::nullopt;
    // The turn that brings them closest (Horn): the largest eigenvector of this matrix, by Jacobi's rotations.
    double n[4][4] = {{s[0][0] + s[1][1] + s[2][2], s[1][2] - s[2][1], s[2][0] - s[0][2], s[0][1] - s[1][0]},
                      {s[1][2] - s[2][1], s[0][0] - s[1][1] - s[2][2], s[0][1] + s[1][0], s[2][0] + s[0][2]},
                      {s[2][0] - s[0][2], s[0][1] + s[1][0], s[1][1] - s[0][0] - s[2][2], s[1][2] + s[2][1]},
                      {s[0][1] - s[1][0], s[2][0] + s[0][2], s[1][2] + s[2][1], s[2][2] - s[0][0] - s[1][1]}};
    double v[4][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}};
    for (int round = 0; round < 12; ++round)
        for (size_t p = 0; p < 3; ++p)
            for (size_t q = p + 1; q < 4; ++q) {
                if (std::abs(n[p][q]) < 1e-300) continue;
                const double theta = (n[q][q] - n[p][p]) / (2 * n[p][q]);
                const double t = (theta < 0 ? -1 : 1) / (std::abs(theta) + std::sqrt(theta * theta + 1)), c = 1 / std::sqrt(t * t + 1), d = t * c;
                for (size_t k = 0; k < 4; ++k) {
                    const double x = n[k][p], y = n[k][q];
                    n[k][p] = c * x - d * y, n[k][q] = d * x + c * y;
                }
                for (size_t k = 0; k < 4; ++k) {
                    const double x = n[p][k], y = n[q][k];
                    n[p][k] = c * x - d * y, n[q][k] = d * x + c * y;
                }
                for (size_t k = 0; k < 4; ++k) {
                    const double x = v[k][p], y = v[k][q];
                    v[k][p] = c * x - d * y, v[k][q] = d * x + c * y;
                }
            }
    size_t best = 0;
    for (size_t k = 1; k < 4; ++k)
        if (n[k][k] > n[best][best]) best = k;
    const double sign = v[0][best] < 0 ? -1 : 1;
    const double w = v[0][best] * sign, x = v[1][best] * sign, y = v[2][best] * sign, z = v[3][best] * sign, sine = std::hypot(x, y, z);
    if (sine > 1e-9) f.axis = {x / sine, y / sine, z / sine}, f.angle = 2 * std::atan2(sine, w);
    if (f.angle > kLargest) return std::nullopt;
    const Turn whole = turn(f.axis, f.angle);
    for (size_t k = 0; k < count; ++k) {
        const Point a = Fit::carried(carry, was(k), 1), b = last(k);
        const Point to = turned(whole, {a[0] - f.middle_before[0], a[1] - f.middle_before[1], a[2] - f.middle_before[2]});
        if (!(std::hypot(to[0] - b[0] + f.middle[0], to[1] - b[1] + f.middle[1], to[2] - b[2] + f.middle[2]) <= 2 * kBends * size + 1e-9)) return std::nullopt;
    }
    return f;
}

}  // namespace qilin::host::body_way
