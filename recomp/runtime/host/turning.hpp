// A matrix on its way to another (between.hpp). The mean of two turned axes is shorter than either, and nothing at
// all half a turn apart, so what turns is turned on, and only its size and its place are mixed number by number.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

#include "d3d9_four.hpp"

namespace qilin::host::turning {

using Mat = std::array<double, 16>;  // rows, for row vectors: three axes and the place

inline constexpr double kSmall = 0.9986;   // cosine of 3 degrees: up to there the mean, brought back to its size, will do
inline constexpr double kLargest = -0.5;   // of 120: further in one step no way can be told from another
inline constexpr double kSquare = 0.02;    // the cosine two axes at right angles may have

inline double dot(const double* a, const double* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

// Whether any of its axes has turned by more than a little.
inline bool turns(const Mat& a, const Mat& b) {
    for (size_t i = 0; i < 12; i += 4) {
        const double *const p = a.data() + i, *const q = b.data() + i;
        if (dot(p, q) < kSmall * std::sqrt(dot(p, p) * dot(q, q))) return true;
    }
    return false;
}

// From a to b. The shortest way round, at an even pace; after a turn of more than 120 degrees as b stands, in the
// place between: it goes on with what it is held by. What doesn't depend on how far along is worked out once, for all
// the places between the same two.
class Way {
public:
    Way(const Mat& a, const Mat& b) : a_(a), b_(b) {
        bool little = true, whole = true;
        for (size_t i = 0; i < 3; ++i) {
            const double *const p = a.data() + i * 4, *const q = b.data() + i * 4;
            was_[i] = std::sqrt(dot(p, p)), is_[i] = std::sqrt(dot(q, q));
            whole = whole && was_[i] > 1e-12 && is_[i] > 1e-12;
            little = little && dot(p, q) >= kSmall * was_[i] * is_[i];
        }
        if (little || !whole) return;
        // Axes at right angles in both: one turn takes the first to the second.
        for (size_t i = 0; i < 3; ++i) {
            const size_t j = (i + 1) % 3;
            if (std::abs(dot(a.data() + i * 4, a.data() + j * 4)) > kSquare * was_[i] * was_[j] ||
                std::abs(dot(b.data() + i * 4, b.data() + j * 4)) > kSquare * is_[i] * is_[j]) {
                for (size_t k = 0; k < 3; ++k)
                    if (dot(a.data() + k * 4, b.data() + k * 4) < 0) kind_ = Kind::Stands;
                return;
            }
        }
        std::array<std::array<double, 3>, 3> turn{};
        for (size_t j = 0; j < 3; ++j)
            for (size_t k = 0; k < 3; ++k)
                for (size_t i = 0; i < 3; ++i) turn[j][k] += a[i * 4 + j] / was_[i] * b[i * 4 + k] / is_[i];
        const double determinant = turn[0][0] * (turn[1][1] * turn[2][2] - turn[1][2] * turn[2][1]) -
                                   turn[0][1] * (turn[1][0] * turn[2][2] - turn[1][2] * turn[2][0]) +
                                   turn[0][2] * (turn[1][0] * turn[2][1] - turn[1][1] * turn[2][0]);
        const double cosine = (turn[0][0] + turn[1][1] + turn[2][2] - 1) / 2;
        if (determinant < 0 || cosine < kLargest) {  // (a mirror image is never on the way)
            kind_ = Kind::Stands;
            return;
        }
        angle_ = std::acos(std::min(cosine, 1.0));
        const double sine = std::sin(angle_);
        if (sine < 1e-6) return;
        kind_ = Kind::Turns;
        axis_ = {(turn[2][1] - turn[1][2]) / (2 * sine), (turn[0][2] - turn[2][0]) / (2 * sine),
                 (turn[1][0] - turn[0][1]) / (2 * sine)};
    }

    // What it turns has its middle here, by its own measure: that goes straight on, however it turns. (A hand or a hat
    // modelled far from where its matrix has its place swung out by far on the way.)
    void about(const std::array<double, 3>& middle) { middle_ = middle; }

    Mat at(double part) const {
        Mat r = turned(part);
        for (size_t k = 0; k < 3; ++k) {
            double off = 0;
            for (size_t i = 0; i < 3; ++i) off += middle_[i] * (a_[i * 4 + k] + (b_[i * 4 + k] - a_[i * 4 + k]) * part - r[i * 4 + k]);
            r[12 + k] += off;
        }
        return r;
    }

private:
    Mat turned(double part) const {
        Mat r;
        pirates::d3d9::four::mix(a_.data(), b_.data(), part, r.data());
        std::array<double, 3> size;
        for (size_t i = 0; i < 3; ++i) size[i] = std::max(was_[i] + (is_[i] - was_[i]) * part, 0.0);
        if (kind_ == Kind::Mean) {
            for (size_t i = 0; i < 3; ++i) {
                const double has = std::sqrt(dot(r.data() + i * 4, r.data() + i * 4));
                if (has > 1e-12)
                    for (size_t k = 0; k < 3; ++k) r[i * 4 + k] *= size[i] / has;
            }
            return r;
        }
        if (kind_ == Kind::Stands) {
            for (size_t i = 0; i < 3; ++i)
                for (size_t k = 0; k < 3; ++k) r[i * 4 + k] = b_[i * 4 + k] * (size[i] / is_[i]);
            return r;
        }
        // A part of that turn about its own axis.
        const auto [x, y, z] = axis_;
        const double s = std::sin(angle_ * part), c = std::cos(angle_ * part), v = 1 - c;
        const std::array<std::array<double, 3>, 3> turn{{{c + x * x * v, x * y * v - z * s, x * z * v + y * s},
                                                         {x * y * v + z * s, c + y * y * v, y * z * v - x * s},
                                                         {x * z * v - y * s, y * z * v + x * s, c + z * z * v}}};
        for (size_t i = 0; i < 3; ++i)
            for (size_t k = 0; k < 3; ++k) {
                double sum = 0;
                for (size_t j = 0; j < 3; ++j) sum += a_[i * 4 + j] / was_[i] * turn[j][k];
                r[i * 4 + k] = sum * size[i];
            }
        return r;
    }

    enum class Kind { Mean, Stands, Turns };  // the mean of both, brought back to its size; b; a turn
    Mat a_, b_;
    std::array<double, 3> was_{}, is_{}, axis_{}, middle_{};
    double angle_ = 0;
    Kind kind_ = Kind::Mean;
};
inline Mat between(const Mat& a, const Mat& b, double at) { return Way(a, b).at(at); }

}  // namespace qilin::host::turning
