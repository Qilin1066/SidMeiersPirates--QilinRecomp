// A screen's own red, green and blue, as its ICC profile names them, for pictures made for an ordinary one. A screen
// that shows more colours than those shows them all too strong unless it is told less of each.
//
//   screen_colours(profile)      the matrix from light of an ordinary screen's colours to light of this one's, its rows
//                                one after another. None: it is an ordinary one, or its profile doesn't say.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace qilin::platform {

inline std::optional<std::array<float, 9>> screen_colours(std::span<const std::byte> profile) {
    using M = std::array<std::array<double, 3>, 3>;
    constexpr uint32_t kSigned = 0x61637370, kRgb = 0x52474220, kXyz = 0x58595A20;  // 'acsp', 'RGB ', 'XYZ '
    constexpr std::array<uint32_t, 3> kTags{0x7258595A, 0x6758595A, 0x6258595A};    // 'rXYZ', 'gXYZ', 'bXYZ'
    constexpr size_t kSpaceAt = 16, kSignedAt = 36, kTagsAt = 128, kTag = 12, kMostTags = 1000;
    const auto word = [&](size_t at) {
        uint32_t v = 0;
        if (at > profile.size() || profile.size() - at < 4) return v;
        for (size_t k = 0; k < 4; ++k) v = v << 8 | std::to_integer<uint32_t>(profile[at + k]);
        return v;
    };
    if (word(kSignedAt) != kSigned || word(kSpaceAt) != kRgb) return std::nullopt;
    M own{};  // a column for each of the screen's colours, as X, Y and Z
    std::array<bool, 3> known{};
    for (size_t k = 0; k < std::min<size_t>(word(kTagsAt), kMostTags); ++k) {
        const size_t entry = kTagsAt + 4 + k * kTag;
        const auto which = std::ranges::find(kTags, word(entry));
        const size_t at = word(entry + 4);
        if (which == kTags.end() || word(at) != kXyz) continue;
        const auto column = size_t(which - kTags.begin());
        known[column] = true;
        for (size_t row = 0; row < 3; ++row) own[row][column] = double(int32_t(word(at + 8 + 4 * row))) / 65536;
    }
    if (!known[0] || !known[1] || !known[2]) return std::nullopt;
    // An ordinary screen's (sRGB's), seen by the same white as a profile's: D50.
    constexpr M kOrdinary{{{0.4360747, 0.3850649, 0.1430804}, {0.2225045, 0.7168786, 0.0606169}, {0.0139322, 0.0971045, 0.7141733}}};
    const auto& o = own;
    const auto minor = [&](size_t r, size_t c) {
        const size_t r1 = (r + 1) % 3, r2 = (r + 2) % 3, c1 = (c + 1) % 3, c2 = (c + 2) % 3;
        return o[r1][c1] * o[r2][c2] - o[r1][c2] * o[r2][c1];
    };
    const double whole = o[0][0] * minor(0, 0) + o[0][1] * minor(0, 1) + o[0][2] * minor(0, 2);
    if (!(std::fabs(whole) > 1e-3)) return std::nullopt;
    std::array<float, 9> rows{};
    double most = 0;
    for (size_t r = 0; r < 3; ++r) {
        std::array<double, 3> row{};
        for (size_t c = 0; c < 3; ++c)
            for (size_t k = 0; k < 3; ++k) row[c] += minor(k, r) / whole * kOrdinary[k][c];
        const double sum = row[0] + row[1] + row[2];  // (1, and exactly so: white stays white)
        if (!(sum > 0.8 && sum < 1.2)) return std::nullopt;
        for (size_t c = 0; c < 3; ++c) {
            rows[r * 3 + c] = float(row[c] / sum);
            most = std::max(most, std::fabs(row[c] / sum - (r == c ? 1.0 : 0.0)));
        }
    }
    constexpr double kOrdinaryWithin = 0.02, kBelievable = 1.5;
    if (!(most > kOrdinaryWithin && most < kBelievable)) return std::nullopt;
    return rows;
}

}  // namespace qilin::platform
