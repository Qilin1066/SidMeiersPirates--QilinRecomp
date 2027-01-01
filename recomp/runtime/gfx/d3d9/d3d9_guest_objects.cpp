#include "d3d9_guest_objects.hpp"
#include "d3d9_abi.hpp"

#include <bit>
#include <cmath>
#include <cstring>
#include <utility>
namespace pirates::d3d9 {
namespace {

constexpr std::uint32_t arena_alignment = 64;

constexpr std::uint32_t blocks(std::uint32_t texels, std::uint32_t extent) noexcept {
    return (texels + extent - 1) / extent;
}

std::uint32_t read_word(std::span<const std::byte> bytes, std::size_t offset) noexcept {
    std::uint32_t value{};
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}

std::uint32_t read_half(std::span<const std::byte> bytes, std::size_t offset) noexcept {
    std::uint16_t value{};
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}

// Scales an unsigned field of up to ten bits to eight.
constexpr std::uint32_t to_byte(std::uint32_t value, std::uint32_t bits) noexcept {
    const auto maximum = (1u << bits) - 1;
    return ((value & maximum) * 255 + maximum / 2) / maximum;
}

constexpr std::uint32_t from_byte(std::uint32_t value, std::uint32_t bits) noexcept {
    const auto maximum = (1u << bits) - 1;
    return ((value & 255) * maximum + 127) / 255;
}

} // namespace

GuestArena::GuestArena(std::uint32_t begin, std::uint32_t size) { add(begin, size); }

void GuestArena::add(std::uint32_t begin, std::uint32_t size) {
    const auto aligned = (begin + arena_alignment - 1) & ~(arena_alignment - 1);
    const auto lost = aligned - begin;
    if (size > lost + arena_alignment) {
        free_.emplace(aligned, (size - lost) & ~(arena_alignment - 1));
    }
}

std::optional<std::uint32_t> GuestArena::allocate(std::size_t size) {
    if (!size || size > 0xffffffffu - arena_alignment) {
        return std::nullopt;
    }
    const auto needed = (static_cast<std::uint32_t>(size) + arena_alignment - 1) & ~(arena_alignment - 1);
    const auto hole = std::ranges::find_if(free_, [&](const auto& entry) { return entry.second >= needed; });
    if (hole == free_.end()) {
        return std::nullopt;
    }
    const auto [address, available] = *hole;
    used_.emplace(address, needed);
    free_.erase(hole);
    if (available > needed) {
        free_.emplace(address + needed, available - needed);
    }
    return address;
}

void GuestArena::release(std::uint32_t address) {
    const auto used = used_.find(address);
    if (used == used_.end()) {
        return;
    }
    auto size = used->second;
    used_.erase(used);
    auto next = free_.lower_bound(address);
    if (next != free_.end() && next->first == address + size) {
        size += next->second;
        next = free_.erase(next);
    }
    if (next != free_.begin()) {
        const auto previous = std::prev(next);
        if (previous->first + previous->second == address) {
            previous->second += size;
            return;
        }
    }
    free_.emplace(address, size);
}

Box full_box(const LevelLayout& layout) noexcept {
    return {0, 0, layout.width, layout.height, 0, layout.depth};
}

Box merge(const Box& left, const Box& right) noexcept {
    return {std::min(left.left, right.left), std::min(left.top, right.top), std::max(left.right, right.right),
            std::max(left.bottom, right.bottom), std::min(left.front, right.front), std::max(left.back, right.back)};
}

Box scale_box(const Box& box, std::uint32_t level, const LevelLayout& layout, std::uint32_t block) noexcept {
    const auto range = [&](std::uint32_t first, std::uint32_t last, std::uint32_t limit, std::uint32_t unit) {
        const auto begin = std::min((first >> level) / unit * unit, (limit - 1) / unit * unit);
        const auto covered = ((std::uint64_t{last} + (std::uint64_t{1} << level) - 1) >> level) + unit - 1;
        const auto end = std::min(static_cast<std::uint32_t>(covered) / unit * unit, limit);
        return std::pair{begin, std::max(end, begin + 1)};
    };
    const auto [left, right] = range(box.left, box.right, layout.width, block);
    const auto [top, bottom] = range(box.top, box.bottom, layout.height, block);
    const auto [front, back] = range(box.front, box.back, layout.depth, 1);
    return {left, top, right, bottom, front, back};
}

BoxBytes box_bytes(const Box& box, const LevelLayout& layout, const FormatInfo& format) noexcept {
    const auto extent = format.block_extent;
    return {std::size_t{box.front} * layout.slice_pitch + std::size_t{box.top / extent} * layout.row_pitch +
                std::size_t{box.left / extent} * format.block_bytes,
            std::size_t{blocks(box.right - box.left, extent)} * format.block_bytes,
            blocks(box.bottom - box.top, extent), box.back - box.front};
}

bool convert_to_bgra(std::uint32_t format, std::span<const std::byte> pixels, std::span<std::byte> bgra) {
    const auto count = bgra.size() / 4;
    const auto store = [&](std::size_t index, std::uint32_t a, std::uint32_t r, std::uint32_t g, std::uint32_t b) {
        const auto value = a << 24 | r << 16 | g << 8 | b;
        std::memcpy(bgra.data() + index * 4, &value, sizeof(value));
    };
    switch (format) {
    case D3DFMT_A8R8G8B8:
    case D3DFMT_X8R8G8B8:
        if (pixels.size() < bgra.size()) {
            return false;
        }
        std::memcpy(bgra.data(), pixels.data(), bgra.size());
        return true;
    case D3DFMT_R5G6B5:
    case D3DFMT_X1R5G5B5:
    case D3DFMT_A1R5G5B5:
        if (pixels.size() < count * 2) {
            return false;
        }
        for (std::size_t index = 0; index < count; ++index) {
            const auto value = read_half(pixels, index * 2);
            if (format == D3DFMT_R5G6B5) {
                store(index, 255, to_byte(value >> 11, 5), to_byte(value >> 5, 6), to_byte(value, 5));
            } else {
                store(index, format == D3DFMT_A1R5G5B5 && !(value >> 15) ? 0u : 255u, to_byte(value >> 10, 5),
                      to_byte(value >> 5, 5), to_byte(value, 5));
            }
        }
        return true;
    case D3DFMT_A2R10G10B10:
        if (pixels.size() < count * 4) {
            return false;
        }
        for (std::size_t index = 0; index < count; ++index) {
            const auto value = read_word(pixels, index * 4);
            store(index, to_byte(value >> 30, 2), to_byte(value >> 20, 10), to_byte(value >> 10, 10),
                  to_byte(value, 10));
        }
        return true;
    default:
        return false;
    }
}

Texel encode_texel(std::uint32_t format, std::uint32_t argb) noexcept {
    const auto a = argb >> 24;
    const auto r = argb >> 16 & 255;
    const auto g = argb >> 8 & 255;
    const auto b = argb & 255;
    const auto packed = [](std::uint32_t value, std::size_t size) {
        Texel result{.size = size};
        std::memcpy(result.bytes.data(), &value, size);
        return result;
    };
    switch (format) {
    case D3DFMT_A8R8G8B8: return packed(argb, 4);
    case D3DFMT_X8R8G8B8: return packed(argb | 0xff000000u, 4);
    case D3DFMT_A8B8G8R8: return packed(a << 24 | b << 16 | g << 8 | r, 4);
    case D3DFMT_X8B8G8R8: return packed(0xff000000u | b << 16 | g << 8 | r, 4);
    case D3DFMT_R8G8B8: return packed(argb, 3);
    case D3DFMT_R5G6B5: return packed(from_byte(r, 5) << 11 | from_byte(g, 6) << 5 | from_byte(b, 5), 2);
    case D3DFMT_X1R5G5B5:
        return packed(0x8000u | from_byte(r, 5) << 10 | from_byte(g, 5) << 5 | from_byte(b, 5), 2);
    case D3DFMT_A1R5G5B5:
        return packed(from_byte(a, 1) << 15 | from_byte(r, 5) << 10 | from_byte(g, 5) << 5 | from_byte(b, 5), 2);
    case D3DFMT_A4R4G4B4:
        return packed(from_byte(a, 4) << 12 | from_byte(r, 4) << 8 | from_byte(g, 4) << 4 | from_byte(b, 4), 2);
    case D3DFMT_X4R4G4B4: return packed(0xf000u | from_byte(r, 4) << 8 | from_byte(g, 4) << 4 | from_byte(b, 4), 2);
    case D3DFMT_A2R10G10B10:
        return packed(from_byte(a, 2) << 30 | from_byte(r, 10) << 20 | from_byte(g, 10) << 10 | from_byte(b, 10), 4);
    case D3DFMT_A8: return packed(a, 1);
    default: return {};
    }
}

} // namespace pirates::d3d9
