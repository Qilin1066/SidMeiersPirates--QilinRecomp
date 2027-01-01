// Mouse pointers from files: .cur (and .ico) images of 1, 4, 8, 24 or 32 bits a pixel, and .ani animations of them.
#include <algorithm>
#include <cstring>

#include "win32_window.hpp"

namespace qilin::host::win {
namespace {

struct Bytes {
    const uint8_t* data;
    size_t size;
    uint32_t u8(size_t at) const { return at < size ? data[at] : 0; }
    uint32_t u16(size_t at) const { return u8(at) | u8(at + 1) << 8; }
    uint32_t u32(size_t at) const { return u16(at) | u16(at + 2) << 16; }
    bool is(size_t at, const char* four) const { return at + 4 <= size && std::memcmp(data + at, four, 4) == 0; }
    Bytes part(size_t at, size_t n) const {
        return at >= size ? Bytes{data, 0} : Bytes{data + at, std::min(n, size - at)};
    }
};

// The colours from the bottom up, each row filled to 32 bits, then a mask of one bit: set where nothing is drawn.
bool read_image(Bytes b, CursorImage::Frame& out) {
    const uint32_t header = b.u32(0), width = b.u32(4), height = b.u32(8) / 2, bits = b.u16(14), packing = b.u32(16);
    if (header < 40 || !width || !height || width > 256 || height > 256 || packing) return false;
    if (bits != 1 && bits != 4 && bits != 8 && bits != 24 && bits != 32) return false;
    const uint32_t used = b.u32(32), colours = bits > 8 ? 0 : used ? std::min(used, 1u << bits) : 1u << bits;
    const size_t palette = header, pixels = palette + 4 * size_t(colours);
    const size_t row = (size_t(width) * bits + 31) / 32 * 4, mask_row = (size_t(width) + 31) / 32 * 4;
    const size_t mask = pixels + row * height;
    if (mask > b.size) return false;
    out.width = width, out.height = height;
    out.rgba.assign(size_t(width) * height * 4, 0);
    bool any_alpha = false;
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            uint8_t* to = &out.rgba[(size_t(height - 1 - y) * width + x) * 4];
            const size_t from = pixels + row * y;
            size_t colour = 0;
            if (bits <= 8) {
                const uint32_t bit = x * bits;
                const uint32_t index = b.u8(from + bit / 8) >> (8 - bits - bit % 8) & ((1u << bits) - 1);
                colour = palette + 4 * size_t(index);
            } else {
                colour = from + size_t(x) * bits / 8;
            }
            to[0] = uint8_t(b.u8(colour + 2)), to[1] = uint8_t(b.u8(colour + 1)), to[2] = uint8_t(b.u8(colour));
            to[3] = bits == 32 ? uint8_t(b.u8(colour + 3)) : 0;
            any_alpha = any_alpha || to[3];
        }
    }
    if (any_alpha) return true;
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) {
            uint8_t* to = &out.rgba[(size_t(height - 1 - y) * width + x) * 4];
            const bool clear = (b.u8(mask + mask_row * y + x / 8) >> (7 - x % 8) & 1) != 0;
            // (A colour under the mask turns the screen's over, which a picture can't: drawn as it is.)
            to[3] = clear && !(to[0] | to[1] | to[2]) ? 0 : 255;
        }
    return true;
}

// The largest picture of up to 32 pixels, of those the one with the most colours, as Windows takes.
bool read_icon(Bytes b, CursorImage::Frame& out) {
    if (b.u16(0) || (b.u16(2) != 1 && b.u16(2) != 2)) return false;
    uint32_t best = 0, best_score = 0;
    for (uint32_t i = 0; i < b.u16(4); ++i) {
        const size_t at = 6 + 16 * size_t(i);
        const uint32_t width = b.u8(at) ? b.u8(at) : 256, bits = b.u16(b.u32(at + 12) + size_t(14));
        const uint32_t score = (width <= 32 ? width * 64 : 1) + bits;
        if (score > best_score) best = i, best_score = score;
    }
    const size_t at = 6 + 16 * size_t(best);
    if (!best_score || !read_image(b.part(b.u32(at + 12), b.u32(at + 8)), out)) return false;
    if (b.u16(2) == 2) out.hot_x = b.u16(at + 4), out.hot_y = b.u16(at + 6);
    return true;
}

// RIFF "ACON": "anih" has the numbers, "rate" and "seq " may have each step's time and frame, "LIST" "fram" the icons.
void read_chunks(Bytes b, CursorImage& out, uint32_t& steps, uint32_t& ticks) {
    for (size_t at = 0; at + 8 <= b.size;) {
        const size_t size = b.u32(at + 4);
        const Bytes chunk = b.part(at + 8, size);
        if (b.is(at, "anih")) {
            steps = std::min(chunk.u32(8), 4096u);
            ticks = chunk.u32(28);
        } else if (b.is(at, "rate")) {
            for (size_t i = 0; i + 4 <= chunk.size; i += 4) out.ticks.push_back(chunk.u32(i));
        } else if (b.is(at, "seq ")) {
            for (size_t i = 0; i + 4 <= chunk.size; i += 4) out.order.push_back(chunk.u32(i));
        } else if (b.is(at, "LIST") && chunk.is(0, "fram")) {
            read_chunks(chunk.part(4, chunk.size), out, steps, ticks);
        } else if (b.is(at, "icon")) {
            CursorImage::Frame frame;
            if (read_icon(chunk, frame)) out.frames.push_back(std::move(frame));
        }
        at += 8 + size + (size & 1);
    }
}

}  // namespace

std::shared_ptr<const CursorImage> read_cursor(const std::vector<uint8_t>& file) {
    const Bytes b{file.data(), file.size()};
    auto image = std::make_shared<CursorImage>();
    if (b.is(0, "RIFF") && b.is(8, "ACON")) {
        uint32_t steps = 0, ticks = 0;
        read_chunks(b.part(12, b.size), *image, steps, ticks);
        if (image->frames.empty()) return nullptr;
        if (!steps) steps = uint32_t(image->frames.size());
        for (uint32_t i = uint32_t(image->order.size()); i < steps; ++i) image->order.push_back(i);
        for (uint32_t& i : image->order) i %= uint32_t(image->frames.size());
        image->ticks.resize(image->order.size(), ticks);
        for (uint32_t& t : image->ticks) t = std::max(t, 1u);
        return image;
    }
    image->frames.resize(1);
    if (!read_icon(b, image->frames[0])) return nullptr;
    image->order = {0};
    image->ticks = {1};
    return image;
}

}  // namespace qilin::host::win
