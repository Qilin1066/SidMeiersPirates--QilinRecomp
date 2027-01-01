// Registers of a program's constants on their way from one step's to the next's (between.hpp).
#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>

#include "d3d9_four.hpp"

namespace qilin::host::mixing {

inline constexpr size_t kRegister = 16;  // bytes

// A register block's numbers between, each a + (b - a) * at. What isn't a usual number (a small whole number isn't
// one) is the last step's. A lone number that goes round (a texture's place, a phase) has done so where it falls by
// more than half.
inline void registers(std::byte* out, const std::byte* old, const std::byte* now, size_t size, float at) {
    using pirates::d3d9::four::Floats;
    const auto part = Floats::all(at);
    for (size_t reg = 0; reg + kRegister <= size; reg += kRegister) {
        std::array<float, 4> a, b;
        std::memcpy(a.data(), old + reg, kRegister), std::memcpy(b.data(), now + reg, kRegister);
        if (!pirates::d3d9::four::same_bits(a.data(), b.data())) {
            const bool lone = a[1] == 0 && a[2] == 0 && a[3] == 0 && b[1] == 0 && b[2] == 0 && b[3] == 0;
            const bool wraps = lone && std::abs(a[0]) <= 1.01f && std::abs(b[0]) <= 1.01f && std::abs(b[0] - a[0]) > 0.5f;
            if (!wraps) {
                const auto from = Floats::load(a.data()), to = Floats::load(b.data());
                where_usual(from, to, 1e-30f, from + (to - from) * part, to).store(b.data());
            }
        }
        std::memcpy(out + reg, b.data(), kRegister);
    }
}

}  // namespace qilin::host::mixing
