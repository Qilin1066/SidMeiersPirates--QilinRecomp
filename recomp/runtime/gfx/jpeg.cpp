#include "jpeg.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <utility>

namespace qilin::gfx {
namespace {

using Block = std::array<float, 64>;

constexpr std::array<uint8_t, 64> kZigzag = {0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
                                             41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
                                             30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};
// Annex K.1, by rows.
constexpr std::array<uint8_t, 64> kLuma = {16, 11, 10, 16, 24,  40,  51,  61,  12, 12, 14, 19, 26,  58,  60,  55,
                                           14, 13, 16, 24, 40,  57,  69,  56,  14, 17, 22, 29, 51,  87,  80,  62,
                                           18, 22, 37, 56, 68,  109, 103, 77,  24, 35, 55, 64, 81,  104, 113, 92,
                                           49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99};
constexpr std::array<uint8_t, 64> kChroma = {17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99,
                                             99, 99, 47, 66, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
                                             99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99};
// Annex K.3: how many codes of each length, and what they stand for.
constexpr std::array<uint8_t, 16> kDcLumaLengths = {0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0};
constexpr std::array<uint8_t, 16> kDcChromaLengths = {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0};
constexpr std::array<uint8_t, 12> kDcValues = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
constexpr std::array<uint8_t, 16> kAcLumaLengths = {0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7D};
constexpr std::array<uint8_t, 162> kAcLumaValues = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xA1,
    0x08, 0x23, 0x42, 0xB1, 0xC1, 0x15, 0x52, 0xD1, 0xF0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0A, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x25, 0x26,
    0x27, 0x28, 0x29, 0x2A, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x53, 0x54, 0x55, 0x56,
    0x57, 0x58, 0x59, 0x5A, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x83, 0x84, 0x85,
    0x86, 0x87, 0x88, 0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA,
    0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6,
    0xD7, 0xD8, 0xD9, 0xDA, 0xE1, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9,
    0xFA};
constexpr std::array<uint8_t, 16> kAcChromaLengths = {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77};
constexpr std::array<uint8_t, 162> kAcChromaValues = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42,
    0x91, 0xA1, 0xB1, 0xC1, 0x09, 0x23, 0x33, 0x52, 0xF0, 0x15, 0x62, 0x72, 0xD1, 0x0A, 0x16, 0x24, 0x34, 0xE1, 0x25, 0xF1, 0x17, 0x18, 0x19,
    0x1A, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x53, 0x54, 0x55,
    0x56, 0x57, 0x58, 0x59, 0x5A, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x82, 0x83,
    0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8,
    0xA9, 0xAA, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4,
    0xD5, 0xD6, 0xD7, 0xD8, 0xD9, 0xDA, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9,
    0xFA};

struct Code {
    uint16_t bits = 0;
    uint8_t length = 0;
};
using Codes = std::array<Code, 256>;
Codes codes(std::span<const uint8_t, 16> lengths, std::span<const uint8_t> values) {
    Codes all{};
    uint32_t next = 0;
    size_t at = 0;
    for (size_t length = 1; length <= 16; ++length, next <<= 1)
        for (uint32_t k = 0; k < lengths[length - 1]; ++k) all[values[at++]] = {uint16_t(next++), uint8_t(length)};
    return all;
}

std::array<uint8_t, 64> steps(const std::array<uint8_t, 64>& base, uint32_t quality) {
    const uint32_t q = std::clamp(quality, 1u, 100u), scale = q < 50 ? 5000 / q : 200 - 2 * q;
    std::array<uint8_t, 64> all{};
    for (size_t k = 0; k < 64; ++k) all[k] = uint8_t(std::clamp((base[k] * scale + 50) / 100, 1u, 255u));
    return all;
}

// Eight values' cosine transform (Arai, Agui and Nakajima's), each but for a factor that goes into the steps.
void forward(float* v, size_t apart) {
    const auto at = [&](size_t k) -> float& { return v[k * apart]; };
    const float a0 = at(0) + at(7), a7 = at(0) - at(7), a1 = at(1) + at(6), a6 = at(1) - at(6);
    const float a2 = at(2) + at(5), a5 = at(2) - at(5), a3 = at(3) + at(4), a4 = at(3) - at(4);
    const float b0 = a0 + a3, b3 = a0 - a3, b1 = a1 + a2, b2 = a1 - a2;
    at(0) = b0 + b1, at(4) = b0 - b1;
    const float c = (b2 + b3) * 0.707106781f;
    at(2) = b3 + c, at(6) = b3 - c;
    const float d0 = a4 + a5, d1 = a5 + a6, d2 = a6 + a7;
    const float e = (d0 - d2) * 0.382683433f, e0 = 0.541196100f * d0 + e, e2 = 1.306562965f * d2 + e, e1 = d1 * 0.707106781f;
    const float f = a7 + e1, g = a7 - e1;
    at(5) = g + e0, at(3) = g - e0, at(1) = f + e2, at(7) = f - e2;
}
constexpr std::array<double, 8> kFactors = {1.0, 1.387039845, 1.306562965, 1.175875602, 1.0, 0.785694958, 0.541196100, 0.275899379};

