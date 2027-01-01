// The engine's work on a mesh's points, done here in one piece with the same bits as its own x87 code gives.
//
// The ground under a landing party is made of some dozens of pieces, each joined to all before it: every time all
// points so far are turned by a matrix that by then changes nothing, and the sphere around them is looked for again.
// That was two fifths of the half second the game stood still.
//
// Each returns false, with nothing changed, where the result could differ by a bit from the game's own, which runs then.
#pragma once

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace qilin::host::mesh {

constexpr uint32_t kOne = 0x3F800000u, kMinusZero = 0x80000000u, kInfinite = 0x7F800000u;

// A rotation (three rows), a place and a scale that leave a point as it is.
inline bool changes_nothing(const uint32_t (&transform)[13]) {
    for (uint32_t k = 0; k < 13; ++k)
        if (transform[k] != (k == 0 || k == 4 || k == 8 || k == 12 ? kOne : 0u)) return false;
    return true;
}

// The points times such a transform, and the normals times its rotation: nothing changes but a zero's sign. (x as
// (0 z + 0 y) + x: minus zero only where the others are negative too; a place of plus zero added, plus zero always.)
inline bool turn_by_nothing(uint8_t* points, uint8_t* normals, uint32_t count) {
    for (const uint8_t* list : {points, normals}) {
        uint32_t special = 0;
        for (uint32_t k = 0; k < count * 3; ++k) {
            uint32_t v;
            std::memcpy(&v, list + size_t(k) * 4, 4);
            special |= uint32_t((v & kInfinite) == kInfinite);
        }
        if (special) return false;
    }
    for (uint32_t k = 0; k < count * 3; ++k) {
        uint32_t v;
        std::memcpy(&v, points + size_t(k) * 4, 4);
        v = v == kMinusZero ? 0 : v;
        std::memcpy(points + size_t(k) * 4, &v, 4);
    }
    for (uint32_t k = 0; k < count; ++k) {
        uint32_t v[3];
        std::memcpy(v, normals + size_t(k) * 12, 12);
        const bool keep = (v[0] & v[1] & v[2] & kMinusZero) != 0;
        for (uint32_t& n : v)
            if (n == kMinusZero && !keep) n = 0;
        std::memcpy(normals + size_t(k) * 12, v, 12);
    }
    return true;
}

// The sphere around the middle of the points' box: the middle and the radius. With the processor calculating with 24
// bits and rounding to nearest (as Direct3D leaves it), which is what floats do as long as nothing gets too small.
inline bool sphere_around(const uint8_t* points, uint32_t count, uint32_t control, float (&sphere)[4]) {
    if (!count || (control & 0x0F00u)) return false;
    float low[3], high[3];
    std::memcpy(low, points, 12);
    std::memcpy(high, points, 12);
    for (uint32_t k = 1; k < count; ++k) {
        float v[3];
        std::memcpy(v, points + size_t(k) * 12, 12);
        for (int i = 0; i < 3; ++i) {
            low[i] = low[i] > v[i] ? v[i] : low[i];
            high[i] = high[i] < v[i] ? v[i] : high[i];
        }
    }
    for (int i = 0; i < 3; ++i) {
        if (!(std::abs(low[i]) < 1e15f && std::abs(high[i]) < 1e15f)) return false;
        sphere[i] = float(double(float(double(high[i]) + double(low[i]))) * 0.5);
    }
    float most = 0;
    uint32_t unlike = 0;  // one that is no number
    for (uint32_t k = 0; k < count; ++k) {
        float v[3];
        std::memcpy(v, points + size_t(k) * 12, 12);
        const float x = float(double(v[0]) - double(sphere[0])), y = float(double(v[1]) - double(sphere[1])),
                    z = float(double(v[2]) - double(sphere[2]));
        const float xx = float(double(x) * double(x)), yy = float(double(y) * double(y)), zz = float(double(z) * double(z));
        const float away = float(double(float(double(zz) + double(yy))) + double(xx));
        unlike |= uint32_t(!(away >= 0));
        most = away > most ? away : most;
    }
    if (unlike || (most != 0 && most < 1e-25f) || !(most < 1e35f)) return false;
    sphere[3] = float(std::sqrt(double(most)));
    return true;
}

}  // namespace qilin::host::mesh
