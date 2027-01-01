#include "flac.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <limits>

namespace qilin::audio {
namespace {

// Past the end it reads zeros, and says so.
class Bits {
public:
    explicit Bits(std::span<const uint8_t> from) : from_(from) {}
    bool over() const { return at_ > 8 * uint64_t(from_.size()); }
    uint64_t at() const { return at_; }
    uint32_t take(uint32_t n) {  // up to 32
        if (!n) return 0;
        const uint64_t v = ahead() >> (64 - n);
        at_ += n;
        return uint32_t(v);
    }
    int32_t take_signed(uint32_t n) { return n ? int32_t(take(n) << (32 - n)) >> (32 - n) : 0; }
    uint32_t zeros() {  // before the next one, which is passed over
        for (uint32_t n = 0;;) {
            const auto here = uint32_t(std::countl_zero(ahead()));
            if (here < 56) return at_ += here + 1, n + here;
            at_ += 56, n += 56;
            if (over()) return n;
        }
    }

private:
    uint64_t ahead() const {  // at least 56 bits, from the top
        const size_t byte = size_t(at_ >> 3);
        uint64_t v = 0;
        for (size_t i = 0; i < 8; ++i) v = v << 8 | (byte + i < from_.size() ? from_[byte + i] : 0);
        return v << (at_ & 7);
    }
    std::span<const uint8_t> from_;
    uint64_t at_ = 0;
};

struct Header {
    uint32_t number = 0, block = 0, assignment = 0, bits = 0, bytes = 0;
};
constexpr auto kCrc = [] {
    std::array<uint8_t, 256> table{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t v = i;
        for (int k = 0; k < 8; ++k) v = v & 128 ? v << 1 ^ 0x107 : v << 1;
        table[i] = uint8_t(v);
    }
    return table;
}();
bool read_header(std::span<const uint8_t> file, const FlacFile& flac, Header* h) {
    if (file.size() < 6 || file[0] != 0xFF || file[1] != 0xF8) return false;
    Bits b(file);
    b.take(16);
    const uint32_t block = b.take(4), rate = b.take(4), assignment = b.take(4), bits = b.take(3);
    if (b.take(1) || !block || rate == 15 || assignment > 10 || bits == 3) return false;
    // The number, as UTF-8 writes one.
    uint32_t number = b.take(8);
    if (number >= 0x80) {
        const int more = std::countl_one(uint8_t(number)) - 1;
        if (more < 1 || more > 5) return false;
        number &= 0x3Fu >> more;
        for (int i = 0; i < more; ++i) {
            const uint32_t next = b.take(8);
            if (next >> 6 != 2) return false;
            number = number << 6 | (next & 63);
        }
    }
    h->number = number;
    h->block = block == 1   ? 192
               : block < 6  ? 576u << (block - 2)
               : block == 6 ? b.take(8) + 1
               : block == 7 ? b.take(16) + 1
                            : 256u << (block - 8);
    if (rate == 12) b.take(8);
    if (rate == 13 || rate == 14) b.take(16);
    constexpr uint32_t kBits[] = {0, 8, 12, 0, 16, 20, 24, 32};
    h->bits = bits ? kBits[bits] : flac.bits;
    h->assignment = assignment;
    const auto size = size_t(b.at() / 8);
    if (size >= file.size()) return false;
    uint8_t crc = 0;
    for (size_t i = 0; i < size; ++i) crc = kCrc[crc ^ file[i]];
    h->bytes = uint32_t(size + 1);
    return crc == file[size] && h->bits == flac.bits && (assignment < 8 ? assignment + 1 : 2) == flac.channels && h->block <= flac.block;
}

bool residual(Bits& b, uint32_t order, std::span<int32_t> out) {
    const uint32_t method = b.take(2), parts = b.take(4), width = method ? 5 : 4;
    if (method > 1) return false;
    const size_t each = out.size() >> parts;
    if (each << parts != out.size() || each < order) return false;
    size_t at = order;
    for (uint32_t p = 0; p < 1u << parts; ++p) {
        const uint32_t rice = b.take(width);
        const bool plain = rice == (1u << width) - 1;
        const uint32_t size = plain ? b.take(5) : 0;
        for (const size_t end = (p + 1) * each; at < end; ++at) {
            if (plain) {
                out[at] = b.take_signed(size);
                continue;
            }
            const uint32_t high = b.zeros(), v = high << rice | b.take(rice);
            out[at] = int32_t(v >> 1) ^ -int32_t(v & 1);
        }
        if (b.over()) return false;
    }
    return true;
}
bool subframe(Bits& b, uint32_t bits, std::span<int32_t> out) {
    if (b.take(1)) return false;
    const uint32_t kind = b.take(6), wasted = b.take(1) ? b.zeros() + 1 : 0;
    if (wasted >= bits) return false;
    bits -= wasted;
    if (kind == 0) {
        std::ranges::fill(out, b.take_signed(bits));
    } else if (kind == 1) {
        for (int32_t& v : out) v = b.take_signed(bits);
    } else {
        const bool fixed = kind >= 8 && kind <= 12;
        if (!fixed && kind < 32) return false;
        const uint32_t order = fixed ? kind - 8 : kind - 31;
        if (order > out.size()) return false;
        for (uint32_t i = 0; i < order; ++i) out[i] = b.take_signed(bits);
        std::array<int32_t, 32> by{};
        uint32_t shift = 0;
        if (fixed) {
            constexpr int32_t kFixed[5][4] = {{}, {1}, {2, -1}, {3, -3, 1}, {4, -6, 4, -1}};
            std::ranges::copy(kFixed[order], by.begin());
        } else {
            const uint32_t precision = b.take(4) + 1;
            shift = b.take(5);
            if (precision == 16 || shift > 15) return false;
            for (uint32_t i = 0; i < order; ++i) by[i] = b.take_signed(precision);
        }
        if (!residual(b, order, out)) return false;
        for (size_t n = order; n < out.size(); ++n) {
            int64_t sum = 0;
            for (uint32_t i = 0; i < order; ++i) sum += int64_t(by[i]) * out[n - 1 - i];
            out[n] = int32_t(uint32_t(out[n]) + uint32_t(sum >> shift));
        }
    }
    if (wasted)
        for (int32_t& v : out) v = int32_t(uint32_t(v) << wasted);
    return !b.over();
}

}  // namespace

bool read_flac(std::span<const uint8_t> file, FlacFile* out, std::string* why) {
    *out = {};
    if (file.size() < 42 || std::memcmp(file.data(), "fLaC", 4) != 0 || (file[4] & 127)) return *why = "not a FLAC file", false;
    Bits b(file.subspan(8));
    const uint32_t least = b.take(16);
    out->block = b.take(16);
    b.take(24), b.take(24);
    out->rate = b.take(20), out->channels = b.take(3) + 1, out->bits = b.take(5) + 1;
    const uint64_t samples = uint64_t(b.take(4)) << 32 | b.take(32);
    if (least != out->block || out->block < 16) return *why = "a FLAC file in blocks of many sizes", false;
    if (out->channels > 2) return *why = "a FLAC file of more than two channels", false;
    if (out->bits < 8 || out->bits > 24 || !out->rate) return *why = "a FLAC file of an unusual kind", false;
    size_t at = 4;
    for (bool last = false; !last;) {
        if (file.size() - at < 4) return *why = "a FLAC file without its sound", false;
        last = file[at] & 128;
        const size_t size = size_t(file[at + 1]) << 16 | size_t(file[at + 2]) << 8 | file[at + 3];
        if (file.size() - at - 4 < size) return *why = "a FLAC file without its sound", false;
        at += 4 + size;
    }
    // No frame tells how long it is: the next one's head is looked for, and told from chance by its checksum and number.
    uint32_t ends = 0;
    while (at + 6 <= file.size()) {
        const void* const found = std::memchr(&file[at], 0xFF, file.size() - at);
        if (!found) break;
        at = size_t(static_cast<const uint8_t*>(found) - file.data());
        Header h;
        if (read_header(file.subspan(at), *out, &h) && h.number == out->frames.size()) {
            out->frames.push_back(uint32_t(at));
            ends = h.block;
            at += h.bytes;
        } else {
            ++at;
        }
    }
    if (out->frames.empty()) return *why = "a FLAC file without its sound", false;
    const uint64_t there = uint64_t(out->frames.size() - 1) * out->block + ends, all = samples ? std::min(samples, there) : there;
    if (all > std::numeric_limits<uint32_t>::max() / 2) return *why = "a FLAC file that is too long", false;
    out->samples = uint32_t(all);
    return true;
}

void decode_flac(const FlacFile& flac, std::span<const uint8_t> file, uint32_t n, int16_t* out) {
    std::fill_n(out, 2 * size_t(flac.block), int16_t(0));
    const size_t from = flac.frames[n], end = n + 1 < flac.frames.size() ? flac.frames[n + 1] : file.size();
    const auto frame = file.subspan(from, end - from);
    Header h;
    if (!read_header(frame, flac, &h)) return;
    Bits b(frame.subspan(h.bytes));
    std::vector<int32_t> both(2 * size_t(h.block));
    const std::span<int32_t> one = std::span(both).first(h.block), two = std::span(both).subspan(h.block);
    // (The difference of the two sides takes a bit more.)
    if (!subframe(b, h.bits + (h.assignment == 9), one)) return;
    if (flac.channels == 2 && !subframe(b, h.bits + (h.assignment == 8 || h.assignment == 10), two)) return;
    for (size_t i = 0; i < h.block; ++i) {
        int64_t left = one[i], right = flac.channels == 2 ? two[i] : left;
        if (h.assignment == 8) {
            right = left - right;
        } else if (h.assignment == 9) {
            left += right;
        } else if (h.assignment == 10) {
            const int64_t side = right, twice = left * 2 | (side & 1);
            left = (twice + side) >> 1, right = (twice - side) >> 1;
        }
        const auto as_16 = [&](int64_t v) {
            const int64_t whole = flac.bits <= 16 ? v * (int64_t(1) << (16 - flac.bits)) : v >> (flac.bits - 16);
            return int16_t(std::clamp<int64_t>(whole, -32768, 32767));
        };
        out[2 * i] = as_16(left), out[2 * i + 1] = as_16(right);
    }
}

}  // namespace qilin::audio