class Writer {
public:
    explicit Writer(std::string& out) : out_(out) {}
    void put(uint32_t bits, uint32_t length) {
        held_ = held_ << length | bits, count_ += length;
        while (count_ >= 8) {
            const uint8_t byte = uint8_t(held_ >> (count_ - 8));
            out_ += char(byte);
            if (byte == 0xFF) out_ += '\0';
            count_ -= 8;
        }
    }
    void put(const Code& code) { put(code.bits, code.length); }
    void end() {
        if (count_) put((1u << (8 - count_)) - 1, 8 - count_);
    }

private:
    std::string& out_;
    uint64_t held_ = 0;
    uint32_t count_ = 0;
};

uint32_t length_of(int32_t v) {
    uint32_t n = 0;
    for (uint32_t a = uint32_t(std::abs(v)); a; a >>= 1) ++n;
    return n;
}
uint32_t bits_of(int32_t v, uint32_t length) { return uint32_t(v < 0 ? v - 1 : v) & ((1u << length) - 1); }

void write_block(Writer& to, Block& block, const Block& by, int32_t& before, const Codes& dc, const Codes& ac) {
    for (size_t k = 0; k < 8; ++k) forward(block.data() + 8 * k, 1);
    for (size_t k = 0; k < 8; ++k) forward(block.data() + k, 8);
    std::array<int32_t, 64> v{};
    for (size_t k = 0; k < 64; ++k) {
        const float x = block[kZigzag[k]] * by[kZigzag[k]];
        v[k] = int32_t(x < 0 ? x - 0.5f : x + 0.5f);
    }
    const int32_t step = v[0] - std::exchange(before, v[0]);
    const uint32_t size = length_of(step);
    to.put(dc[size]);
    if (size) to.put(bits_of(step, size), size);
    size_t last = 63;
    while (last && !v[last]) --last;
    uint32_t none = 0;
    for (size_t k = 1; k <= last; ++k) {
        if (!v[k]) {
            ++none;
            continue;
        }
        for (; none > 15; none -= 16) to.put(ac[0xF0]);
        const uint32_t length = length_of(v[k]);
        to.put(ac[std::exchange(none, 0u) << 4 | length]);
        to.put(bits_of(v[k], length), length);
    }
    if (last < 63) to.put(ac[0]);
}

void put16(std::string& out, uint32_t v) { out += char(uint8_t(v >> 8)), out += char(uint8_t(v)); }

}  // namespace

