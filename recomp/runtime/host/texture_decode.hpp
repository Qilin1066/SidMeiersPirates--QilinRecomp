// The game's textures as plain pixels, to be saved for a texture pack: the
// first level of a Direct3D 9 texture in the layout its format has in memory
// to RGBA8 (bytes R, G, B, A), row by row. The renderer decodes DXT blocks
// with it too, for a device without BC textures.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <vector>

namespace qilin::host {

namespace texture_decode {

inline uint32_t rgba(uint32_t r, uint32_t g, uint32_t b, uint32_t a) { return r | g << 8 | b << 16 | a << 24; }
inline uint32_t widen(uint32_t v, uint32_t bits) { return (v * 255 + ((1u << bits) - 1) / 2) / ((1u << bits) - 1); }
inline uint32_t from_565(uint32_t v) { return rgba(widen(v >> 11, 5), widen(v >> 5 & 63, 6), widen(v & 31, 5), 255); }

// Four colours of a block: two given, two between them; or one between and black without alpha.
inline std::array<uint32_t, 4> palette(const uint8_t* p, bool opaque) {
    const uint32_t c0 = p[0] | uint32_t{p[1]} << 8, c1 = p[2] | uint32_t{p[3]} << 8;
    std::array<uint32_t, 4> out{from_565(c0), from_565(c1), 0, 0};
    const auto mix = [&](uint32_t a, uint32_t b, uint32_t of) {
        uint32_t v = 0xFF000000u;
        for (uint32_t s = 0; s < 24; s += 8) v |= ((out[0] >> s & 255) * a + (out[1] >> s & 255) * b + of / 2) / of << s;
        return v;
    };
    if (opaque || c0 > c1) out[2] = mix(2, 1, 3), out[3] = mix(1, 2, 3);
    else out[2] = mix(1, 1, 2);
    return out;
}

inline std::array<uint32_t, 8> alphas(const uint8_t* p) {
    const uint32_t a0 = p[0], a1 = p[1];
    std::array<uint32_t, 8> out{a0, a1, 0, 0, 0, 0, 0, 255};
    const uint32_t steps = a0 > a1 ? 7 : 5;
    for (uint32_t k = 1; k < steps; ++k) out[k + 1] = (a0 * (steps - k) + a1 * k + steps / 2) / steps;
    return out;
}

}  // namespace texture_decode

inline constexpr uint32_t dxt(char n) { return uint32_t('D') | uint32_t('X') << 8 | uint32_t('T') << 16 | uint32_t(n) << 24; }

// 1, 3 or 5 for DXT1, DXT2/3 and DXT4/5, otherwise 0.
inline constexpr uint32_t dxt_kind(uint32_t format) {
    return format == dxt('1') ? 1 : format == dxt('2') || format == dxt('3') ? 3 : format == dxt('4') || format == dxt('5') ? 5 : 0;
}

// The 4 x 4 pixels of a block (8 bytes of DXT1, 16 of the others), row by row.
inline std::array<uint32_t, 16> decode_block(uint32_t kind, const std::byte* block) {
    using namespace texture_decode;
    const auto* const b = reinterpret_cast<const uint8_t*>(block);
    const size_t size = kind == 1 ? 8 : 16;
    const auto colours = palette(b + size - 8, kind != 1);
    uint32_t picks;
    std::memcpy(&picks, b + size - 4, 4);
    uint64_t fades;
    std::memcpy(&fades, b, 8);
    const auto between = kind == 5 ? alphas(b) : std::array<uint32_t, 8>{};
    std::array<uint32_t, 16> out;
    for (uint32_t k = 0; k < 16; ++k) {
        uint32_t v = colours[picks >> 2 * k & 3];
        if (kind == 3) v = (v & 0xFFFFFF) | uint32_t(fades >> 4 * k & 15) * 17 << 24;
        if (kind == 5) v = (v & 0xFFFFFF) | between[fades >> (16 + 3 * k) & 7] << 24;
        out[k] = v;
    }
    return out;
}

// Nothing for a format no texture of a picture has.
inline std::optional<std::vector<uint32_t>> decode_texture(uint32_t format, uint32_t width, uint32_t height, std::span<const std::byte> from) {
    using namespace texture_decode;
    const auto* const bytes = reinterpret_cast<const uint8_t*>(from.data());
    std::vector<uint32_t> out(size_t{width} * height);
    if (const uint32_t kind = dxt_kind(format)) {
        const size_t size = kind == 1 ? 8 : 16, across = (width + 3) / 4, down = (height + 3) / 4;
        if (from.size() < across * down * size) return std::nullopt;
        for (size_t by = 0; by < down; ++by)
            for (size_t bx = 0; bx < across; ++bx) {
                const auto block = decode_block(kind, from.data() + (by * across + bx) * size);
                for (uint32_t k = 0; k < 16; ++k) {
                    const size_t x = bx * 4 + k % 4, y = by * 4 + k / 4;
                    if (x < width && y < height) out[y * width + x] = block[k];
                }
            }
        return out;
    }
    const size_t size = format == 21 || format == 22 ? 4 : format == 20 ? 3 : format >= 23 && format <= 26 ? 2 : format == 51 ? 2
                        : format == 28 || format == 50 ? 1 : 0;
    if (!size || from.size() < out.size() * size) return std::nullopt;
    for (size_t k = 0; k < out.size(); ++k) {
        const uint8_t* const p = bytes + k * size;
        const uint32_t two = size == 2 ? p[0] | uint32_t{p[1]} << 8 : 0;
        switch (format) {
        case 20: out[k] = rgba(p[2], p[1], p[0], 255); break;
        case 21: out[k] = rgba(p[2], p[1], p[0], p[3]); break;
        case 22: out[k] = rgba(p[2], p[1], p[0], 255); break;
        case 23: out[k] = from_565(two); break;
        case 24:
        case 25:
            out[k] = rgba(widen(two >> 10 & 31, 5), widen(two >> 5 & 31, 5), widen(two & 31, 5), format == 24 || two >> 15 ? 255 : 0);
            break;
        case 26: out[k] = rgba((two >> 8 & 15) * 17, (two >> 4 & 15) * 17, (two & 15) * 17, (two >> 12) * 17); break;
        case 28: out[k] = rgba(0, 0, 0, p[0]); break;
        case 50: out[k] = rgba(p[0], p[0], p[0], 255); break;
        default: out[k] = rgba(p[0], p[0], p[0], p[1]); break;  // A8L8
        }
    }
    return out;
}

// Whether the format has an alpha of its own: a replacement without one in its place would show what the game never saw.
inline bool has_alpha(uint32_t format) { return format == 21 || format == 25 || format == 26 || format == 28 || format == 51 || (format & 0xFFFFFF) == (dxt('1') & 0xFFFFFF); }

}  // namespace qilin::host
