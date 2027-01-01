#include "d3d9_state.hpp"

#include <algorithm>
#include <bit>
#include <limits>

namespace pirates::d3d9 {
namespace {

constexpr std::uint32_t four_cc(char a, char b, char c, char d) noexcept {
    return static_cast<std::uint32_t>(static_cast<unsigned char>(a)) |
           static_cast<std::uint32_t>(static_cast<unsigned char>(b)) << 8 |
           static_cast<std::uint32_t>(static_cast<unsigned char>(c)) << 16 |
           static_cast<std::uint32_t>(static_cast<unsigned char>(d)) << 24;
}

} // namespace

std::optional<FormatInfo> format_info(std::uint32_t format) noexcept {
    constexpr auto color = [](std::uint32_t bytes, bool alpha = false) {
        return FormatInfo{.block_bytes = bytes, .alpha = alpha};
    };
    constexpr auto depth = [](std::uint32_t bytes, bool stencil = false) {
        return FormatInfo{.block_bytes = bytes, .depth = true, .stencil = stencil};
    };
    constexpr auto compressed = [](std::uint32_t bytes) {
        return FormatInfo{.block_bytes = bytes, .block_extent = 4, .alpha = true};
    };
    switch (format) {
    case 20: return color(3);        // R8G8B8
    case 21: return color(4, true);  // A8R8G8B8
    case 22: return color(4);        // X8R8G8B8
    case 23: return color(2);        // R5G6B5
    case 24: return color(2);        // X1R5G5B5
    case 25: return color(2, true);  // A1R5G5B5
    case 26: return color(2, true);  // A4R4G4B4
    case 27: return color(1);        // R3G3B2
    case 28: return color(1, true);  // A8
    case 29: return color(2, true);  // A8R3G3B2
    case 30: return color(2);        // X4R4G4B4
    case 31: return color(4, true);  // A2B10G10R10
    case 32: return color(4, true);  // A8B8G8R8
    case 33: return color(4);        // X8B8G8R8
    case 34: return color(4);        // G16R16
    case 35: return color(4, true);  // A2R10G10B10
    case 36: return color(8, true);  // A16B16G16R16
    case 40: return color(2, true);  // A8P8
    case 41: return color(1);        // P8
    case 50: return color(1);        // L8
    case 51: return color(2, true);  // A8L8
    case 52: return color(1, true);  // A4L4
    case 60: return color(2);        // V8U8
    case 61: return color(2);        // L6V5U5
    case 62: return color(4);        // X8L8V8U8
    case 63: return color(4);        // Q8W8V8U8
    case 64: return color(4);        // V16U16
    case 67: return color(4, true);  // A2W10V10U10
    case 70: return depth(2);        // D16_LOCKABLE
    case 71: return depth(4);        // D32
    case 73: return depth(2, true);  // D15S1
    case 75: return depth(4, true);  // D24S8
    case 77: return depth(4);        // D24X8
    case 79: return depth(4, true);  // D24X4S4
    case 80: return depth(2);        // D16
    case 81: return color(2);        // L16
    case 82: return depth(4);        // D32F_LOCKABLE
    case 83: return depth(4, true);  // D24FS8
    case 84: return depth(4);        // D32_LOCKABLE
    case 85: return FormatInfo{.block_bytes = 1, .stencil = true}; // S8_LOCKABLE
    case 110: return color(8);       // Q16W16V16U16
    case 111: return color(2);       // R16F
    case 112: return color(4);       // G16R16F
    case 113: return color(8, true); // A16B16G16R16F
    case 114: return color(4);       // R32F
    case 115: return color(8);       // G32R32F
    case 116: return color(16, true); // A32B32G32R32F
    case 117: return color(2);       // CxV8U8
    case fine_color_format: return color(4);
    case four_cc('U', 'Y', 'V', 'Y'):
    case four_cc('Y', 'U', 'Y', '2'):
    case four_cc('R', 'G', 'B', 'G'):
    case four_cc('G', 'R', 'G', 'B'): return color(2);
    case four_cc('M', 'E', 'T', '1'): return color(8, true); // Two A8R8G8B8 elements.
    case four_cc('D', 'X', 'T', '1'): return compressed(8);
    case four_cc('D', 'X', 'T', '2'):
    case four_cc('D', 'X', 'T', '3'):
    case four_cc('D', 'X', 'T', '4'):
    case four_cc('D', 'X', 'T', '5'): return compressed(16);
    default: return std::nullopt; // Includes A1, whose texels are smaller than a byte, and the buffer formats.
    }
}

std::uint32_t full_mip_count(std::uint32_t width, std::uint32_t height, std::uint32_t depth) noexcept {
    if (!width || !height || !depth) {
        return 0;
    }
    return static_cast<std::uint32_t>(std::bit_width(std::max({width, height, depth})));
}

std::optional<LevelLayout> level_layout(const ImageDesc& description, std::uint32_t level) noexcept {
    const auto info = format_info(description.format);
    const auto full = full_mip_count(description.width, description.height, description.depth);
    if (!info || !description.levels || description.levels > full || level >= description.levels ||
        (description.kind != ImageKind::volume && description.depth != 1) ||
        (description.kind == ImageKind::cube && description.width != description.height)) {
        return std::nullopt;
    }
    LevelLayout layout{.width = std::max(description.width >> level, 1u),
                       .height = std::max(description.height >> level, 1u),
                       .depth = std::max(description.depth >> level, 1u)};
    const auto blocks = [&](std::uint32_t extent) {
        return (std::uint64_t{extent} + info->block_extent - 1) / info->block_extent;
    };
    // D3DLOCKED_RECT and D3DLOCKED_BOX hold both pitches as signed 32-bit integers.
    constexpr std::uint64_t pitch_limit = std::numeric_limits<std::int32_t>::max();
    const auto row = (blocks(layout.width) * info->block_bytes + 3) & ~std::uint64_t{3};
    if (row > pitch_limit) {
        return std::nullopt;
    }
    const auto slice = row * blocks(layout.height);
    if (slice > pitch_limit || slice > std::numeric_limits<std::size_t>::max() / layout.depth) {
        return std::nullopt;
    }
    layout.row_pitch = static_cast<std::uint32_t>(row);
    layout.slice_pitch = static_cast<std::uint32_t>(slice);
    layout.bytes = static_cast<std::size_t>(slice) * layout.depth;
    return layout;
}

namespace {

struct DeclarationType {
    std::uint8_t bytes;
    std::uint8_t components;
};
constexpr std::array<DeclarationType, 17> declaration_types{{
    {4, 1}, {8, 2}, {12, 3}, {16, 4},       // FLOAT1 to FLOAT4
    {4, 4}, {4, 4}, {4, 2}, {8, 4},         // D3DCOLOR, UBYTE4, SHORT2, SHORT4
    {4, 4}, {4, 2}, {8, 4}, {4, 2}, {8, 4}, // UBYTE4N, SHORT2N, SHORT4N, USHORT2N, USHORT4N
    {4, 3}, {4, 3}, {4, 2}, {8, 4},         // UDEC3, DEC3N, FLOAT16_2, FLOAT16_4
}};
constexpr std::uint8_t type_float1 = 0;
constexpr std::uint8_t type_float2 = 1;
constexpr std::uint8_t type_float3 = 2;
constexpr std::uint8_t type_float4 = 3;
constexpr std::uint8_t type_color = 4;
constexpr std::uint8_t type_ubyte4 = 5;

constexpr std::uint8_t usage_position = 0;
constexpr std::uint8_t usage_blend_weight = 1;
constexpr std::uint8_t usage_blend_indices = 2;
constexpr std::uint8_t usage_normal = 3;
constexpr std::uint8_t usage_point_size = 4;
constexpr std::uint8_t usage_texcoord = 5;
constexpr std::uint8_t usage_tess_factor = 8;
constexpr std::uint8_t usage_position_t = 9;
constexpr std::uint8_t usage_color = 10;
constexpr std::uint8_t usage_depth = 12;

} // namespace

std::optional<VertexLayout> layout_from_declaration(std::span<const DeclarationElement> elements) {
    constexpr DeclarationElement end_marker{.stream = 0xff, .type = 17};
    constexpr std::size_t maximum_elements = 64;
    const auto end = std::ranges::find(elements, end_marker);
    VertexLayout layout;
    layout.declaration.assign(elements.begin(), end);
    const auto& declaration = layout.declaration;
    if (declaration.size() > maximum_elements) {
        return std::nullopt;
    }
    bool position{};
    bool other_stream{};
    std::array<std::uint16_t, usage_depth + 1> seen{};
    std::uint32_t closed_streams{};
    for (std::size_t i = 0; i < declaration.size(); ++i) {
        const auto& element = declaration[i];
        // Every method but D3DDECLMETHOD_DEFAULT belongs to the tessellator, which the device does not offer.
        if (element.stream >= vertex_streams || element.offset % 4 || element.type >= declaration_types.size() ||
            element.method || element.usage > usage_depth || element.usage_index > 15) {
            return std::nullopt;
        }
        if (element.usage == usage_tess_factor && (element.type != type_float1 || element.usage_index)) {
            return std::nullopt;
        }
        const auto usage_bit = static_cast<std::uint16_t>(1u << element.usage_index);
        if (seen[element.usage] & usage_bit) {
            return std::nullopt;
        }
        seen[element.usage] |= usage_bit;
        if (i && declaration[i - 1].stream != element.stream) {
            closed_streams |= 1u << declaration[i - 1].stream;
        }
        if (closed_streams >> element.stream & 1u) {
            return std::nullopt; // The elements of one stream must be adjacent.
        }
        const auto type = declaration_types[element.type];
        auto& stride = layout.minimum_strides[element.stream];
        stride = std::max(stride, std::uint32_t{element.offset} + type.bytes);
        other_stream |= element.stream != 0;
        position |= element.usage == usage_position && !element.usage_index;
        layout.pretransformed |= element.usage == usage_position_t && !element.usage_index;
        if (element.usage == usage_texcoord && element.usage_index < texture_stages) {
            layout.texcoord_sizes |= (type.components - 1u) << element.usage_index * 2u;
        }
        if (const auto location = attribute_location(element.usage, element.usage_index)) {
            layout.elements.push_back({.stream = static_cast<std::uint8_t>(element.stream),
                                       .offset = element.offset,
                                       .type = element.type,
                                       .location = static_cast<std::uint8_t>(*location),
                                       .usage = static_cast<std::uint8_t>(element.usage)});
        }
    }
    if (layout.pretransformed && (position || other_stream)) {
        return std::nullopt;
    }
    return layout;
}

std::optional<VertexLayout> layout_from_fvf(std::uint32_t fvf) {
    constexpr std::uint32_t position_mask = 0x400e;
    constexpr std::uint32_t normal = 0x10;
    constexpr std::uint32_t point_size = 0x20;
    constexpr std::uint32_t diffuse = 0x40;
    constexpr std::uint32_t specular = 0x80;
    constexpr std::uint32_t last_beta_ubyte4 = 0x1000;
    constexpr std::uint32_t last_beta_color = 0x8000;
    constexpr std::uint32_t reserved = 0x2001;
    const auto sets = fvf >> 8 & 0xfu;
    if (fvf & reserved || sets > texture_stages) {
        return std::nullopt;
    }
    std::vector<DeclarationElement> elements;
    std::uint16_t offset{};
    const auto add = [&](std::uint8_t type, std::uint8_t usage, std::uint32_t index = 0) {
        elements.push_back({.offset = offset, .type = type, .usage = usage,
                            .usage_index = static_cast<std::uint8_t>(index)});
        offset = static_cast<std::uint16_t>(offset + declaration_types[type].bytes);
    };
    const auto position = fvf & position_mask;
    switch (position) {
    case 0: break; // Accepted by D3D9 for vertex shaders.
    case 2: add(type_float3, usage_position); break;
    case 4: add(type_float4, usage_position_t); break;
    case 0x4002: add(type_float4, usage_position); break;
    case 6: case 8: case 0xa: case 0xc: case 0xe: {
        add(type_float3, usage_position);
        const auto betas = (position - 4) / 2;
        // A fifth beta always holds the indices, even without a LASTBETA flag.
        const bool indices = betas == 5 || fvf & (last_beta_ubyte4 | last_beta_color);
        const auto weights = betas - (indices ? 1u : 0u);
        if (weights) {
            add(static_cast<std::uint8_t>(type_float1 + weights - 1), usage_blend_weight);
        }
        if (indices) {
            add(fvf & last_beta_ubyte4 ? type_ubyte4 : fvf & last_beta_color ? type_color : type_float1,
                usage_blend_indices);
        }
        break;
    }
    default: return std::nullopt;
    }
    if (fvf & normal) {
        add(type_float3, usage_normal);
    }
    if (fvf & point_size) {
        add(type_float1, usage_point_size);
    }
    if (fvf & diffuse) {
        add(type_color, usage_color);
    }
    if (fvf & specular) {
        add(type_color, usage_color, 1);
    }
    for (std::uint32_t set = 0; set < sets; ++set) {
        constexpr std::array types{type_float2, type_float3, type_float4, type_float1};
        add(types[fvf >> (16 + set * 2) & 3u], usage_texcoord, set);
    }
    if (elements.empty()) {
        return std::nullopt;
    }
    return layout_from_declaration(elements);
}

std::uint32_t fvf_stride(std::uint32_t fvf) noexcept {
    try {
        const auto layout = layout_from_fvf(fvf);
        return layout ? layout->minimum_strides[0] : 0;
    } catch (...) {
        return 0;
    }
}

std::optional<std::uint32_t> element_count(std::uint32_t primitive, std::uint32_t primitives) noexcept {
    std::uint64_t count{};
    switch (primitive) {
    case 1: count = primitives; break;                       // POINTLIST
    case 2: count = std::uint64_t{primitives} * 2; break;    // LINELIST
    case 3: count = std::uint64_t{primitives} + 1; break;    // LINESTRIP
    case 4: count = std::uint64_t{primitives} * 3; break;    // TRIANGLELIST
    case 5:                                                  // TRIANGLESTRIP
    case 6: count = std::uint64_t{primitives} + 2; break;    // TRIANGLEFAN
    default: return std::nullopt;
    }
    if (!primitives) {
        return 0;
    }
    return count <= std::numeric_limits<std::uint32_t>::max() ? std::optional{static_cast<std::uint32_t>(count)}
                                                              : std::nullopt;
}

} // namespace pirates::d3d9