std::string jpeg(const uint8_t* rgba, uint32_t width, uint32_t height, uint32_t quality) {
    if (!rgba || !width || !height || width > 65500 || height > 65500) return {};
    static const Codes dc_luma = codes(kDcLumaLengths, kDcValues), dc_chroma = codes(kDcChromaLengths, kDcValues);
    static const Codes ac_luma = codes(kAcLumaLengths, kAcLumaValues), ac_chroma = codes(kAcChromaLengths, kAcChromaValues);
    const auto luma = steps(kLuma, quality), chroma = steps(kChroma, quality);
    const bool half = quality <= 90;
    std::string out;
    out.reserve(size_t(width) * height / 4 + 1024);
    out += "\xFF\xD8\xFF\xE0";
    put16(out, 16);
    out.append("JFIF\0\x01\x01\0\0\x01\0\x01\0\0", 14);
    for (uint32_t k = 0; k < 2; ++k) {
        out += "\xFF\xDB";
        put16(out, 67);
        out += char(k);
        for (const uint8_t at : kZigzag) out += char((k ? chroma : luma)[at]);
    }
    out += "\xFF\xC0";
    put16(out, 17);
    out += char(8);
    put16(out, height), put16(out, width);
    out += char(3);
    for (uint32_t k = 0; k < 3; ++k) out += char(k + 1), out += char(!k && half ? 0x22 : 0x11), out += char(k ? 1 : 0);
    const auto table = [&](uint32_t id, std::span<const uint8_t> lengths, std::span<const uint8_t> values) {
        out += "\xFF\xC4";
        put16(out, uint32_t(19 + values.size()));
        out += char(id);
        for (const uint8_t v : lengths) out += char(v);
        for (const uint8_t v : values) out += char(v);
    };
    table(0x00, kDcLumaLengths, kDcValues), table(0x10, kAcLumaLengths, kAcLumaValues);
    table(0x01, kDcChromaLengths, kDcValues), table(0x11, kAcChromaLengths, kAcChromaValues);
    out += "\xFF\xDA";
    put16(out, 12);
    out.append("\x03\x01\x00\x02\x11\x03\x11\x00\x3F\x00", 10);

    std::array<Block, 2> by{};
    for (size_t k = 0; k < 64; ++k) {
        const double factor = 1 / (8 * kFactors[k / 8] * kFactors[k % 8]);
        by[0][k] = float(factor / luma[k]), by[1][k] = float(factor / chroma[k]);
    }
    Writer to(out);
    std::array<int32_t, 3> before{};
    const uint32_t unit = half ? 16 : 8;
    std::array<std::array<float, 256>, 3> part{};  // a unit's brightness and two colours, 16 a row
    for (uint32_t top = 0; top < height; top += unit)
        for (uint32_t left = 0; left < width; left += unit) {
            for (uint32_t y = 0; y < unit; ++y) {
                const uint8_t* const row = rgba + size_t(std::min(top + y, height - 1)) * width * 4;
                for (uint32_t x = 0; x < unit; ++x) {
                    const uint8_t* const p = row + size_t(std::min(left + x, width - 1)) * 4;
                    const float r = p[0], g = p[1], b = p[2];
                    const size_t at = y * 16 + x;
                    part[0][at] = 0.299f * r + 0.587f * g + 0.114f * b - 128;
                    part[1][at] = -0.168735892f * r - 0.331264108f * g + 0.5f * b;
                    part[2][at] = 0.5f * r - 0.418687589f * g - 0.081312411f * b;
                }
            }
            Block block;
            for (uint32_t k = 0; k < (half ? 4u : 1u); ++k) {
                const size_t from = (k >> 1) * 128 + (k & 1) * 8;
                for (size_t y = 0; y < 8; ++y) std::copy_n(part[0].data() + from + y * 16, 8, block.data() + y * 8);
                write_block(to, block, by[0], before[0], dc_luma, ac_luma);
            }
            for (size_t colour = 1; colour < 3; ++colour) {
                const auto& from = part[colour];
                for (size_t y = 0; y < 8; ++y)
                    for (size_t x = 0; x < 8; ++x) {
                        const size_t at = half ? y * 32 + x * 2 : y * 16 + x;
                        block[y * 8 + x] = half ? (from[at] + from[at + 1] + from[at + 16] + from[at + 17]) * 0.25f : from[at];
                    }
                write_block(to, block, by[1], before[colour], dc_chroma, ac_chroma);
            }
        }
    to.end();
    out += "\xFF\xD9";
    return out;
}

