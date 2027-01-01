// The camera's part of FSR 3's motion vectors (docs/graphics.md, "FSR 3"), as
// the sisters work it out.
//
// A point of the scene is at world x view x projection, and Direct3D's
// viewport puts it on the screen. Last frame's screen matrix times the
// inverse of this frame's carries a point of this frame's picture, with its
// depth, to where it was in the last one's: the motion of whatever stands
// still. What moves by itself has its own (object_motion.hpp). Doubles
// throughout: the product of a matrix and its neighbour's inverse loses half
// a float's digits.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace qilin::host::scene_motion {

using Mat = std::array<double, 16>;  // row major

inline Mat mul(const Mat& a, const Mat& b) {
    Mat r{};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            for (int k = 0; k < 4; ++k) r[size_t(i * 4 + j)] += a[size_t(i * 4 + k)] * b[size_t(k * 4 + j)];
    return r;
}

// The inverse by cofactors; false for a singular matrix.
inline bool invert(const Mat& m, Mat* out) {
    Mat inv{};
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
    const double det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (!std::isfinite(det) || std::abs(det) < 1e-300) return false;
    for (double& x : inv) x /= det;
    *out = inv;
    return true;
}

// Direct3D's view and projection (rows, for row vectors) as one matrix for column vectors: a point's clip position.
inline Mat clip_matrix(const std::array<float, 16>& view, const std::array<float, 16>& projection) {
    Mat m{};
    for (size_t out = 0; out < 4; ++out)
        for (size_t in = 0; in < 4; ++in)
            for (size_t k = 0; k < 4; ++k) m[out * 4 + in] += double(view[in * 4 + k]) * double(projection[k * 4 + out]);
    return m;
}
// And from there to the picture, in the game's pixels, y down.
inline Mat screen_matrix(const Mat& clip, double width, double height) {
    Mat m = clip;
    for (size_t j = 0; j < 4; ++j) {
        const double w = clip[12 + j];
        m[j] = 0.5 * width * (clip[j] + w);
        m[4 + j] = 0.5 * height * (w - clip[4 + j]);
    }
    return m;
}

// Where a reprojection takes a point of the screen, the game's pixels.
inline bool carry(const Mat& r, double x, double y, double z, double* px, double* py) {
    const double w = r[12] * x + r[13] * y + r[14] * z + r[15];
    if (!(w > 1e-9)) return false;
    *px = (r[0] * x + r[1] * y + r[2] * z + r[3]) / w;
    *py = (r[4] * x + r[5] * y + r[6] * z + r[7]) / w;
    return true;
}

struct Camera {
    bool found = false;
    bool cut = false;  // the camera jumped (a quarter of the screen and more)
    Mat reproject{};
    float fov_y = 1.0f, near_plane = 0.1f, far_plane = 1000.0f;
};

// The camera's lens from its clip matrix (D3D's perspective: w is the
// view's depth, z = q · depth - q · near): the field of view from the y
// row's length over the w row's, the planes from how the z row follows the
// w row. The defaults where it isn't one.
inline void lens(const Mat& clip, Camera* cam) {
    const double w2 = clip[12] * clip[12] + clip[13] * clip[13] + clip[14] * clip[14];
    const double y = std::sqrt(clip[4] * clip[4] + clip[5] * clip[5] + clip[6] * clip[6]);
    if (!(w2 > 0) || !(y > 0)) return;
    const double cot = y / std::sqrt(w2);
    const double q = (clip[8] * clip[12] + clip[9] * clip[13] + clip[10] * clip[14]) / w2;
    const double near_plane = (q * clip[15] - clip[11]) / q;
    const double far_plane = q * near_plane / (q - 1);
    cam->fov_y = float(2 * std::atan(1 / cot));
    if (q > 1 && near_plane > 0 && far_plane > near_plane && std::isfinite(far_plane)) cam->near_plane = float(near_plane), cam->far_plane = float(far_plane);
}

// The camera's motion from last frame's screen matrix to this one's (clip:
// this frame's camera matrix, for its lens): none where this one has no
// inverse, a cut where the screen's middle moved a quarter of its width.
inline Camera find_camera(const Mat& before, const Mat& now, const Mat& clip, double width, double height) {
    Camera cam;
    Mat inv;
    if (!invert(now, &inv)) return cam;
    cam.reproject = mul(before, inv);
    double cx = 0, cy = 0;
    if (!carry(cam.reproject, 0.5 * width, 0.5 * height, 0.95, &cx, &cy)) {
        cam.cut = true;
        return cam;
    }
    cam.found = true;
    cam.cut = std::hypot(cx - 0.5 * width, cy - 0.5 * height) > 0.25 * width;
    lens(clip, &cam);
    return cam;
}

}  // namespace qilin::host::scene_motion