// ------------------------------------------------------------ and back
namespace {

struct Table {
    std::array<uint8_t, 16> lengths{};
    std::array<uint8_t, 256> values{};
    std::array<int32_t, 17> first{}, last{}, from{};  // of each length: its codes, and where their values begin
    void make() {
        int32_t code = 0, at = 0;
        for (size_t k = 1; k <= 16; ++k, code <<= 1) {
            first[k] = code, from[k] = at;
            code += lengths[k - 1], at += lengths[k - 1];
            last[k] = code - 1;
        }
    }
};
struct Part {
    uint8_t id = 0, across = 1, down = 1, steps = 0, dc = 0, ac = 0;
    int32_t before = 0;
    uint32_t stride = 0;
    std::vector<uint8_t> pixels;
};

class Bits {
public:
    explicit Bits(std::string_view from) : from_(from) {}
    int32_t one() {
        if (!left_) {
            byte_ = at_ < from_.size() ? uint8_t(from_[at_]) : 0;
            if (at_ >= from_.size()) ++over_;
            ++at_;
            if (byte_ == 0xFF) {
                if (at_ < from_.size() && from_[at_] == 0) ++at_;
                else --at_, byte_ = 0, ++over_;  // (a marker: nothing but zeros from here)
            }
            left_ = 8;
        }
        return byte_ >> --left_ & 1;
    }
    int32_t value(uint32_t length) {
        int32_t v = 0;
        for (uint32_t k = 0; k < length; ++k) v = v << 1 | one();
        return length && v < 1 << (length - 1) ? v - (1 << length) + 1 : v;
    }
    int32_t symbol(const Table& t) {
        int32_t code = 0;
        for (size_t k = 1; k <= 16; ++k) {
            code = code << 1 | one();
            if (t.lengths[k - 1] && code <= t.last[k] && code >= t.first[k]) return t.values[size_t(t.from[k] + code - t.first[k]) & 255];
        }
        return -1;
    }
    bool restart() {  // over the marker between two parts
        left_ = 0;
        if (at_ + 1 >= from_.size() || uint8_t(from_[at_]) != 0xFF || (uint8_t(from_[at_ + 1]) & 0xF8) != 0xD0) return false;
        at_ += 2;
        return true;
    }
    bool over() const { return over_ > 16; }

private:
    std::string_view from_;
    size_t at_ = 0;
    uint32_t left_ = 0, over_ = 0;
    uint8_t byte_ = 0;
};

void backward(const std::array<float, 64>& in, uint8_t* out, size_t stride) {
    static const std::array<std::array<float, 8>, 8> wave = [] {
        std::array<std::array<float, 8>, 8> all{};
        for (size_t x = 0; x < 8; ++x)
            for (size_t u = 0; u < 8; ++u) all[x][u] = float((u ? 0.5 : 0.353553390593) * std::cos((2 * double(x) + 1) * double(u) * 3.14159265358979 / 16));
        return all;
    }();
    std::array<float, 64> rows{};
    for (size_t y = 0; y < 8; ++y)
        for (size_t x = 0; x < 8; ++x)
            for (size_t u = 0; u < 8; ++u) rows[y * 8 + x] += in[y * 8 + u] * wave[x][u];
    for (size_t x = 0; x < 8; ++x)
        for (size_t y = 0; y < 8; ++y) {
            float v = 128.5f;
            for (size_t u = 0; u < 8; ++u) v += rows[u * 8 + x] * wave[y][u];
            out[y * stride + x] = uint8_t(std::clamp(v, 0.0f, 255.0f));
        }
}

}  // namespace

bool jpeg_pixels(std::string_view file, uint32_t& width, uint32_t& height, std::vector<uint8_t>& rgba) {
    const auto byte = [&](size_t k) { return k < file.size() ? uint32_t(uint8_t(file[k])) : 0u; };
    if (byte(0) != 0xFF || byte(1) != 0xD8) return false;
    std::array<std::array<uint8_t, 64>, 4> all_steps{};
    std::array<Table, 4> dc, ac;
    std::vector<Part> parts;
    uint32_t w = 0, h = 0, restart = 0;
    for (size_t at = 2; at + 4 <= file.size();) {
        if (byte(at) != 0xFF) return false;
        const uint32_t marker = byte(at + 1);
        if (marker == 0xFF) {
            ++at;
            continue;
        }
        const size_t length = byte(at + 2) << 8 | byte(at + 3), end = at + 2 + length;
        if (length < 2 || end > file.size()) return false;
        size_t k = at + 4;
        if (marker == 0xDB) {
            while (k < end) {
                const uint32_t which = byte(k++);
                if (which > 3 || k + 64 > end) return false;
                for (size_t n = 0; n < 64; ++n) all_steps[which][kZigzag[n]] = uint8_t(byte(k++));
            }
        } else if (marker == 0xC4) {
            while (k < end) {
                const uint32_t which = byte(k++);
                if ((which & 0xEF) > 3 || k + 16 > end) return false;
                Table& t = (which >> 4 ? ac : dc)[which & 3];
                size_t count = 0;
                for (uint8_t& n : t.lengths) n = uint8_t(byte(k++)), count += n;
                if (count > 256 || k + count > end) return false;
                for (size_t n = 0; n < count; ++n) t.values[n] = uint8_t(byte(k++));
                t.make();
            }
        } else if (marker == 0xC0 || marker == 0xC1) {
            if (length < 8 || byte(k) != 8) return false;
            h = byte(k + 1) << 8 | byte(k + 2), w = byte(k + 3) << 8 | byte(k + 4);
            const uint32_t count = byte(k + 5);
            if (!w || !h || uint64_t(w) * h > 200000000 || (count != 1 && count != 3) || k + 6 + 3 * size_t(count) > end) return false;
            parts.assign(count, {});
            for (Part& p : parts) {
                p.id = uint8_t(byte(k + 6)), p.across = uint8_t(byte(k + 7) >> 4), p.down = uint8_t(byte(k + 7) & 15), p.steps = uint8_t(byte(k + 8) & 3);
                if (!p.across || p.across > 2 || !p.down || p.down > 2) return false;
                k += 3;
            }
            if (count == 1) parts[0].across = parts[0].down = 1;
        } else if (marker >= 0xC2 && marker <= 0xCF && marker != 0xC8 && marker != 0xCC) {
            return false;  // (in several passes, or packed another way)
        } else if (marker == 0xDD) {
            restart = byte(k) << 8 | byte(k + 1);
        } else if (marker == 0xDA) {
            if (parts.empty() || byte(k) != parts.size()) return false;
            for (size_t n = 0; n < parts.size(); ++n) {
                const auto part = std::ranges::find(parts, uint8_t(byte(k + 1 + 2 * n)), &Part::id);
                if (part == parts.end()) return false;
                part->dc = uint8_t(byte(k + 2 + 2 * n) >> 4 & 3), part->ac = uint8_t(byte(k + 2 + 2 * n) & 3);
            }
            uint32_t most_across = 1, most_down = 1;
            for (const Part& p : parts) most_across = std::max<uint32_t>(most_across, p.across), most_down = std::max<uint32_t>(most_down, p.down);
            const uint32_t units_x = (w + 8 * most_across - 1) / (8 * most_across), units_y = (h + 8 * most_down - 1) / (8 * most_down);
            for (Part& p : parts) p.stride = units_x * 8 * p.across, p.pixels.assign(size_t(p.stride) * units_y * 8 * p.down, 128);
            Bits bits(file.substr(end));
            uint32_t since = 0;
            for (uint32_t y = 0; y < units_y; ++y)
                for (uint32_t x = 0; x < units_x; ++x) {
                    if (restart && since == restart) {
                        if (!bits.restart()) return false;
                        since = 0;
                        for (Part& p : parts) p.before = 0;
                    }
                    ++since;
                    for (Part& p : parts)
                        for (uint32_t block = 0; block < uint32_t(p.across) * p.down; ++block) {
                            std::array<float, 64> v{};
                            const auto& by = all_steps[p.steps];
                            const int32_t size = bits.symbol(dc[p.dc]);
                            if (size < 0 || size > 15) return false;
                            p.before += bits.value(uint32_t(size));
                            v[0] = float(p.before * by[0]);
                            for (size_t n = 1; n < 64; ++n) {
                                const int32_t each = bits.symbol(ac[p.ac]);
                                if (each < 0) return false;
                                const uint32_t none = uint32_t(each) >> 4, long_ = uint32_t(each) & 15;
                                if (!long_ && none != 15) break;
                                n += none;
                                if (n > 63) return false;
                                if (long_) v[kZigzag[n]] = float(bits.value(long_) * by[kZigzag[n]]);
                            }
                            const size_t left = (size_t(x) * p.across + block % p.across) * 8, top = (size_t(y) * p.down + block / p.across) * 8;
                            backward(v, p.pixels.data() + top * p.stride + left, p.stride);
                        }
                    if (bits.over()) return false;  // (cut short)
                }
            width = w, height = h;
            rgba.resize(size_t(w) * h * 4);
            const auto clamped = [](float v) { return uint8_t(std::clamp(v + 0.5f, 0.0f, 255.0f)); };
            for (uint32_t y = 0; y < h; ++y)
                for (uint32_t x = 0; x < w; ++x) {
                    const auto of = [&](const Part& p) { return float(p.pixels[size_t(y * p.down / most_down) * p.stride + x * p.across / most_across]); };
                    const float l = of(parts[0]), b = parts.size() == 3 ? of(parts[1]) - 128 : 0, r = parts.size() == 3 ? of(parts[2]) - 128 : 0;
                    uint8_t* const to = rgba.data() + (size_t(y) * w + x) * 4;
                    to[0] = clamped(l + 1.402f * r), to[1] = clamped(l - 0.344136286f * b - 0.714136286f * r), to[2] = clamped(l + 1.772f * b), to[3] = 255;
                }
            return true;
        }
        at = end;
    }
    return false;
}

}  // namespace qilin::gfx
