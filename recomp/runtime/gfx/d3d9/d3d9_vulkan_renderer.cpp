#include "d3d9_vulkan_renderer.hpp"
#include "d3d9_one_thread.hpp"
#include "d3d9_text.hpp"
#include "../make_ahead.hpp"
#include "host/texture_decode.hpp"
#include "load_cost.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <new>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace pirates::d3d9 {
namespace {

using Layout = vk::ImageLayout;
using Stage = vk::PipelineStageFlagBits2;
using Stages = vk::PipelineStageFlags2;
using Access = vk::AccessFlagBits2;
using Accesses = vk::AccessFlags2;
using Aspect = vk::ImageAspectFlagBits;
using Feature = vk::FormatFeatureFlagBits;
using Usage = vk::ImageUsageFlagBits;

constexpr std::uint32_t ok = 0;
constexpr std::uint32_t invalid_call = 0x8876086c;
constexpr std::uint32_t not_available = 0x8876086a;
constexpr std::uint32_t out_of_video_memory = 0x8876017c;
constexpr std::uint32_t device_lost = 0x88760868;

constexpr std::size_t frames_in_flight = 3;
constexpr vk::DeviceSize upload_chunk_size = 4u << 20;
constexpr vk::DeviceSize frame_upload_limit = 96u << 20;
constexpr std::size_t spare_chunks = 4;
constexpr vk::DeviceSize memory_block_size = 64u << 20;
constexpr std::uint32_t given_up_after = 30; // Seconds for one submission.
constexpr std::uint32_t sets_per_pool = 256;
constexpr std::size_t sampler_limit = 1024;
constexpr std::size_t recipe_limit = 8192;
constexpr std::uint32_t texture_binding = 2;

class Refusal : public std::runtime_error {
public:
    explicit Refusal(const std::string& message, std::uint32_t code = invalid_call)
        : std::runtime_error(message), code_(code) {}
    [[nodiscard]] std::uint32_t code() const noexcept { return code_; }

private:
    std::uint32_t code_;
};

constexpr std::uint32_t four_cc(char a, char b, char c, char d) {
    return static_cast<std::uint32_t>(a) | static_cast<std::uint32_t>(b) << 8 | static_cast<std::uint32_t>(c) << 16 |
           static_cast<std::uint32_t>(d) << 24;
}

std::string format_name(std::uint32_t format) {
    if (format > 0xffffff) {
        std::string name;
        for (std::uint32_t shift = 0; shift < 32; shift += 8) {
            const auto letter = static_cast<char>(format >> shift & 0x7f);
            name += letter >= ' ' ? letter : '?';
        }
        return text("D3DFORMAT '{}'", name);
    }
    return text("D3DFORMAT {}", format);
}

// ---- Formats

enum class Conversion : std::uint8_t { none, bgr24, depth24, depth15, depth32, dxt, a4l4, l16 };

struct PixelFormat {
    vk::Format format{vk::Format::eUndefined};
    vk::Format srgb{vk::Format::eUndefined};
    vk::ComponentMapping swizzle{};
    std::uint32_t guest_bytes{}; // Per texel or 4x4 block in D3D9 memory.
    std::uint32_t host_bytes{};  // The same in Vulkan buffer copies of the color or depth aspect.
    std::uint32_t block{1};
    bool alpha{};
    bool renderable{};           // The attachment layout matches the sampled channels.
    bool depth{};
    bool stencil{};
    std::uint32_t stencil_mask{};
    Conversion conversion{};

    // Blocks in D3D9 memory and plain texels in the image, whose host_bytes are a texel's.
    [[nodiscard]] bool decoded() const { return conversion == Conversion::dxt; }
    [[nodiscard]] vk::ImageAspectFlags aspects() const {
        if (!depth) {
            return Aspect::eColor;
        }
        return stencil ? Aspect::eDepth | Aspect::eStencil : vk::ImageAspectFlags{Aspect::eDepth};
    }
};

constexpr vk::ComponentMapping mapping(vk::ComponentSwizzle r, vk::ComponentSwizzle g, vk::ComponentSwizzle b,
                                       vk::ComponentSwizzle a) {
    return {.r = r, .g = g, .b = b, .a = a};
}

// A device without BC textures (the Raspberry Pi's, most phones') gets them decoded. The formats that Vulkan leaves to
// the device to have, where D3D9 games count on them, have another in their place: `has` tells.
template <class Has>
std::optional<PixelFormat> color_format(std::uint32_t format, bool block_textures, const Has& has) {
    using F = vk::Format;
    using S = vk::ComponentSwizzle;
    constexpr auto same = S::eIdentity;
    constexpr auto opaque = mapping(same, same, same, S::eOne);
    const auto plain = [opaque](F host, std::uint32_t bytes, bool alpha, F srgb = F::eUndefined) {
        return PixelFormat{.format = host, .srgb = srgb, .swizzle = alpha ? vk::ComponentMapping{} : opaque,
                           .guest_bytes = bytes, .host_bytes = bytes, .alpha = alpha, .renderable = true};
    };
    const auto mapped = [](F host, std::uint32_t bytes, vk::ComponentMapping swizzle, bool alpha) {
        return PixelFormat{.format = host, .swizzle = swizzle, .guest_bytes = bytes, .host_bytes = bytes,
                           .alpha = alpha};
    };
    // Channels that a D3D9 format lacks read as one.
    const auto one_channel = [&](F host, std::uint32_t bytes) {
        auto result = mapped(host, bytes, mapping(same, S::eOne, S::eOne, S::eOne), false);
        result.renderable = true;
        return result;
    };
    const auto two_channels = [&](F host, std::uint32_t bytes) {
        auto result = mapped(host, bytes, mapping(same, same, S::eOne, S::eOne), false);
        result.renderable = true;
        return result;
    };
    const auto blocks = [block_textures](F host, F srgb, std::uint32_t bytes) {
        if (!block_textures) {
            return PixelFormat{.format = F::eR8G8B8A8Unorm, .srgb = F::eR8G8B8A8Srgb, .guest_bytes = bytes,
                               .host_bytes = 4, .block = 4, .alpha = true, .conversion = Conversion::dxt};
        }
        return PixelFormat{.format = host, .srgb = srgb, .guest_bytes = bytes, .host_bytes = bytes, .block = 4,
                           .alpha = true};
    };
    switch (format) {
    case 20: { // R8G8B8
        auto result = plain(F::eB8G8R8A8Unorm, 4, false, F::eB8G8R8A8Srgb);
        result.guest_bytes = 3;
        result.conversion = Conversion::bgr24;
        return result;
    }
    case 21: return plain(F::eB8G8R8A8Unorm, 4, true, F::eB8G8R8A8Srgb);
    case 22: return plain(F::eB8G8R8A8Unorm, 4, false, F::eB8G8R8A8Srgb);
    case 23: return plain(F::eR5G6B5UnormPack16, 2, false);
    case 24: return plain(F::eA1R5G5B5UnormPack16, 2, false);
    case 25: return plain(F::eA1R5G5B5UnormPack16, 2, true);
    case 26: return mapped(F::eB4G4R4A4UnormPack16, 2, mapping(S::eG, S::eR, S::eA, S::eB), true);
    case 28: return mapped(F::eR8Unorm, 1, mapping(S::eZero, S::eZero, S::eZero, S::eR), true);
    case 30: return mapped(F::eB4G4R4A4UnormPack16, 2, mapping(S::eG, S::eR, S::eA, S::eOne), false);
    case 31: return plain(F::eA2B10G10R10UnormPack32, 4, true);
    case fine_color_format: return plain(F::eA2B10G10R10UnormPack32, 4, false);
    case 32: return plain(F::eR8G8B8A8Unorm, 4, true, F::eR8G8B8A8Srgb);
    case 33: return plain(F::eR8G8B8A8Unorm, 4, false, F::eR8G8B8A8Srgb);
    case 34: return two_channels(F::eR16G16Unorm, 4);
    case 35: return plain(F::eA2R10G10B10UnormPack32, 4, true);
    case 36: return plain(F::eR16G16B16A16Unorm, 8, true);
    case 50: return mapped(F::eR8Unorm, 1, mapping(S::eR, S::eR, S::eR, S::eOne), false);
    case 51: return mapped(F::eR8G8Unorm, 2, mapping(S::eR, S::eR, S::eR, S::eG), true);
    case 52: {
        auto result = mapped(F::eR4G4UnormPack8, 1, mapping(S::eG, S::eG, S::eG, S::eR), true);
        if (!has(result.format)) {
            result.format = F::eR8G8Unorm, result.host_bytes = 2, result.conversion = Conversion::a4l4;
        }
        return result;
    }
    case 60: return mapped(F::eR8G8Snorm, 2, mapping(same, same, S::eOne, S::eOne), false);
    case 63: return mapped(F::eR8G8B8A8Snorm, 4, {}, true);
    case 64: return mapped(F::eR16G16Snorm, 4, mapping(same, same, S::eOne, S::eOne), false);
    case 81: {
        auto result = mapped(F::eR16Unorm, 2, mapping(S::eR, S::eR, S::eR, S::eOne), false);
        if (!has(result.format)) {
            result.format = F::eR8Unorm, result.host_bytes = 1, result.conversion = Conversion::l16;
        }
        return result;
    }
    case 111: return one_channel(F::eR16Sfloat, 2);
    case 112: return two_channels(F::eR16G16Sfloat, 4);
    case 113: return plain(F::eR16G16B16A16Sfloat, 8, true);
    case 114: return one_channel(F::eR32Sfloat, 4);
    case 115: return two_channels(F::eR32G32Sfloat, 8);
    case 116: return plain(F::eR32G32B32A32Sfloat, 16, true);
    case four_cc('D', 'X', 'T', '1'): return blocks(F::eBc1RgbaUnormBlock, F::eBc1RgbaSrgbBlock, 8);
    case four_cc('D', 'X', 'T', '2'):
    case four_cc('D', 'X', 'T', '3'): return blocks(F::eBc2UnormBlock, F::eBc2SrgbBlock, 16);
    case four_cc('D', 'X', 'T', '4'):
    case four_cc('D', 'X', 'T', '5'): return blocks(F::eBc3UnormBlock, F::eBc3SrgbBlock, 16);
    default: return std::nullopt;
    }
}

// Stencil copies always use one byte per texel, so host_bytes covers only the depth aspect.
std::optional<PixelFormat> depth_format(std::uint32_t format, const vk::raii::PhysicalDevice& physical) {
    using F = vk::Format;
    const auto usable = [&](F candidate) {
        return static_cast<bool>(physical.getFormatProperties(candidate).optimalTilingFeatures &
                                 Feature::eDepthStencilAttachment);
    };
    const auto packed = usable(F::eD24UnormS8Uint) ? F::eD24UnormS8Uint : F::eD32SfloatS8Uint;
    const auto make = [](F host, std::uint32_t guest_bytes, std::uint32_t stencil_mask, Conversion conversion) {
        return PixelFormat{.format = host, .guest_bytes = guest_bytes, .host_bytes = host == F::eD16Unorm ? 2u : 4u,
                           .depth = true, .stencil = stencil_mask != 0, .stencil_mask = stencil_mask,
                           .conversion = conversion};
    };
    switch (format) {
    case 70: // D16_LOCKABLE
    case 80: return make(F::eD16Unorm, 2, 0, Conversion::none);
    case 71: return make(F::eD32Sfloat, 4, 0, Conversion::depth32);
    case 73: return make(packed, 2, 1, Conversion::depth15);
    case 75: return make(packed, 4, 0xff, Conversion::depth24);
    case 77:
        return make(usable(F::eX8D24UnormPack32) ? F::eX8D24UnormPack32 : F::eD32Sfloat, 4, 0, Conversion::depth24);
    case 79: return make(packed, 4, 0x0f, Conversion::depth24);
    case 82: return make(F::eD32Sfloat, 4, 0, Conversion::none); // D32F_LOCKABLE
    default: return std::nullopt;
    }
}

bool float_depth(vk::Format format) {
    return format == vk::Format::eD32Sfloat || format == vk::Format::eD32SfloatS8Uint;
}

template <class Value>
Value load(const std::byte* from) {
    Value value;
    std::memcpy(&value, from, sizeof(value));
    return value;
}

template <class Value>
void store(std::byte* to, Value value) {
    std::memcpy(to, &value, sizeof(value));
}

std::uint32_t scaled_depth(double value, double maximum) {
    return static_cast<std::uint32_t>(std::clamp(value, 0.0, 1.0) * maximum + 0.5);
}

// Converts one row of D3D9 texels into the color or depth aspect, and a stencil row if the format has one.
void convert_to_host(const PixelFormat& format, const std::byte* from, std::byte* to, std::byte* stencil,
                     std::uint32_t texels) {
    const bool floating = float_depth(format.format);
    for (std::uint32_t x = 0; x < texels; ++x, from += format.guest_bytes, to += format.host_bytes) {
        switch (format.conversion) {
        case Conversion::dxt: // Whole blocks: decode_blocks().
        case Conversion::none: std::memcpy(to, from, format.guest_bytes); break;
        case Conversion::bgr24:
            std::memcpy(to, from, 3);
            to[3] = std::byte{0xff};
            break;
        case Conversion::a4l4: // Alpha in the red channel, luminance in the green one.
            to[0] = (from[0] & std::byte{0xf0}) | from[0] >> 4;
            to[1] = from[0] << 4 | (from[0] & std::byte{0x0f});
            break;
        case Conversion::l16: to[0] = from[1]; break;
        case Conversion::depth32:
            store(to, static_cast<float>(load<std::uint32_t>(from) / 4294967295.0));
            break;
        case Conversion::depth24: {
            const auto value = load<std::uint32_t>(from);
            if (floating) {
                store(to, static_cast<float>((value >> 8) / 16777215.0));
            } else {
                store(to, value >> 8);
            }
            if (stencil) {
                stencil[x] = static_cast<std::byte>(value & format.stencil_mask);
            }
            break;
        }
        case Conversion::depth15: {
            const auto value = load<std::uint16_t>(from);
            const auto depth = (value >> 1) / 32767.0;
            if (floating) {
                store(to, static_cast<float>(depth));
            } else {
                store(to, scaled_depth(depth, 16777215.0));
            }
            if (stencil) {
                stencil[x] = static_cast<std::byte>(value & 1);
            }
            break;
        }
        }
    }
}

void convert_to_guest(const PixelFormat& format, const std::byte* from, const std::byte* stencil, std::byte* to,
                      std::uint32_t texels) {
    const bool floating = float_depth(format.format);
    for (std::uint32_t x = 0; x < texels; ++x, from += format.host_bytes, to += format.guest_bytes) {
        const auto stencil_value = stencil ? std::to_integer<std::uint32_t>(stencil[x]) & format.stencil_mask : 0;
        const auto depth = [&] {
            return floating ? static_cast<double>(load<float>(from))
                            : (load<std::uint32_t>(from) & 0xffffff) / 16777215.0;
        };
        switch (format.conversion) {
        case Conversion::dxt: // Refused before.
        case Conversion::none: std::memcpy(to, from, format.guest_bytes); break;
        case Conversion::bgr24: std::memcpy(to, from, 3); break;
        case Conversion::a4l4: to[0] = (from[0] & std::byte{0xf0}) | from[1] >> 4; break;
        case Conversion::l16: to[0] = to[1] = from[0]; break;
        case Conversion::depth32: store(to, scaled_depth(load<float>(from), 4294967295.0)); break;
        case Conversion::depth24: store(to, scaled_depth(depth(), 16777215.0) << 8 | stencil_value); break;
        case Conversion::depth15:
            store(to, static_cast<std::uint16_t>(scaled_depth(depth(), 32767.0) << 1 | stencil_value));
            break;
        }
    }
}

// Decodes one row of blocks into the up to four rows of texels that are within the image.
void decode_blocks(std::uint32_t d3d_format, const std::byte* from, std::byte* to, std::uint32_t width,
                   std::uint32_t rows) {
    const auto kind = qilin::host::dxt_kind(d3d_format);
    const std::size_t block_bytes = kind == 1 ? 8 : 16;
    for (std::uint32_t x = 0; x < width; x += 4, from += block_bytes) {
        const auto texels = qilin::host::decode_block(kind, from);
        const auto columns = std::min(width - x, 4u);
        for (std::uint32_t y = 0; y < rows; ++y) {
            std::memcpy(to + (static_cast<std::size_t>(y) * width + x) * 4, texels.data() + y * 4, columns * 4);
        }
    }
}

// ---- Vertex types

struct VertexType {
    vk::Format format{};
    std::uint32_t bytes{};
    std::uint32_t alignment{};
};

// Indexed by D3DDECLTYPE. UDEC3 and DEC3N read w as one, so they always take the conversion path.
constexpr std::array<VertexType, 17> vertex_types{{
    {vk::Format::eR32Sfloat, 4, 4},
    {vk::Format::eR32G32Sfloat, 8, 4},
    {vk::Format::eR32G32B32Sfloat, 12, 4},
    {vk::Format::eR32G32B32A32Sfloat, 16, 4},
    {vk::Format::eB8G8R8A8Unorm, 4, 1},
    {vk::Format::eR8G8B8A8Uscaled, 4, 1},
    {vk::Format::eR16G16Sscaled, 4, 2},
    {vk::Format::eR16G16B16A16Sscaled, 8, 2},
    {vk::Format::eR8G8B8A8Unorm, 4, 1},
    {vk::Format::eR16G16Snorm, 4, 2},
    {vk::Format::eR16G16B16A16Snorm, 8, 2},
    {vk::Format::eR16G16Unorm, 4, 2},
    {vk::Format::eR16G16B16A16Unorm, 8, 2},
    {vk::Format::eUndefined, 4, 4},
    {vk::Format::eUndefined, 4, 4},
    {vk::Format::eR16G16Sfloat, 4, 2},
    {vk::Format::eR16G16B16A16Sfloat, 8, 2},
}};

float half_to_float(std::uint16_t value) {
    const auto exponent = value >> 10 & 31;
    const auto mantissa = static_cast<float>(value & 1023);
    const auto magnitude = exponent == 0    ? std::ldexp(mantissa, -24)
                           : exponent == 31 ? (mantissa != 0 ? std::numeric_limits<float>::quiet_NaN()
                                                             : std::numeric_limits<float>::infinity())
                                            : std::ldexp(mantissa + 1024, exponent - 25);
    return value & 0x8000 ? -magnitude : magnitude;
}

std::array<float, 4> decode_vertex(std::uint32_t type, const std::byte* from) {
    std::array<float, 4> result{0, 0, 0, 1};
    const auto byte = [&](std::size_t index) { return static_cast<float>(std::to_integer<int>(from[index])); };
    const auto signed16 = [&](std::size_t index) { return static_cast<float>(load<std::int16_t>(from + index * 2)); };
    const auto count = vertex_types[type].bytes / 2;
    switch (type) {
    case 0: case 1: case 2: case 3: std::memcpy(result.data(), from, vertex_types[type].bytes); break;
    case 4: result = {byte(2) / 255, byte(1) / 255, byte(0) / 255, byte(3) / 255}; break;
    case 5: result = {byte(0), byte(1), byte(2), byte(3)}; break;
    case 8: result = {byte(0) / 255, byte(1) / 255, byte(2) / 255, byte(3) / 255}; break;
    case 6: case 7:
        for (std::size_t i = 0; i < count; ++i) { result[i] = signed16(i); }
        break;
    case 9: case 10:
        for (std::size_t i = 0; i < count; ++i) { result[i] = std::max(signed16(i) / 32767, -1.0f); }
        break;
    case 11: case 12:
        for (std::size_t i = 0; i < count; ++i) {
            result[i] = static_cast<float>(load<std::uint16_t>(from + i * 2)) / 65535;
        }
        break;
    case 13: case 14: {
        const auto value = load<std::uint32_t>(from);
        for (std::uint32_t i = 0; i < 3; ++i) {
            const auto field = value >> (i * 10) & 1023;
            const auto number = static_cast<std::int32_t>(field << 22) >> 22;
            result[i] = type == 13 ? static_cast<float>(field) : std::max(static_cast<float>(number) / 511, -1.0f);
        }
        break;
    }
    case 15: case 16:
        for (std::size_t i = 0; i < count; ++i) { result[i] = half_to_float(load<std::uint16_t>(from + i * 2)); }
        break;
    default: break;
    }
    return result;
}

// ---- State translation

template <class Value>
Value shifted_enum(std::uint32_t value, std::uint32_t maximum, const char* name) {
    if (value == 0 || value > maximum) {
        throw Refusal(text("Unsupported {} {}", name, value));
    }
    return static_cast<Value>(value - 1);
}

vk::CompareOp compare_op(std::uint32_t value) { return shifted_enum<vk::CompareOp>(value, 8, "D3DCMPFUNC"); }
vk::StencilOp stencil_op(std::uint32_t value) { return shifted_enum<vk::StencilOp>(value, 8, "D3DSTENCILOP"); }
vk::BlendOp blend_op(std::uint32_t value) { return shifted_enum<vk::BlendOp>(value, 5, "D3DBLENDOP"); }

vk::BlendFactor blend_factor(std::uint32_t value, bool destination_alpha) {
    using B = vk::BlendFactor;
    switch (value) {
    case 1: return B::eZero;
    case 2: return B::eOne;
    case 3: return B::eSrcColor;
    case 4: return B::eOneMinusSrcColor;
    case 5: return B::eSrcAlpha;
    case 6: return B::eOneMinusSrcAlpha;
    case 7: return destination_alpha ? B::eDstAlpha : B::eOne;
    case 8: return destination_alpha ? B::eOneMinusDstAlpha : B::eZero;
    case 9: return B::eDstColor;
    case 10: return B::eOneMinusDstColor;
    case 11: return destination_alpha ? B::eSrcAlphaSaturate : B::eZero;
    case 14: return B::eConstantColor;
    case 15: return B::eOneMinusConstantColor;
    default: throw Refusal(text("Unsupported D3DBLEND {}", value));
    }
}

vk::PipelineColorBlendAttachmentState blend_state(const OutputState& state, bool destination_alpha) {
    vk::PipelineColorBlendAttachmentState result{
        .colorWriteMask = static_cast<vk::ColorComponentFlags>(state.color_write & 0xf),
    };
    if (!state.blend || !(state.color_write & 0xf)) {
        return result;
    }
    const auto factors = [&](std::uint32_t source, std::uint32_t destination, vk::BlendOp op) {
        // BOTHSRCALPHA and BOTHINVSRCALPHA in the source override the destination.
        if (source == 12 || source == 13) {
            destination = source == 12 ? 6 : 5;
            source = source == 12 ? 5 : 6;
        }
        if (op == vk::BlendOp::eMin || op == vk::BlendOp::eMax) {
            return std::pair{vk::BlendFactor::eOne, vk::BlendFactor::eOne};
        }
        return std::pair{blend_factor(source, destination_alpha), blend_factor(destination, destination_alpha)};
    };
    result.blendEnable = VK_TRUE;
    result.colorBlendOp = blend_op(state.blend_op);
    std::tie(result.srcColorBlendFactor, result.dstColorBlendFactor) =
        factors(state.source_blend, state.destination_blend, result.colorBlendOp);
    const bool separate = state.separate_alpha_blend;
    result.alphaBlendOp = separate ? blend_op(state.blend_op_alpha) : result.colorBlendOp;
    const auto source_alpha = separate ? state.source_blend_alpha : state.source_blend;
    std::tie(result.srcAlphaBlendFactor, result.dstAlphaBlendFactor) =
        factors(source_alpha, separate ? state.destination_blend_alpha : state.destination_blend, result.alphaBlendOp);
    if (!destination_alpha && source_alpha == 11) {
        result.srcAlphaBlendFactor = vk::BlendFactor::eOne; // Saturation leaves the alpha factor at one.
    }
    return result;
}

std::array<float, 4> color_components(std::uint32_t argb) {
    const auto channel = [&](std::uint32_t shift) { return static_cast<float>(argb >> shift & 0xff) / 255.0f; };
    return {channel(16), channel(8), channel(0), channel(24)};
}

// The border color replaces a texel before the view swizzle, so it is stored in the order of the image.
std::uint32_t image_border_color(std::uint32_t argb, const vk::ComponentMapping& swizzle) {
    using S = vk::ComponentSwizzle;
    constexpr std::array<std::uint32_t, 4> shifts{16, 8, 0, 24}; // Red, green, blue, alpha.
    const std::array channels{swizzle.r, swizzle.g, swizzle.b, swizzle.a};
    std::uint32_t result = 0;
    for (std::size_t i = channels.size(); i-- > 0;) { // Red wins where luminance feeds several channels.
        auto from = i;
        if (channels[i] != S::eIdentity) {
            if (channels[i] == S::eZero || channels[i] == S::eOne) {
                continue;
            }
            from = static_cast<std::size_t>(channels[i]) - static_cast<std::size_t>(S::eR);
        }
        result = (result & ~(0xffu << shifts[from])) | (argb >> shifts[i] & 0xff) << shifts[from];
    }
    return result;
}

// Vulkan's own border colors: transparent black, opaque black and opaque white.
constexpr std::array<std::uint32_t, 3> standard_borders{0, 0xff000000, 0xffffffff};
bool standard_border(std::uint32_t color) { return std::ranges::contains(standard_borders, color); }
std::uint32_t nearest_border(std::uint32_t color) {
    const auto distance = [&](std::uint32_t other) {
        std::uint32_t sum = 0;
        for (const std::uint32_t shift : {0u, 8u, 16u, 24u}) {
            const auto off = static_cast<std::int32_t>(color >> shift & 0xff) -
                static_cast<std::int32_t>(other >> shift & 0xff);
            sum += static_cast<std::uint32_t>(off * off);
        }
        return sum;
    };
    return std::ranges::min(standard_borders, {}, distance);
}

struct Topology {
    vk::PrimitiveTopology topology;
    vk::PrimitiveTopology family; // The topology class that a pipeline is created with.
    bool fan{};
};

Topology topology(std::uint32_t primitive) {
    using T = vk::PrimitiveTopology;
    switch (primitive) {
    case 1: return {T::ePointList, T::ePointList};
    case 2: return {T::eLineList, T::eLineList};
    case 3: return {T::eLineStrip, T::eLineList};
    case 4: return {T::eTriangleList, T::eTriangleList};
    case 5: return {T::eTriangleStrip, T::eTriangleList};
    case 6: return {T::eTriangleList, T::eTriangleList, true};
    default: throw Refusal(text("Unsupported D3DPRIMITIVETYPE {}", primitive));
    }
}

// The program builder's modules are valid SPIR-V.
vk::raii::ShaderModule shader_module(const vk::raii::Device& device, std::span<const std::uint32_t> words) {
    return device.createShaderModule({.codeSize = words.size_bytes(), .pCode = words.data()});
}

// Locations written by a fragment module. An attachment without an output must not be written.
std::uint32_t fragment_outputs(std::span<const std::uint32_t> words) {
    std::map<std::uint32_t, std::uint32_t> locations;
    std::uint32_t result = 0;
    for (std::size_t at = 5; at < words.size();) {
        const auto length = words[at] >> 16;
        const auto operation = words[at] & 0xffff;
        if (!length || length > words.size() - at) {
            throw Refusal("Malformed SPIR-V in a pixel program");
        }
        if (operation == 71 && length == 4 && words[at + 2] == 30) { // OpDecorate Location
            locations[words[at + 1]] = words[at + 3];
        } else if (operation == 59 && length >= 4 && words[at + 3] == 3) { // OpVariable Output
            if (const auto found = locations.find(words[at + 2]); found != locations.end() && found->second < 32) {
                result |= 1u << found->second;
            }
        }
        at += length;
    }
    return result;
}

// ---- Memory

class MemoryPool {
    struct Block {
        vk::raii::DeviceMemory memory{nullptr};
        vk::DeviceSize size{};
        std::uint32_t type{};
        bool images{};
        bool dedicated{};
        std::map<vk::DeviceSize, vk::DeviceSize> free;
    };

public:
    class Slice {
    public:
        Slice() = default;
        Slice(MemoryPool* pool, Block* block, vk::DeviceSize offset, vk::DeviceSize size)
            : pool_(pool), block_(block), offset_(offset), size_(size) {}
        Slice(Slice&& other) noexcept
            : pool_(std::exchange(other.pool_, nullptr)), block_(other.block_), offset_(other.offset_),
              size_(other.size_) {}
        Slice& operator=(Slice&& other) noexcept {
            std::swap(pool_, other.pool_);
            std::swap(block_, other.block_);
            std::swap(offset_, other.offset_);
            std::swap(size_, other.size_);
            return *this;
        }
        ~Slice() {
            if (pool_) {
                pool_->release(*block_, offset_, size_);
            }
        }
        [[nodiscard]] vk::DeviceMemory memory() const { return *block_->memory; }
        [[nodiscard]] vk::DeviceSize offset() const { return offset_; }

    private:
        MemoryPool* pool_{};
        Block* block_{};
        vk::DeviceSize offset_{};
        vk::DeviceSize size_{};
    };

    MemoryPool(const vk::raii::Device& device, const vk::PhysicalDeviceMemoryProperties& properties)
        : device_(device), properties_(properties) {}

    [[nodiscard]] std::optional<std::uint32_t> find_type(std::uint32_t allowed, vk::MemoryPropertyFlags flags) const {
        for (std::uint32_t type = 0; type < properties_.memoryTypeCount; ++type) {
            if ((allowed & 1u << type) && (properties_.memoryTypes[type].propertyFlags & flags) == flags) {
                return type;
            }
        }
        return std::nullopt;
    }

    // Device-local memory. Images and buffers never share a block, so buffer-image granularity does not matter.
    // Lazy: for what never leaves the card's tiles, given pages only if it does.
    // `anywhere`: may be in the computer's memory once the card's is full. What is drawn into may not: a smaller
    // picture (PictureRenderer::set_scale) is faster than one the card draws over the bus.
    [[nodiscard]] Slice allocate(const vk::MemoryRequirements& needed, bool images, bool lazy = false,
                                 bool anywhere = true) {
        std::optional<std::uint32_t> type;
        if (lazy) {
            type = find_type(needed.memoryTypeBits, vk::MemoryPropertyFlagBits::eLazilyAllocated);
        }
        lazy = type.has_value();
        if (!type) {
            type = find_type(needed.memoryTypeBits, vk::MemoryPropertyFlagBits::eDeviceLocal);
        }
        if (!type) {
            type = find_type(needed.memoryTypeBits, {});
        }
        if (!type) {
            throw Refusal("No Vulkan memory type fits a resource", out_of_video_memory);
        }
        if (lazy || needed.size > memory_block_size / 4) {
            try {
                return add_block(needed, *type, images, true);
            } catch (const vk::OutOfDeviceMemoryError&) {
                return elsewhere(needed, *type, images, anywhere);
            }
        }
        for (const auto& block : blocks_) {
            if (block->type == *type && block->images == images && !block->dedicated) {
                if (auto slice = carve(*block, needed)) {
                    return std::move(*slice);
                }
            }
        }
        try {
            return add_block(needed, *type, images, false);
        } catch (const vk::OutOfDeviceMemoryError&) {
            return elsewhere(needed, *type, images, anywhere);
        }
    }

private:
    Slice add_block(const vk::MemoryRequirements& needed, std::uint32_t type, bool images, bool dedicated) {
        auto block = std::make_unique<Block>();
        block->size = dedicated ? needed.size : memory_block_size;
        block->type = type;
        block->images = images;
        block->dedicated = dedicated;
        block->memory = device_.allocateMemory({.allocationSize = block->size, .memoryTypeIndex = type});
        block->free.emplace(0, block->size);
        blocks_.push_back(std::move(block));
        return std::move(*carve(*blocks_.back(), needed));
    }

    // The card's memory is full: no more than is needed of it, or else of what the computer lends it. Slower to draw
    // from, where without it the texture was missing.
    Slice elsewhere(const vk::MemoryRequirements& needed, std::uint32_t full, bool images, bool anywhere) {
        if (needed.size <= memory_block_size / 4) {
            try {
                return add_block(needed, full, images, true);
            } catch (const vk::OutOfDeviceMemoryError&) {
                // Not even that.
            }
        }
        for (std::uint32_t type = 0; anywhere && type < properties_.memoryTypeCount; ++type) {
            if (!(needed.memoryTypeBits & 1u << type) ||
                properties_.memoryTypes[type].heapIndex == properties_.memoryTypes[full].heapIndex ||
                (properties_.memoryTypes[type].propertyFlags & (vk::MemoryPropertyFlagBits::eLazilyAllocated |
                                                                vk::MemoryPropertyFlagBits::eProtected))) {
                continue;
            }
            try {
                return add_block(needed, type, images, true);
            } catch (const vk::OutOfDeviceMemoryError&) {
                // The next.
            } catch (const vk::OutOfHostMemoryError&) {
                // Likewise.
            }
        }
        throw Refusal("The graphics card's memory is full", out_of_video_memory);
    }

    std::optional<Slice> carve(Block& block, const vk::MemoryRequirements& needed) {
        for (const auto [start, size] : block.free) {
            const auto offset = (start + needed.alignment - 1) / needed.alignment * needed.alignment;
            const auto end = offset + needed.size;
            if (end > start + size) {
                continue;
            }
            if (end < start + size) {
                block.free.emplace(end, start + size - end);
            }
            if (offset > start) {
                block.free[start] = offset - start;
            } else {
                block.free.erase(start);
            }
            return Slice(this, &block, offset, needed.size);
        }
        return std::nullopt;
    }

    void release(Block& block, vk::DeviceSize offset, vk::DeviceSize size) noexcept {
        if (block.dedicated) {
            std::erase_if(blocks_, [&](const auto& candidate) { return candidate.get() == &block; });
            return;
        }
        auto next = block.free.upper_bound(offset);
        if (next != block.free.end() && offset + size == next->first) {
            size += next->second;
            next = block.free.erase(next);
        }
        if (next != block.free.begin()) {
            const auto previous = std::prev(next);
            if (previous->first + previous->second == offset) {
                previous->second += size;
                drop_empty(block);
                return;
            }
        }
        block.free.emplace(offset, size);
        drop_empty(block);
    }

    // A block that nothing is in any more goes back to the card, but for one of a kind: the next scene begins with it.
    void drop_empty(const Block& block) noexcept {
        const auto empty = [](const Block& one) {
            return one.free.size() == 1 && one.free.begin()->second == one.size;
        };
        if (!empty(block) || std::ranges::none_of(blocks_, [&](const auto& other) {
                return other.get() != &block && !other->dedicated && other->type == block.type &&
                       other->images == block.images && empty(*other);
            })) {
            return;
        }
        std::erase_if(blocks_, [&](const auto& candidate) { return candidate.get() == &block; });
    }

    const vk::raii::Device& device_;
    vk::PhysicalDeviceMemoryProperties properties_;
    std::vector<std::unique_ptr<Block>> blocks_;
};

// Memory is declared before its resource, so the resource is destroyed first.
struct DeviceBuffer {
    MemoryPool::Slice memory;
    vk::raii::Buffer buffer{nullptr};
};

struct HostBuffer {
    vk::raii::DeviceMemory memory{nullptr};
    vk::raii::Buffer buffer{nullptr};
    std::byte* data{};
    vk::DeviceSize size{};
};

struct ImageResource : std::enable_shared_from_this<ImageResource> {
    ImageDesc description;
    PixelFormat format;
    MemoryPool::Slice memory;
    vk::raii::Image image{nullptr};
    vk::raii::ImageView sampled{nullptr};
    vk::raii::ImageView sampled_srgb{nullptr};
    std::map<std::uint32_t, vk::raii::ImageView> attachments;      // By level * 8 + face.
    std::map<std::uint32_t, vk::raii::ImageView> single_sampled;
    vk::raii::ImageView depth_sampled{nullptr}; // Made by the first hand_over.

    Layout layout{Layout::eUndefined};
    Stages stages{};         // Every use since the last barrier.
    Accesses writes{};       // Writes among those uses.
    Accesses accesses{};
    std::uint64_t main_serial{}; // The last frame whose main commands use the image.
    std::uint64_t version{1};    // Changes with the contents.
    std::vector<bool> unwritten; // Subresources that must still be zeroed.
    bool any_unwritten{true};

    std::shared_ptr<ImageResource> let_go_before; // Core::let_go's, the one before it.
    // Of a depth image: what its memory lacks, for the next pass to start with in its place.
    enum class Depth : std::uint8_t { stored, fresh, dropped };
    Depth depth{Depth::stored};
    std::optional<std::uint32_t> stencil; // The one value all of it has, which then is in no need of memory.
    bool stencil_stored{true};
    std::uint32_t cleared_starts{};       // Passes in a row that began by clearing all of the depth.
    bool transient{};                     // Made to stay in the card's tiles: an attachment and nothing else.
    bool textured{};                      // A program has sampled it.
    bool handed_over{};                   // It has been a finished frame's color.

    std::shared_ptr<ImageResource> snapshot; // Sampled while the image itself is a target.
    std::uint64_t snapshot_version{};

    [[nodiscard]] std::uint32_t faces() const { return description.kind == ImageKind::cube ? 6u : 1u; }
    [[nodiscard]] std::size_t subresource(std::uint32_t level, std::uint32_t face) const {
        return static_cast<std::size_t>(level) * faces() + face;
    }
    [[nodiscard]] vk::Extent3D extent(std::uint32_t level) const {
        return {std::max(description.width >> level, 1u), std::max(description.height >> level, 1u),
                description.kind == ImageKind::volume ? std::max(description.depth >> level, 1u) : 1u};
    }
    [[nodiscard]] vk::ImageSubresourceRange everything() const {
        return {.aspectMask = format.aspects(), .levelCount = description.levels, .layerCount = faces()};
    }
};
using ImageRef = std::shared_ptr<ImageResource>;

struct Attachment {
    ImageRef image;
    std::uint32_t level{};
    std::uint32_t face{};
    bool operator==(const Attachment&) const = default;
};

struct PassTargets {
    std::array<Attachment, render_targets> color{};
    Attachment depth{};
    bool operator==(const PassTargets&) const = default;

    [[nodiscard]] std::uint32_t color_count() const {
        std::uint32_t count = 0;
        for (std::uint32_t i = 0; i < color.size(); ++i) {
            count = color[i].image ? i + 1 : count;
        }
        return count;
    }
    [[nodiscard]] bool uses(const ImageResource* image) const {
        return depth.image.get() == image ||
               std::ranges::any_of(color, [&](const Attachment& target) { return target.image.get() == image; });
    }
    template <class Visit>
    void each(Visit&& visit) const {
        for (const auto& target : color) {
            if (target.image) {
                visit(target);
            }
        }
        if (depth.image) {
            visit(depth);
        }
    }
    [[nodiscard]] vk::Extent2D extent() const {
        vk::Extent2D result{std::numeric_limits<std::uint32_t>::max(), std::numeric_limits<std::uint32_t>::max()};
        each([&](const Attachment& target) {
            const auto size = target.image->extent(target.level);
            result = vk::Extent2D{std::min(result.width, size.width), std::min(result.height, size.height)};
        });
        return result;
    }
};

// A fixed array of words makes equality and hashing exact without padding.
template <std::size_t Size>
struct WordKey {
    std::array<std::uint32_t, Size> words; // Only the first count mean anything, and only those are copied.
    std::uint32_t count{};
    WordKey() noexcept {}
    WordKey(const WordKey& other) noexcept : count(other.count) {
        std::copy_n(other.words.begin(), count, words.begin());
    }
    WordKey& operator=(const WordKey& other) noexcept {
        count = other.count;
        std::copy_n(other.words.begin(), count, words.begin());
        return *this;
    }
    ~WordKey() = default;
    bool operator==(const WordKey& other) const {
        return count == other.count && std::equal(words.begin(), words.begin() + count, other.words.begin());
    }
    void add(std::uint32_t value) { words.at(count++) = value; }
    void add(float value) { add(std::bit_cast<std::uint32_t>(value)); }
    void add(std::uint64_t value) {
        add(static_cast<std::uint32_t>(value));
        add(static_cast<std::uint32_t>(value >> 32));
    }
    template <class Value>
        requires std::is_enum_v<Value>
    void add(Value value) { add(static_cast<std::uint32_t>(value)); }
};
struct WordKeyHash {
    template <std::size_t Size>
    std::size_t operator()(const WordKey<Size>& key) const noexcept {
        std::uint64_t hash = 0xcbf29ce484222325u;
        for (std::uint32_t i = 0; i < key.count; ++i) {
            hash = (hash ^ key.words[i]) * 0x100000001b3u;
        }
        return static_cast<std::size_t>(hash ^ hash >> 32);
    }
};
using PipelineKey = WordKey<96>;
using SamplerKey = WordKey<16>;
using SetKey = WordKey<80>;
using RecipeKey = WordKey<96>;

// (By its address another one may come to have it.)
std::uint64_t program_identity(const ProgramRef& program) {
    return program->identity ? program->identity : std::bit_cast<std::uint64_t>(program.get());
}

template <class Handle>
std::uint64_t handle_bits(Handle handle) {
    return std::bit_cast<std::uint64_t>(static_cast<typename Handle::CType>(handle));
}

// A pass's commands, held until it ends: only then is it known what the pass has to load and to store, and the card is
// told that first.
class PassCommands {
public:
    template <class Command>
    void add(Command command) {
        static_assert(std::is_trivially_copyable_v<Command> && std::is_trivially_destructible_v<Command> &&
                      sizeof(Command) <= block_bytes && alignof(Command) <= alignof(std::max_align_t));
        constexpr auto size = (sizeof(Command) + alignof(std::max_align_t) - 1) & ~(alignof(std::max_align_t) - 1);
        if (blocks_.empty() || used_ + size > block_bytes) {
            if (!blocks_.empty()) {
                ++block_;
            }
            if (block_ == blocks_.size()) {
                blocks_.push_back(std::make_unique<Block>());
            }
            used_ = 0;
        }
        const auto* const kept = ::new (blocks_[block_]->bytes + used_) Command(command);
        steps_.push_back({[](const void* what, const vk::raii::CommandBuffer& to) {
                              (*static_cast<const Command*>(what))(to);
                          }, kept});
        used_ += size;
    }
    [[nodiscard]] bool empty() const { return steps_.empty(); }
    void play(const vk::raii::CommandBuffer& to) {
        for (const auto& step : steps_) {
            step.play(step.what, to);
        }
        clear();
    }
    void clear() {
        steps_.clear();
        block_ = used_ = 0;
    }

private:
    static constexpr std::size_t block_bytes = 64u << 10;
    struct Block {
        alignas(std::max_align_t) std::byte bytes[block_bytes];
    };
    struct Step {
        void (*play)(const void*, const vk::raii::CommandBuffer&);
        const void* what;
    };
    std::vector<Step> steps_;
    std::vector<std::unique_ptr<Block>> blocks_;
    std::size_t block_{}; // The one being filled, and how far.
    std::size_t used_{};
};
using Commands = vk::raii::CommandBuffer;

struct DynamicState {
    vk::Viewport viewport;
    vk::Rect2D scissor;
    vk::PrimitiveTopology topology{};
    vk::CullModeFlags cull{};
    bool depth_test{};
    bool depth_write{};
    vk::CompareOp depth_compare{};
    bool stencil_test{};
    vk::StencilOpState front;
    vk::StencilOpState back;
    float bias{};
    float slope{};
    std::array<float, 4> blend{};
    bool operator==(const DynamicState&) const = default;
};

// void main() { vec2 p = vec2(gl_VertexIndex << 1 & 2, gl_VertexIndex & 2); uv = r.xy + p * r.zw;
//               gl_Position = vec4(p * 2 - 1, 0, 1); } with r in push constants.
constexpr std::uint32_t copy_vertex_spirv[]{
    0x07230203, 0x00010600, 0x0008000b, 0x0000003a, 0x00000000, 0x00020011, 0x00000001, 0x0006000b,
    0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001,
    0x0009000f, 0x00000000, 0x00000004, 0x6e69616d, 0x00000000, 0x0000000c, 0x00000018, 0x0000001c,
    0x0000002d, 0x00030003, 0x00000002, 0x000001c2, 0x00040005, 0x00000004, 0x6e69616d, 0x00000000,
    0x00030005, 0x00000009, 0x00000070, 0x00060005, 0x0000000c, 0x565f6c67, 0x65747265, 0x646e4978,
    0x00007865, 0x00030005, 0x00000018, 0x00007675, 0x00030005, 0x0000001a, 0x00000050, 0x00040006,
    0x0000001a, 0x00000000, 0x00000072, 0x00030005, 0x0000001c, 0x00000000, 0x00060005, 0x0000002b,
    0x505f6c67, 0x65567265, 0x78657472, 0x00000000, 0x00060006, 0x0000002b, 0x00000000, 0x505f6c67,
    0x7469736f, 0x006e6f69, 0x00070006, 0x0000002b, 0x00000001, 0x505f6c67, 0x746e696f, 0x657a6953,
    0x00000000, 0x00070006, 0x0000002b, 0x00000002, 0x435f6c67, 0x4470696c, 0x61747369, 0x0065636e,
    0x00070006, 0x0000002b, 0x00000003, 0x435f6c67, 0x446c6c75, 0x61747369, 0x0065636e, 0x00030005,
    0x0000002d, 0x00000000, 0x00040047, 0x0000000c, 0x0000000b, 0x0000002a, 0x00040047, 0x00000018,
    0x0000001e, 0x00000000, 0x00030047, 0x0000001a, 0x00000002, 0x00050048, 0x0000001a, 0x00000000,
    0x00000023, 0x00000000, 0x00030047, 0x0000002b, 0x00000002, 0x00050048, 0x0000002b, 0x00000000,
    0x0000000b, 0x00000000, 0x00050048, 0x0000002b, 0x00000001, 0x0000000b, 0x00000001, 0x00050048,
    0x0000002b, 0x00000002, 0x0000000b, 0x00000003, 0x00050048, 0x0000002b, 0x00000003, 0x0000000b,
    0x00000004, 0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00030016, 0x00000006,
    0x00000020, 0x00040017, 0x00000007, 0x00000006, 0x00000002, 0x00040020, 0x00000008, 0x00000007,
    0x00000007, 0x00040015, 0x0000000a, 0x00000020, 0x00000001, 0x00040020, 0x0000000b, 0x00000001,
    0x0000000a, 0x0004003b, 0x0000000b, 0x0000000c, 0x00000001, 0x0004002b, 0x0000000a, 0x0000000e,
    0x00000001, 0x0004002b, 0x0000000a, 0x00000010, 0x00000002, 0x00040020, 0x00000017, 0x00000003,
    0x00000007, 0x0004003b, 0x00000017, 0x00000018, 0x00000003, 0x00040017, 0x00000019, 0x00000006,
    0x00000004, 0x0003001e, 0x0000001a, 0x00000019, 0x00040020, 0x0000001b, 0x00000009, 0x0000001a,
    0x0004003b, 0x0000001b, 0x0000001c, 0x00000009, 0x0004002b, 0x0000000a, 0x0000001d, 0x00000000,
    0x00040020, 0x0000001e, 0x00000009, 0x00000019, 0x00040015, 0x00000028, 0x00000020, 0x00000000,
    0x0004002b, 0x00000028, 0x00000029, 0x00000001, 0x0004001c, 0x0000002a, 0x00000006, 0x00000029,
    0x0006001e, 0x0000002b, 0x00000019, 0x00000006, 0x0000002a, 0x0000002a, 0x00040020, 0x0000002c,
    0x00000003, 0x0000002b, 0x0004003b, 0x0000002c, 0x0000002d, 0x00000003, 0x0004002b, 0x00000006,
    0x0000002f, 0x40000000, 0x0004002b, 0x00000006, 0x00000031, 0x3f800000, 0x0004002b, 0x00000006,
    0x00000034, 0x00000000, 0x00040020, 0x00000038, 0x00000003, 0x00000019, 0x00050036, 0x00000002,
    0x00000004, 0x00000000, 0x00000003, 0x000200f8, 0x00000005, 0x0004003b, 0x00000008, 0x00000009,
    0x00000007, 0x0004003d, 0x0000000a, 0x0000000d, 0x0000000c, 0x000500c4, 0x0000000a, 0x0000000f,
    0x0000000d, 0x0000000e, 0x000500c7, 0x0000000a, 0x00000011, 0x0000000f, 0x00000010, 0x0004006f,
    0x00000006, 0x00000012, 0x00000011, 0x0004003d, 0x0000000a, 0x00000013, 0x0000000c, 0x000500c7,
    0x0000000a, 0x00000014, 0x00000013, 0x00000010, 0x0004006f, 0x00000006, 0x00000015, 0x00000014,
    0x00050050, 0x00000007, 0x00000016, 0x00000012, 0x00000015, 0x0003003e, 0x00000009, 0x00000016,
    0x00050041, 0x0000001e, 0x0000001f, 0x0000001c, 0x0000001d, 0x0004003d, 0x00000019, 0x00000020,
    0x0000001f, 0x0007004f, 0x00000007, 0x00000021, 0x00000020, 0x00000020, 0x00000000, 0x00000001,
    0x0004003d, 0x00000007, 0x00000022, 0x00000009, 0x00050041, 0x0000001e, 0x00000023, 0x0000001c,
    0x0000001d, 0x0004003d, 0x00000019, 0x00000024, 0x00000023, 0x0007004f, 0x00000007, 0x00000025,
    0x00000024, 0x00000024, 0x00000002, 0x00000003, 0x00050085, 0x00000007, 0x00000026, 0x00000022,
    0x00000025, 0x00050081, 0x00000007, 0x00000027, 0x00000021, 0x00000026, 0x0003003e, 0x00000018,
    0x00000027, 0x0004003d, 0x00000007, 0x0000002e, 0x00000009, 0x0005008e, 0x00000007, 0x00000030,
    0x0000002e, 0x0000002f, 0x00050050, 0x00000007, 0x00000032, 0x00000031, 0x00000031, 0x00050083,
    0x00000007, 0x00000033, 0x00000030, 0x00000032, 0x00050051, 0x00000006, 0x00000035, 0x00000033,
    0x00000000, 0x00050051, 0x00000006, 0x00000036, 0x00000033, 0x00000001, 0x00070050, 0x00000019,
    0x00000037, 0x00000035, 0x00000036, 0x00000034, 0x00000031, 0x00050041, 0x00000038, 0x00000039,
    0x0000002d, 0x0000001d, 0x0003003e, 0x00000039, 0x00000037, 0x000100fd, 0x00010038,
};
// void main() { color = textureLod(image, uv, 0); } with image at binding 2.
constexpr std::uint32_t copy_fragment_spirv[]{
    0x07230203, 0x00010600, 0x0008000b, 0x00000015, 0x00000000, 0x00020011, 0x00000001, 0x0006000b,
    0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001,
    0x0008000f, 0x00000004, 0x00000004, 0x6e69616d, 0x00000000, 0x00000009, 0x0000000d, 0x00000011,
    0x00030010, 0x00000004, 0x00000007, 0x00030003, 0x00000002, 0x000001c2, 0x00040005, 0x00000004,
    0x6e69616d, 0x00000000, 0x00030005, 0x00000009, 0x00000063, 0x00030005, 0x0000000d, 0x00000073,
    0x00030005, 0x00000011, 0x00007675, 0x00040047, 0x00000009, 0x0000001e, 0x00000000, 0x00040047,
    0x0000000d, 0x00000021, 0x00000002, 0x00040047, 0x0000000d, 0x00000022, 0x00000000, 0x00040047,
    0x00000011, 0x0000001e, 0x00000000, 0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002,
    0x00030016, 0x00000006, 0x00000020, 0x00040017, 0x00000007, 0x00000006, 0x00000004, 0x00040020,
    0x00000008, 0x00000003, 0x00000007, 0x0004003b, 0x00000008, 0x00000009, 0x00000003, 0x00090019,
    0x0000000a, 0x00000006, 0x00000001, 0x00000000, 0x00000000, 0x00000000, 0x00000001, 0x00000000,
    0x0003001b, 0x0000000b, 0x0000000a, 0x00040020, 0x0000000c, 0x00000000, 0x0000000b, 0x0004003b,
    0x0000000c, 0x0000000d, 0x00000000, 0x00040017, 0x0000000f, 0x00000006, 0x00000002, 0x00040020,
    0x00000010, 0x00000001, 0x0000000f, 0x0004003b, 0x00000010, 0x00000011, 0x00000001, 0x0004002b,
    0x00000006, 0x00000013, 0x00000000, 0x00050036, 0x00000002, 0x00000004, 0x00000000, 0x00000003,
    0x000200f8, 0x00000005, 0x0004003d, 0x0000000b, 0x0000000e, 0x0000000d, 0x0004003d, 0x0000000f,
    0x00000012, 0x00000011, 0x00070058, 0x00000007, 0x00000014, 0x0000000e, 0x00000012, 0x00000002,
    0x00000013, 0x0003003e, 0x00000009, 0x00000014, 0x000100fd, 0x00010038,
};

class Core;

class VulkanImage final : public Image {
public:
    VulkanImage(std::shared_ptr<Core> core, ImageRef resource)
        : Image(core.get()), core_(std::move(core)), resource_(std::move(resource)) {}
    ~VulkanImage() override;
    VulkanImage(const VulkanImage&) = delete;
    VulkanImage& operator=(const VulkanImage&) = delete;
    [[nodiscard]] const ImageDesc& description() const noexcept override { return resource_->description; }
    [[nodiscard]] const ImageRef& resource() const noexcept { return resource_; }

private:
    std::shared_ptr<Core> core_;
    ImageRef resource_;
};

class Core : public std::enable_shared_from_this<Core> {
public:
    // A cache that belongs to someone else is let go of instead of destroyed.
    struct PipelineCache {
        PipelineCache(const vk::raii::Device& device, vk::PipelineCache shared)
            : cache(shared ? vk::raii::PipelineCache(device, static_cast<VkPipelineCache>(shared))
                           : device.createPipelineCache({})), borrowed(static_cast<bool>(shared)) {}
        ~PipelineCache() {
            if (borrowed) {
                static_cast<void>(cache.release());
            }
        }
        PipelineCache(const PipelineCache&) = delete;
        PipelineCache& operator=(const PipelineCache&) = delete;

        vk::raii::PipelineCache cache;
        bool borrowed;
    };

    Core(std::shared_ptr<void> owner, const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
         std::uint32_t queue_family, VulkanRendererOptions options)
        : owner_(std::move(owner)), physical_(physical), device_(device), options_(std::move(options)),
          limits_(physical.getProperties().limits), memory_(device, physical.getMemoryProperties()),
          queue_(device.getQueue(queue_family, 0)), pipeline_cache_(device, options_.pipeline_cache) {
        const vk::SemaphoreTypeCreateInfo timeline{.semaphoreType = vk::SemaphoreType::eTimeline};
        timeline_ = device_.createSemaphore({.pNext = &timeline});
        create_layouts();
        for (auto& frame : frames_) {
            frame.pool = device_.createCommandPool({.flags = vk::CommandPoolCreateFlagBits::eTransient,
                                                    .queueFamilyIndex = queue_family});
            auto buffers = device_.allocateCommandBuffers({.commandPool = *frame.pool, .commandBufferCount = 2});
            frame.prologue = std::move(buffers[0]);
            frame.main = std::move(buffers[1]);
        }
        if (const auto bits = physical_.getQueueFamilyProperties().at(queue_family).timestampValidBits) {
            for (auto& frame : frames_) {
                frame.clock = device_.createQueryPool({.queryType = vk::QueryType::eTimestamp, .queryCount = 2});
            }
            clock_ms_ = static_cast<double>(limits_.timestampPeriod) / 1e6;
            clock_mask_ = bits >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << bits) - 1;
        }
        for (std::size_t type = 0; type < vertex_types.size(); ++type) {
            const auto format = vertex_types[type].format;
            native_vertex_[type] = format != vk::Format::eUndefined &&
                static_cast<bool>(physical_.getFormatProperties(format).bufferFeatures & Feature::eVertexBuffer);
        }
        // QILIN_TILED=1: depth images as on a tiled card, in this one's ordinary memory, to try that here.
        const char* const tiled = std::getenv("QILIN_TILED");
        lazy_memory_ = memory_.find_type(~0u, vk::MemoryPropertyFlagBits::eLazilyAllocated).has_value() ||
                       (tiled && *tiled == '1');
        // (A Raspberry Pi's card is tiled and has no such memory.)
        guess_depth_ = lazy_memory_ || physical_.getProperties().deviceType != vk::PhysicalDeviceType::eDiscreteGpu;
        begin_frame();
        constexpr std::array<float, 8> defaults{0, 0, 0, 1, 1, 1, 1, 1};
        defaults_ = create_static_buffer(std::as_bytes(std::span(defaults)));
        for (const auto kind : {ImageKind::flat, ImageKind::cube, ImageKind::volume}) {
            auto& image = black_[static_cast<std::size_t>(kind)];
            image = create_resource({.kind = kind, .width = 1, .height = 1, .format = 21});
            for (std::uint32_t face = 0; face < image->faces(); ++face) {
                constexpr std::uint32_t black = 0xff000000;
                write(*image, 0, face, {.width = 1, .height = 1}, std::as_bytes(std::span(&black, 1)), 4, 4);
            }
        }
    }

    ~Core() {
        stop_preparing_ = true;
        ahead_.reset(); // Its threads may be making one of pipelines_.
        if (preparer_.joinable()) {
            preparer_.join();
        }
        try {
            device_.waitIdle();
        } catch (const vk::SystemError&) {
            // A lost device has no more work to wait for.
        }
        while (let_go_) { // (One by one, and not each by the one after it.)
            let_go_ = std::exchange(let_go_->let_go_before, nullptr);
        }
    }

    Core(const Core&) = delete;
    Core& operator=(const Core&) = delete;

    // Of an image that nobody has any more, on any thread, also while another one draws. The frame that is submitted
    // next keeps it.
    void let_go(ImageRef resource) noexcept {
        const std::lock_guard lock(let_go_mutex_);
        resource->let_go_before = std::move(let_go_);
        let_go_ = std::move(resource);
    }

    void retire(std::shared_ptr<void> resource) noexcept {
        try {
            current_->retired.push_back(std::move(resource));
        } catch (...) {
            try {
                submit();
                device_.waitIdle();
            } catch (...) {
                lost_ = true;
            }
        }
    }

    void report(const std::string& message) {
        if (reported_.size() >= 1024 || !reported_.insert(message).second) {
            return;
        }
        if (options_.report) {
            options_.report(message);
        } else {
            std::fprintf(stderr, "D3D9 Vulkan renderer: %s\n", message.c_str());
        }
    }

    // Names the operation in the report of a refused call and turns Vulkan errors into D3D9 results.
    template <class Action>
    std::uint32_t guarded(const char* operation, Action&& action) {
        const one_thread::Use use(operation);
        if (lost_) {
            return device_lost;
        }
        const auto fail = [&](const char* reason, std::uint32_t code) {
            report(text("{}: {}", operation, reason));
            return code;
        };
        try {
            if (current_->uploaded > frame_upload_limit) {
                submit();
            }
            action();
            return ok;
        } catch (const Refusal& error) {
            return fail(error.what(), error.code());
        } catch (const vk::DeviceLostError& error) {
            lost_ = true;
            return fail(error.what(), device_lost);
        } catch (const vk::OutOfDeviceMemoryError& error) {
            return fail(error.what(), out_of_video_memory);
        } catch (const vk::OutOfHostMemoryError& error) {
            return fail(error.what(), out_of_video_memory);
        } catch (const std::exception& error) {
            return fail(error.what(), invalid_call);
        }
    }

    // ---- Images

    [[nodiscard]] std::optional<PixelFormat> image_format(const ImageDesc& desc) const {
        return desc.depth_stencil ? depth_format(desc.format, physical_)
                                  : color_format(desc.format, options_.features.block_textures, [&](vk::Format f) {
                                        return options_.features.optional_formats &&
                                               static_cast<bool>(physical_.getFormatProperties(f).optimalTilingFeatures &
                                                                 Feature::eSampledImageFilterLinear);
                                    });
    }

    // Empty if the image can be created, otherwise the reason.
    [[nodiscard]] std::string image_problem(const ImageDesc& desc) const {
        const auto format = image_format(desc);
        if (!format) {
            return text("{} has no {} mapping", format_name(desc.format),
                               desc.depth_stencil ? "depth" : "color");
        }
        if (!desc.width || !desc.height || !desc.depth || !desc.levels ||
            desc.levels > static_cast<std::uint32_t>(std::bit_width(std::max({desc.width, desc.height, desc.depth}))) ||
            (desc.kind != ImageKind::volume && desc.depth != 1) ||
            (desc.kind == ImageKind::cube && desc.width != desc.height)) {
            return text("Invalid image size {}x{}x{} with {} levels", desc.width, desc.height, desc.depth,
                               desc.levels);
        }
        if (desc.depth_stencil && (desc.render_target || desc.kind != ImageKind::flat)) {
            return "A depth image must be flat and not a color target";
        }
        if (desc.render_target && (!format->renderable || desc.kind == ImageKind::volume)) {
            return text("{} is not available as a render target of this kind", format_name(desc.format));
        }
        const auto features = physical_.getFormatProperties(format->format).optimalTilingFeatures;
        auto needed = Feature::eTransferSrc | Feature::eTransferDst;
        needed |= desc.depth_stencil ? Feature::eDepthStencilAttachment : Feature::eSampledImage;
        if (desc.render_target) {
            needed |= Feature::eColorAttachment;
        }
        if ((features & needed) != needed) {
            return text("{} lacks Vulkan format features", format_name(desc.format));
        }
        const auto info = image_info(desc, *format);
        try {
            const auto maximum = physical_.getImageFormatProperties(info.format, info.imageType, info.tiling,
                                                                    info.usage, info.flags);
            if (info.extent.width > maximum.maxExtent.width || info.extent.height > maximum.maxExtent.height ||
                info.extent.depth > maximum.maxExtent.depth || info.mipLevels > maximum.maxMipLevels) {
                return text("{} image {}x{}x{} exceeds the device limits", format_name(desc.format), desc.width,
                                   desc.height, desc.depth);
            }
        } catch (const vk::FormatNotSupportedError&) {
            return text("{} does not support this image kind", format_name(desc.format));
        }
        return {};
    }

    std::shared_ptr<Image> create_image(const ImageDesc& desc) {
        if (const auto problem = image_problem(desc); !problem.empty()) {
            throw Refusal(problem, not_available);
        }
        return std::make_shared<VulkanImage>(shared_from_this(), create_resource(desc));
    }

    void write_image(const ImageView& destination, const ImageRegion& region, std::span<const std::byte> bytes,
                     std::uint32_t row_pitch, std::uint32_t slice_pitch) {
        auto& image = *resource(destination);
        write(image, destination.level, destination.face, region, bytes, row_pitch, slice_pitch);
    }

    void read_image(const ImageView& source, std::span<std::byte> tight_bytes) {
        auto& image = *resource(source);
        const auto& format = image.format;
        if (format.decoded()) {
            throw Refusal(text("{} was decoded for this device and cannot be read back",
                               format_name(image.description.format)));
        }
        const auto extent = image.extent(source.level);
        const auto columns = (extent.width + format.block - 1) / format.block;
        const auto rows = (extent.height + format.block - 1) / format.block;
        const auto guest_row = static_cast<std::size_t>(columns) * format.guest_bytes;
        const auto host_row = static_cast<std::size_t>(columns) * format.host_bytes;
        const auto row_count = static_cast<std::size_t>(rows) * extent.depth;
        if (tight_bytes.size() != guest_row * row_count) {
            throw Refusal(text("The readback buffer has {} bytes instead of {}", tight_bytes.size(),
                                      guest_row * row_count));
        }
        const auto stencil_offset = (host_row * row_count + 15) & ~std::size_t{15};
        const auto stencil_row = format.stencil ? static_cast<std::size_t>(columns) : 0;
        const auto total = stencil_offset + stencil_row * row_count;
        if (!readback_ || readback_->size < total) {
            readback_.reset(); // Reads always wait, so no submission uses the old buffer.
            readback_ = std::make_shared<HostBuffer>(create_host_buffer(
                std::max<vk::DeviceSize>(total, 1u << 20), vk::BufferUsageFlagBits::eTransferDst,
                vk::MemoryPropertyFlagBits::eHostCached));
        }
        prepare(image);
        settle_depth(image);
        auto& command = main_commands();
        transition(image, Layout::eTransferSrcOptimal, Stage::eCopy, Access::eTransferRead);
        flush_barriers(command);
        image.main_serial = current_->serial;
        const auto copies = aspect_copies(image, source.level, source.face, {}, extent, 0, stencil_offset);
        command.copyImageToBuffer(*image.image, Layout::eTransferSrcOptimal, *readback_->buffer, copies);
        const vk::MemoryBarrier2 visible{
            .srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
            .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead,
        };
        command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &visible});
        wait(submit());
        if (format.conversion == Conversion::none) {
            std::memcpy(tight_bytes.data(), readback_->data, tight_bytes.size());
            return;
        }
        for (std::size_t row = 0; row < row_count; ++row) {
            convert_to_guest(format, readback_->data + row * host_row,
                             stencil_row ? readback_->data + stencil_offset + row * stencil_row : nullptr,
                             tight_bytes.data() + row * guest_row, columns);
        }
    }

    void copy_image(const ImageView& source_view, const Rect& from, const ImageView& destination_view, const Rect& to,
                    CopyFilter filter) {
        const auto source = resource(source_view);
        const auto destination = resource(destination_view);
        check_rect(*source, source_view.level, from);
        check_rect(*destination, destination_view.level, to);
        const bool same_image = source == destination;
        if (same_image && source_view.level == destination_view.level && source_view.face == destination_view.face) {
            throw Refusal("The source and destination are the same surface");
        }
        const bool scaled = from.right - from.left != to.right - to.left ||
                            from.bottom - from.top != to.bottom - to.top;
        const auto& in = source->format;
        const auto& out = destination->format;
        if (in.depth != out.depth) {
            throw Refusal("A depth surface cannot be copied to or from a color surface");
        }
        const bool same_format = in.format == out.format && in.swizzle == out.swizzle;
        // Equal memory layouts may still differ in whether alpha exists.
        using Swizzle = vk::ComponentSwizzle;
        const bool plain = in.swizzle.r == Swizzle::eIdentity && in.swizzle.g == Swizzle::eIdentity &&
                           in.swizzle.b == Swizzle::eIdentity;
        const bool needs_shader = !in.depth && in.swizzle != out.swizzle && !(plain && (in.alpha || !out.alpha));
        if (needs_shader) {
            if (same_image || !destination->description.render_target) {
                throw Refusal(text("Converting {} to {} needs a render target",
                                          format_name(source->description.format),
                                          format_name(destination->description.format)));
            }
            draw_copy(source, source_view, from, destination, destination_view, to, filter);
            return;
        }
        const bool fixed = in.block != 1 || out.block != 1 || in.depth || !out.renderable;
        if (fixed && (scaled || !same_format)) {
            throw Refusal(text("Scaling or converting {} to {} is not supported",
                                      format_name(source->description.format),
                                      format_name(destination->description.format)));
        }
        const bool blit = scaled || in.format != out.format;
        if (blit) {
            const auto source_features = physical_.getFormatProperties(in.format).optimalTilingFeatures;
            const auto destination_features = physical_.getFormatProperties(out.format).optimalTilingFeatures;
            if (!(source_features & Feature::eBlitSrc) || !(destination_features & Feature::eBlitDst) ||
                (filter == CopyFilter::linear && !(source_features & Feature::eSampledImageFilterLinear))) {
                throw Refusal(text("The device cannot blit {} to {}", format_name(source->description.format),
                                          format_name(destination->description.format)));
            }
        }
        prepare(*source);
        prepare(*destination);
        settle_depth(*source);
        settle_depth(*destination);
        destination->stencil.reset();
        auto& command = main_commands();
        const auto stage = blit ? Stage::eBlit : Stage::eCopy;
        auto source_layout = Layout::eTransferSrcOptimal;
        auto destination_layout = Layout::eTransferDstOptimal;
        if (same_image) {
            source_layout = destination_layout = Layout::eGeneral;
            transition(*source, Layout::eGeneral, stage, Access::eTransferRead | Access::eTransferWrite);
        } else {
            transition(*source, source_layout, stage, Access::eTransferRead);
            transition(*destination, destination_layout, stage, Access::eTransferWrite);
        }
        flush_barriers(command);
        source->main_serial = destination->main_serial = current_->serial;
        const vk::ImageSubresourceLayers source_layers{in.aspects(), source_view.level, source_view.face, 1};
        const vk::ImageSubresourceLayers destination_layers{out.aspects(), destination_view.level,
                                                            destination_view.face, 1};
        if (blit) {
            const vk::ImageBlit region{
                .srcSubresource = source_layers,
                .srcOffsets = std::array{vk::Offset3D{from.left, from.top, 0},
                                         vk::Offset3D{from.right, from.bottom, 1}},
                .dstSubresource = destination_layers,
                .dstOffsets = std::array{vk::Offset3D{to.left, to.top, 0}, vk::Offset3D{to.right, to.bottom, 1}},
            };
            command.blitImage(*source->image, source_layout, *destination->image, destination_layout, region,
                              filter == CopyFilter::linear ? vk::Filter::eLinear : vk::Filter::eNearest);
        } else {
            const vk::ImageCopy region{
                .srcSubresource = source_layers, .srcOffset = {from.left, from.top, 0},
                .dstSubresource = destination_layers, .dstOffset = {to.left, to.top, 0},
                .extent = {static_cast<std::uint32_t>(from.right - from.left),
                           static_cast<std::uint32_t>(from.bottom - from.top), 1},
            };
            command.copyImage(*source->image, source_layout, *destination->image, destination_layout, region);
        }
        ++destination->version;
        ++statistics_.work.copies;
        statistics_.work.copied += std::uint64_t(to.right - to.left) * std::uint64_t(to.bottom - to.top) /
                                   (out.block * out.block) * out.host_bytes;
    }

    // ---- Clears and draws

    void clear(const Targets& targets, std::span<const Rect> rects, std::uint32_t flags, std::uint32_t argb, float z,
               std::uint32_t stencil) {
        if (!flags || (flags & ~7u)) {
            throw Refusal(text("Unsupported D3DCLEAR flags {}", hex(flags)));
        }
        auto pass = pass_targets(targets);
        if (pass_active_ && !(flags & 6) && !pass.depth.image && pass.color == pass_.color) {
            pass.depth = pass_.depth; // The color alone: no reason to leave the pass.
        }
        if (((flags & 6) && !pass.depth.image) || ((flags & 4) && !pass.depth.image->format.stencil)) {
            throw Refusal("A depth or stencil clear has no such target");
        }
        const auto extent = pass.extent();
        std::vector<vk::ClearRect> areas;
        for (const auto& rect : rects) {
            if (const auto area = clipped(rect, extent); area.extent.width && area.extent.height) {
                areas.push_back({.rect = area, .baseArrayLayer = 0, .layerCount = 1});
            }
        }
        std::vector<vk::ClearAttachment> clears;
        if (flags & 1) {
            const vk::ClearValue value{.color = vk::ClearColorValue{.float32 = color_components(argb)}};
            for (std::uint32_t i = 0; i < pass.color.size(); ++i) {
                if (pass.color[i].image) {
                    clears.push_back({.aspectMask = Aspect::eColor, .colorAttachment = i, .clearValue = value});
                    ++pass.color[i].image->version;
                }
            }
        }
        if (flags & 6) {
            vk::ImageAspectFlags aspects{};
            aspects |= flags & 2 ? Aspect::eDepth : Aspect{};
            aspects |= flags & 4 ? Aspect::eStencil : Aspect{};
            const auto depth = std::isfinite(z) ? std::clamp(z, 0.0f, 1.0f) : 0.0f;
            const auto masked = stencil & pass.depth.image->format.stencil_mask;
            clears.push_back({.aspectMask = aspects, .clearValue = {.depthStencil = {depth, masked}}});
            ++pass.depth.image->version;
        }
        if (areas.empty() || clears.empty()) {
            return;
        }
        const bool whole = std::ranges::any_of(areas, [&](const vk::ClearRect& area) { return area.rect.extent == extent; });
        for (const auto& target : pass.color) { // Nothing to zero first where this clears all there is.
            if (whole && (flags & 1) && target.image && target.image->description.levels == 1 &&
                target.image->faces() == 1 && target.image->extent(0) == vk::Extent3D{extent.width, extent.height, 1}) {
                target.image->unwritten[0] = target.image->any_unwritten = false;
            }
        }
        pass.each([&](const Attachment& target) { prepare(*target.image); });
        if (whole && (flags & 2) && pass.depth.image->transient && !transient_depth_) {
            end_pass();
            remake_depth(*pass.depth.image);
        }
        begin_pass(pass);
        if (flags & 4) {
            pass.depth.image->stencil = whole && pass.depth.image->extent(0) == vk::Extent3D{extent.width, extent.height, 1}
                ? std::optional(clears.back().clearValue.depthStencil.stencil) : std::nullopt;
        }
        if (whole && pass_commands_.empty()) { // The pass starts with it.
            for (const auto& one : clears) {
                if (one.aspectMask & Aspect::eColor) {
                    pass_clears_.color[one.colorAttachment] = one.clearValue.color;
                }
                if (one.aspectMask & Aspect::eDepth) {
                    pass_clears_.depth = one.clearValue.depthStencil.depth;
                }
                if (one.aspectMask & Aspect::eStencil) {
                    pass_clears_.stencil = one.clearValue.depthStencil.stencil;
                }
            }
            return;
        }
        std::array<vk::ClearAttachment, render_targets + 1> kept{};
        std::ranges::copy(clears, kept.begin());
        const auto count = static_cast<std::uint32_t>(clears.size());
        for (const auto& area : areas) {
            pass_commands_.add([kept, count, area](const Commands& to) {
                to.clearAttachments({count, kept.data()}, area);
            });
        }
    }

    void draw(const DrawCall& call);

    void hand_over(const ImageView& color, const std::shared_ptr<Image>& depth, VulkanFinishedFrame& frame,
                   const std::array<ImageView, 2>& more, const std::shared_ptr<Image>& spent) {
        const auto color_target = [this](const ImageView& view) -> ImageResource& {
            auto& found = *resource(view);
            if (!found.description.render_target || found.description.kind != ImageKind::flat || view.level) {
                throw Refusal("Only level zero of a flat color target can be handed over");
            }
            return found;
        };
        auto& target = color_target(color);
        std::array<ImageResource*, 2> others{};
        for (std::size_t i = 0; i < more.size(); ++i) others[i] = more[i].image ? &color_target(more[i]) : nullptr;
        auto* behind = depth ? resource(depth).get() : nullptr;
        if (behind && !behind->description.depth_stencil) {
            throw Refusal("The depth image to hand over is not one");
        }
        constexpr auto readers = Stage::eFragmentShader | Stage::eComputeShader;
        target.handed_over = true;
        if (spent && !depth && pass_active_ && pass_.depth.image == resource(spent)) {
            end_pass(PassEnd::frame);
        }
        prepare(target);
        VulkanFinishedFrame result;
        result.color = describe(target, single_view(target, 0, 0, false), Layout::eShaderReadOnlyOptimal);
        if (behind) {
            prepare(*behind);
            settle_depth(*behind, true);
            result.depth = describe(*behind, depth_view(*behind), Layout::eDepthStencilReadOnlyOptimal);
        }
        for (std::size_t i = 0; i < more.size(); ++i) {
            if (!others[i]) continue;
            prepare(*others[i]);
            result.more[i] = describe(*others[i], single_view(*others[i], 0, 0, false), Layout::eShaderReadOnlyOptimal);
        }
        if (!recorded_ && !behind && !others[0] && !others[1] && target.layout == Layout::eShaderReadOnlyOptimal) {
            result.timeline = *timeline_; // As it was handed over before, and nothing new to submit.
            result.value = current_->serial - 1;
            frame = result;
            return;
        }
        auto& command = main_commands();
        for (const auto& [image, layout] : {std::pair{&target, Layout::eShaderReadOnlyOptimal},
                                            std::pair{others[0], Layout::eShaderReadOnlyOptimal},
                                            std::pair{others[1], Layout::eShaderReadOnlyOptimal},
                                            std::pair{behind, Layout::eDepthStencilReadOnlyOptimal}}) {
            if (image) {
                transition(*image, layout, readers, Access::eShaderSampledRead);
                image->main_serial = current_->serial;
                ++image->version; // The user may write to it.
            }
        }
        flush_barriers(command);
        result.timeline = *timeline_;
        result.value = submit();
        frame = result;
    }

    void forget_buffer(std::uint64_t identity) noexcept {
        if (const auto found = buffers_.find(identity); found != buffers_.end()) {
            if (found->second.buffer) {
                retire(std::move(found->second.buffer));
            }
            buffers_.erase(found);
            auto& near = near_buffers_[identity % near_buffers_.size()];
            near = near.first == identity ? std::pair<std::uint64_t, CachedBuffer*>{} : near;
        }
    }

    void flush() {
        if (recorded_) {
            submit();
        }
    }

    [[nodiscard]] VulkanRendererStatistics statistics() const { return statistics_; }
    [[nodiscard]] bool lost() const { return lost_; }
    void lose() { lost_ = true; }
    void sample_depth(bool sampled) { transient_depth_ = lazy_memory_ && !sampled && !depth_read_; }
    void stop_preparing(std::chrono::milliseconds limit) {
        stop_preparing_ = true;
        const auto until = std::chrono::steady_clock::now() + limit;
        ahead_->stop();
        while ((preparing_ || !ahead_->idle()) && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    // ---- Pipelines between sessions

    [[nodiscard]] std::vector<std::byte> save_pipelines() const {
        std::vector<std::uint32_t> words{saved_pipelines_mark};
        const auto add = [&words](const PipelineKey& key) {
            words.push_back(key.count);
            words.insert(words.end(), key.words.begin(), key.words.begin() + key.count);
        };
        for (const auto& [key, pipeline] : pipelines_) {
            add(key);
        }
        // Those the thread still makes, or has made since the last one was needed, are kept as well.
        for (const auto& key : announced_) {
            if (!pipelines_.contains(key)) {
                add(key);
            }
        }
        std::vector<std::byte> result(words.size() * sizeof(std::uint32_t));
        std::memcpy(result.data(), words.data(), result.size());
        return result;
    }

    void prepare_pipelines(std::span<const std::byte> saved, const std::function<ProgramRef(std::uint64_t)>& find) {
        std::vector<std::uint32_t> words(saved.size() / sizeof(std::uint32_t));
        if (preparer_.joinable() || words.empty()) {
            return;
        }
        std::memcpy(words.data(), saved.data(), words.size() * sizeof(std::uint32_t));
        if (words.front() != saved_pipelines_mark) {
            return;
        }
        std::unordered_set<PipelineKey, WordKeyHash> seen;
        std::vector<std::unique_ptr<SavedPipeline>> list; // The parts point into themselves.
        for (std::size_t at = 1; at < words.size();) {
            PipelineKey key;
            key.count = words[at++];
            if (key.count > key.words.size() || key.count > words.size() - at) {
                break;
            }
            std::copy_n(words.begin() + static_cast<std::ptrdiff_t>(at), key.count, key.words.begin());
            at += key.count;
            for_this_card(key);
            auto entry = std::make_unique<SavedPipeline>();
            entry->key = key;
            if (!pipelines_.contains(key) && seen.insert(key).second && from_key(key, find, *entry)) {
                list.push_back(std::move(entry));
                announced_.push_back(key);
            }
        }
        if (list.empty()) {
            return;
        }
        preparing_ = true;
        preparer_ = std::thread([this, entries = std::move(list)] {
            std::atomic<std::size_t> next{};
            const auto work = [&] {
                try {
                    for (std::size_t i; !stop_preparing_ && (i = next++) < entries.size();) {
                        auto made = create_pipeline(entries[i]->parts);
                        const std::lock_guard lock(prepared_mutex_);
                        prepared_.emplace_back(entries[i]->key, std::move(made));
                    }
                } catch (const std::exception&) {
                    // A draw that needs the pipeline makes it, and reports the failure.
                }
            };
            // The game and the display need processors of their own.
            const auto processors = std::thread::hardware_concurrency();
            std::vector<std::thread> helpers;
            try {
                for (unsigned i = 1; i < std::min(4u, processors / 2); ++i) {
                    helpers.emplace_back(work);
                }
            } catch (const std::exception&) {
                // Fewer will do.
            }
            work();
            for (auto& helper : helpers) {
                helper.join();
            }
            preparing_ = false;
        });
    }

    // ---- Queries

    // The frame that holds everything recorded so far.
    [[nodiscard]] std::uint64_t mark() const { return recorded_ ? serial_ : serial_ - 1; }

    [[nodiscard]] bool reached(std::uint64_t mark) {
        if (mark <= completed_ || lost_) {
            return true;
        }
        if (mark >= serial_) {
            submit();
        }
        completed_ = std::max(completed_, timeline_.getCounterValue());
        return mark <= completed_;
    }

    // A count is the sum of its segments: one for each stretch of a rendering pass during which the same queries run.
    [[nodiscard]] std::uint64_t begin_occlusion() {
        close_segment();
        const auto id = ++last_occlusion_;
        occlusions_.emplace(id, Occlusion{.running = true});
        running_.push_back(id);
        return id;
    }

    void end_occlusion(std::uint64_t id) {
        if (std::erase(running_, id)) {
            close_segment();
            auto& query = occlusions_.at(id);
            query.running = false;
            query.mark = mark();
        }
    }

    [[nodiscard]] std::optional<std::uint64_t> occlusion(std::uint64_t id) {
        const auto found = occlusions_.find(id);
        if (found == occlusions_.end()) {
            return 0;
        }
        auto& query = found->second;
        if (query.running || !reached(query.mark)) {
            return std::nullopt;
        }
        for (const auto& segment : std::exchange(query.segments, {})) {
            if (!segment->samples && !lost_) {
                const auto [status, samples] = query_pools_[segment->slot / queries_per_pool].getResult<std::uint64_t>(
                    segment->slot % queries_per_pool, 1, sizeof(std::uint64_t),
                    vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWait);
                segment->samples = status == vk::Result::eSuccess ? samples : 0;
            }
            query.samples += segment->samples.value_or(0);
        }
        return query.samples;
    }

    void forget_occlusion(std::uint64_t id) noexcept {
        std::erase(running_, id);
        occlusions_.erase(id);
    }

private:
    static constexpr std::uint32_t queries_per_pool = 256;

    struct Segment {
        Segment(Core& owner, std::uint32_t index) : core(owner), slot(index) {}
        ~Segment() { core.free_slots_.push_back(slot); }
        Segment(const Segment&) = delete;
        Segment& operator=(const Segment&) = delete;

        Core& core;
        std::uint32_t slot;
        std::optional<std::uint64_t> samples{};
    };

    struct Occlusion {
        std::vector<std::shared_ptr<Segment>> segments{};
        std::uint64_t samples{};
        std::uint64_t mark{};
        bool running{};
    };

    // Called inside a pass, before a draw that is to be counted.
    void open_segment() {
        if (running_.empty() || segment_) {
            return;
        }
        if (free_slots_.empty()) {
            const auto first = static_cast<std::uint32_t>(query_pools_.size()) * queries_per_pool;
            query_pools_.push_back(device_.createQueryPool(
                {.queryType = vk::QueryType::eOcclusion, .queryCount = queries_per_pool}));
            free_slots_.reserve(query_pools_.size() * queries_per_pool); // So that a segment's end cannot fail.
            for (std::uint32_t slot = queries_per_pool; slot--;) {
                free_slots_.push_back(first + slot);
            }
        }
        const auto slot = free_slots_.back();
        free_slots_.pop_back();
        segment_ = std::make_shared<Segment>(*this, slot);
        for (const auto id : running_) {
            occlusions_.at(id).segments.push_back(segment_);
        }
        const auto pool = *query_pools_[slot / queries_per_pool];
        // The prologue runs before the main commands, and after whatever used the slot last.
        current_->prologue.resetQueryPool(pool, slot % queries_per_pool, 1);
        const auto control = options_.features.precise_occlusion ? vk::QueryControlFlagBits::ePrecise
                                                                 : vk::QueryControlFlags{};
        pass_commands_.add([pool, slot, control](const Commands& to) {
            to.beginQuery(pool, slot % queries_per_pool, control);
        });
        // The slot must outlive the commands even if the queries are forgotten at once.
        current_->retired.push_back(segment_);
    }

    void close_segment() {
        if (const auto segment = std::exchange(segment_, nullptr)) {
            pass_commands_.add([pool = *query_pools_[segment->slot / queries_per_pool],
                                slot = segment->slot % queries_per_pool](const Commands& to) { to.endQuery(pool, slot); });
        }
    }

    struct Chunk {
        std::shared_ptr<HostBuffer> buffer;
        vk::DeviceSize used{};
    };

    struct Frame {
        vk::raii::CommandPool pool{nullptr};
        vk::raii::CommandBuffer prologue{nullptr}; // Uploads that no earlier main command can observe.
        vk::raii::CommandBuffer main{nullptr};
        std::uint64_t serial{};
        vk::DeviceSize uploaded{};
        std::vector<Chunk> chunks;
        std::vector<vk::raii::DescriptorPool> set_pools;
        std::uint32_t sets{};
        std::vector<std::shared_ptr<void>> retired;
        vk::raii::QueryPool clock{nullptr}; // Two timestamps: where the work starts and where it is done.
    };

    struct Upload {
        vk::Buffer buffer;
        vk::DeviceSize offset{};
        std::byte* data{};
    };

    struct BufferRange {
        vk::Buffer buffer;
        vk::DeviceSize offset{};
    };

    struct CachedBuffer {
        std::uint64_t revision{};
        std::shared_ptr<DeviceBuffer> buffer;
        std::uint32_t base{};
        std::size_t size{};
        std::uint32_t sightings{};
        std::size_t streamed{};
    };

    struct ShaderModule {
        ProgramRef program; // Keeps the address unique.
        vk::raii::ShaderModule module{nullptr};
        std::uint32_t outputs{};
    };

    struct Geometry {
        std::array<vk::Buffer, 32> buffers{};
        std::array<vk::DeviceSize, 32> offsets{};
        std::array<vk::DeviceSize, 32> strides{};
        std::uint32_t bindings{};
        vk::Buffer indices;
        vk::DeviceSize index_offset{};
        vk::IndexType index_type{};
        std::uint32_t count{};
        std::uint32_t first{};
        std::int32_t vertex_offset{};
    };

    struct VertexLayout {
        std::array<vk::VertexInputBindingDescription, 32> bindings{};
        std::uint32_t binding_count{};
        std::array<vk::VertexInputAttributeDescription, 16> attributes{};
        std::uint32_t attribute_count{};
        std::array<std::int32_t, vertex_streams> stream_binding{};
        std::array<VertexElement, 16> converted{}; // By binding, offset by first_converted.
        std::uint32_t converted_count{};
        std::uint32_t first_converted{};
        bool defaults{};
    };

    // ---- Setup

    void create_layouts() {
        std::array<vk::DescriptorSetLayoutBinding, texture_binding + pixel_samplers> bindings{};
        for (std::uint32_t i = 0; i < bindings.size(); ++i) {
            bindings[i] = {.binding = i, .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                           .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment};
        }
        bindings[0].descriptorType = bindings[1].descriptorType = vk::DescriptorType::eUniformBufferDynamic;
        bindings[0].stageFlags = vk::ShaderStageFlagBits::eVertex;
        set_layout_ = device_.createDescriptorSetLayout({.bindingCount = static_cast<std::uint32_t>(bindings.size()),
                                                         .pBindings = bindings.data()});
        const vk::PushConstantRange constants{.stageFlags = vk::ShaderStageFlagBits::eVertex, .size = 16};
        pipeline_layout_ = device_.createPipelineLayout({
            .setLayoutCount = 1, .pSetLayouts = &*set_layout_,
            .pushConstantRangeCount = 1, .pPushConstantRanges = &constants,
        });
    }

    [[nodiscard]] HostBuffer create_host_buffer(vk::DeviceSize size, vk::BufferUsageFlags usage,
                                                vk::MemoryPropertyFlags preferred) {
        constexpr auto required = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
        HostBuffer result;
        result.size = size;
        result.buffer = device_.createBuffer({.size = size, .usage = usage});
        const auto needed = result.buffer.getMemoryRequirements();
        auto type = memory_.find_type(needed.memoryTypeBits, required | preferred);
        if (!type) {
            type = memory_.find_type(needed.memoryTypeBits, required);
        }
        if (!type) {
            throw Refusal("No host-visible Vulkan memory fits a staging buffer", out_of_video_memory);
        }
        result.memory = device_.allocateMemory({.allocationSize = needed.size, .memoryTypeIndex = *type});
        result.buffer.bindMemory(*result.memory, 0);
        result.data = static_cast<std::byte*>(result.memory.mapMemory(0, VK_WHOLE_SIZE));
        return result;
    }

    // ---- Frames

    void begin_frame() {
        frame_index_ = (frame_index_ + 1) % frames_.size();
        auto& frame = frames_[frame_index_];
        wait(frame.serial);
        if (*frame.clock && frame.serial) {
            const auto [result, at] = frame.clock.getResults<std::uint64_t>(
                0, 2, 2 * sizeof(std::uint64_t), sizeof(std::uint64_t), vk::QueryResultFlagBits::e64);
            if (result == vk::Result::eSuccess) {
                statistics_.card_ms += static_cast<double>((at[1] - at[0]) & clock_mask_) * clock_ms_;
            }
        }
        frame.retired.clear();
        for (auto& chunk : frame.chunks) {
            if (chunk.buffer->size == upload_chunk_size) {
                free_chunks_.push_back(std::move(chunk.buffer));
            }
        }
        // What a scene's loading took of them (a few hundred megabytes) isn't kept for good: those that no frame
        // needed for a second go.
        idle_chunks_ = std::min(idle_chunks_, free_chunks_.size());
        if (serial_ % 64 == 0) {
            if (idle_chunks_ > spare_chunks) {
                free_chunks_.resize(free_chunks_.size() - (idle_chunks_ - spare_chunks));
            }
            idle_chunks_ = free_chunks_.size();
        }
        frame.chunks.clear();
        for (auto& pool : frame.set_pools) {
            pool.reset();
        }
        frame.sets = 0;
        frame.uploaded = 0;
        frame.pool.reset();
        constexpr vk::CommandBufferBeginInfo once{.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit};
        frame.prologue.begin(once);
        frame.main.begin(once);
        if (*frame.clock) {
            frame.prologue.resetQueryPool(*frame.clock, 0, 2);
            frame.prologue.writeTimestamp2(Stage::eAllCommands, *frame.clock, 0);
        }
        frame.serial = ++serial_;
        current_ = &frame;
        recorded_ = false;
        buffers_copied_ = false;
        pass_active_ = false;
        pass_commands_.clear();
        pass_slots_.clear();
        bound_pipeline_ = nullptr;
        bound_set_ = nullptr;
        bound_bindings_ = 0;
        bound_indices_ = {};
        last_set_ = nullptr;
        last_pipeline_ = nullptr;
        dynamic_.reset();
        sets_.clear();
        constants_ = {};
    }

    // Whatever fails on the way leaves no command buffer to record into: the renderer is lost then.
    std::uint64_t submit() {
        try {
            return submit_frame();
        } catch (const vk::DeviceLostError&) {
            lost_ = true;
            throw;
        } catch (const std::exception& error) {
            lost_ = true;
            throw vk::DeviceLostError(text("The frame could not be submitted: {}", error.what()));
        }
    }

    // A driver short of memory for the submission itself is asked again for three seconds: work that ends frees some.
    void queue_submit(const vk::SubmitInfo2& work) {
        for (int attempt = 0;; ++attempt) {
            try {
                queue_.submit2(work);
                return;
            } catch (const vk::OutOfDeviceMemoryError&) {
                if (attempt == 60) throw;
            } catch (const vk::OutOfHostMemoryError&) {
                if (attempt == 60) throw;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }

    std::uint64_t submit_frame() {
        auto& frame = *current_;
        end_pass();
        {
            const std::lock_guard lock(let_go_mutex_);
            while (let_go_) {
                frame.retired.push_back(let_go_);
                let_go_ = std::exchange(let_go_->let_go_before, nullptr);
            }
        }
        if (buffers_copied_) { // They share this barrier. Images have their own.
            const vk::MemoryBarrier2 uploads{
                .srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
                .dstStageMask = Stage::eVertexInput, .dstAccessMask = Access::eVertexAttributeRead | Access::eIndexRead,
            };
            frame.prologue.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &uploads});
            ++statistics_.work.barriers;
        }
        frame.prologue.end();
        if (*frame.clock) {
            frame.main.writeTimestamp2(Stage::eAllCommands, *frame.clock, 1);
        }
        frame.main.end();
        const std::array commands{vk::CommandBufferSubmitInfo{.commandBuffer = *frame.prologue},
                                  vk::CommandBufferSubmitInfo{.commandBuffer = *frame.main}};
        const vk::SemaphoreSubmitInfo signal{.semaphore = *timeline_, .value = frame.serial,
                                             .stageMask = Stage::eAllCommands};
        queue_submit(vk::SubmitInfo2{
            .commandBufferInfoCount = static_cast<std::uint32_t>(commands.size()),
            .pCommandBufferInfos = commands.data(),
            .signalSemaphoreInfoCount = 1, .pSignalSemaphoreInfos = &signal,
        });
        ++statistics_.submissions;
        const auto serial = frame.serial;
        begin_frame();
        if (samplers_.size() > sampler_limit) {
            wait(serial);
            last_samplers_ = {};
            samplers_.clear();
            custom_borders_ = 0;
        }
        return serial;
    }

    void wait(std::uint64_t serial) {
        if (serial <= completed_) {
            return;
        }
        const vk::SemaphoreWaitInfo info{.semaphoreCount = 1, .pSemaphores = &*timeline_, .pValues = &serial};
        for (std::uint32_t seconds = 1; device_.waitSemaphores(info, 1'000'000'000) == vk::Result::eTimeout;
             ++seconds) {
            if (options_.waiting) {
                options_.waiting(seconds);
            }
            if (seconds >= given_up_after) {
                lost_ = true;
                throw vk::DeviceLostError("The graphics card has not finished a frame in 30 seconds");
            }
        }
        completed_ = serial;
    }

    // Commands that come after everything recorded so far, outside rendering.
    vk::raii::CommandBuffer& main_commands() {
        end_pass();
        recorded_ = true;
        return current_->main;
    }

    // Commands that may precede the main ones if none of those uses the image yet.
    vk::raii::CommandBuffer& upload_commands(const ImageResource& image) {
        if (image.main_serial == current_->serial) {
            return main_commands();
        }
        recorded_ = true;
        return current_->prologue;
    }

    Upload reserve(vk::DeviceSize size, vk::DeviceSize alignment = 16) {
        auto& frame = *current_;
        const auto aligned = [&](vk::DeviceSize offset) { return (offset + alignment - 1) / alignment * alignment; };
        if (frame.chunks.empty() || aligned(frame.chunks.back().used) + size > frame.chunks.back().buffer->size) {
            Chunk chunk;
            if (size <= upload_chunk_size && !free_chunks_.empty()) {
                chunk.buffer = std::move(free_chunks_.back());
                free_chunks_.pop_back();
                idle_chunks_ = std::min(idle_chunks_, free_chunks_.size());
            } else {
                using BufferUsage = vk::BufferUsageFlagBits;
                chunk.buffer = std::make_shared<HostBuffer>(create_host_buffer(
                    std::max(size, upload_chunk_size),
                    BufferUsage::eTransferSrc | BufferUsage::eVertexBuffer | BufferUsage::eIndexBuffer |
                        BufferUsage::eUniformBuffer,
                    {}));
            }
            frame.chunks.push_back(std::move(chunk));
        }
        auto& chunk = frame.chunks.back();
        const auto offset = aligned(chunk.used);
        chunk.used = offset + size;
        frame.uploaded += size;
        statistics_.streamed_bytes += size;
        return {*chunk.buffer->buffer, offset, chunk.buffer->data + offset};
    }

    // ---- Image resources

    [[nodiscard]] vk::ImageCreateInfo image_info(const ImageDesc& desc, const PixelFormat& format) const {
        vk::ImageCreateInfo info{
            .imageType = desc.kind == ImageKind::volume ? vk::ImageType::e3D : vk::ImageType::e2D,
            .format = format.format,
            .extent = {desc.width, desc.height, desc.depth},
            .mipLevels = desc.levels,
            .arrayLayers = desc.kind == ImageKind::cube ? 6u : 1u,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = Usage::eTransferSrc | Usage::eTransferDst,
        };
        info.usage |= desc.depth_stencil ? Usage::eDepthStencilAttachment : Usage::eSampled;
        if (desc.render_target) {
            info.usage |= Usage::eColorAttachment;
        }
        if (physical_.getFormatProperties(format.format).optimalTilingFeatures & Feature::eSampledImage) {
            info.usage |= Usage::eSampled; // Depth too, for what hand_over gives it to.
        }
        if (desc.kind == ImageKind::cube) {
            info.flags |= vk::ImageCreateFlagBits::eCubeCompatible;
        }
        if (format.srgb != vk::Format::eUndefined) {
            info.flags |= vk::ImageCreateFlagBits::eMutableFormat;
        }
        return info;
    }

    // Not what the guest may lock: D16_LOCKABLE, D32F_LOCKABLE.
    [[nodiscard]] bool stays_in_tiles(const ImageDesc& desc) const {
        return transient_depth_ && desc.depth_stencil && desc.levels == 1 && desc.format != 70 && desc.format != 82;
    }

    [[nodiscard]] ImageRef create_resource(const ImageDesc& desc) {
        auto result = std::make_shared<ImageResource>();
        result->description = desc;
        result->format = *image_format(desc);
        auto info = image_info(desc, result->format);
        result->transient = stays_in_tiles(desc);
        if (result->transient) {
            info.usage = Usage::eDepthStencilAttachment | Usage::eTransientAttachment;
        }
        const std::array formats{result->format.format, result->format.srgb};
        const vk::ImageFormatListCreateInfo list{.viewFormatCount = 2, .pViewFormats = formats.data()};
        if (result->format.srgb != vk::Format::eUndefined) {
            info.pNext = &list;
        }
        result->image = device_.createImage(info);
        result->memory = memory_.allocate(result->image.getMemoryRequirements(), true, result->transient,
                                            !desc.render_target && !desc.depth_stencil);
        result->image.bindMemory(result->memory.memory(), result->memory.offset());
        result->unwritten.assign(static_cast<std::size_t>(desc.levels) * result->faces(), true);
        if (!desc.depth_stencil) {
            result->sampled = create_sampled_view(*result, result->format.format);
        }
        return result;
    }

    // An ordinary image in the place of one that stays in the tiles. What it held is gone.
    void remake_depth(ImageResource& image) {
        const bool transient = std::exchange(transient_depth_, false);
        auto made = create_resource(image.description);
        auto old = std::make_shared<ImageResource>();
        std::swap(old->memory, image.memory);
        std::swap(old->image, image.image);
        std::swap(old->attachments, image.attachments);
        std::swap(image.memory, made->memory);
        std::swap(image.image, made->image);
        retire(std::move(old));
        transient_depth_ = transient && !depth_read_;
        image.transient = false;
        image.layout = Layout::eUndefined;
        image.stages = {};
        image.writes = image.accesses = {};
        image.depth = ImageResource::Depth::fresh;
        image.stencil = 0;
        image.stencil_stored = false;
    }

    // All of a depth image into its memory, for what reads that or writes a part of it.
    void settle_depth(ImageResource& image, bool depth_alone = false) {
        if (!image.format.depth) {
            return;
        }
        if (image.transient && !depth_alone) {
            report("A depth image is read or written outside a pass: they are all kept in memory from now on");
            end_pass();
            depth_read_ = true;
            remake_depth(image);
        }
        if (image.depth == ImageResource::Depth::stored && (depth_alone || image.stencil_stored)) {
            return;
        }
        PassTargets targets;
        targets.depth.image = image.shared_from_this();
        end_pass();
        begin_pass(targets);
        end_pass(PassEnd::settled);
    }

    // The depth of a depth image for a program to read. Null: this card can't, or not yet.
    [[nodiscard]] vk::ImageView depth_view(ImageResource& image) const {
        const auto features = physical_.getFormatProperties(image.format.format).optimalTilingFeatures;
        if (features & Feature::eSampledImage && !image.transient && !*image.depth_sampled) {
            const vk::ImageViewUsageCreateInfo usage{.usage = Usage::eSampled};
            image.depth_sampled = device_.createImageView({
                .pNext = &usage, .image = *image.image, .viewType = vk::ImageViewType::e2D,
                .format = image.format.format, .subresourceRange = {Aspect::eDepth, 0, 1, 0, 1},
            });
        }
        return *image.depth_sampled;
    }

    [[nodiscard]] vk::raii::ImageView create_sampled_view(const ImageResource& image, vk::Format format) const {
        const vk::ImageViewUsageCreateInfo usage{.usage = Usage::eSampled};
        constexpr std::array types{vk::ImageViewType::e2D, vk::ImageViewType::eCube, vk::ImageViewType::e3D};
        return device_.createImageView({
            .pNext = &usage, .image = *image.image,
            .viewType = types[static_cast<std::size_t>(image.description.kind)], .format = format,
            .components = image.format.swizzle, .subresourceRange = image.everything(),
        });
    }

    [[nodiscard]] vk::ImageView single_view(ImageResource& image, std::uint32_t level, std::uint32_t face,
                                            bool attachment) const {
        auto& views = attachment ? image.attachments : image.single_sampled;
        const auto key = level * 8 + face;
        if (const auto found = views.find(key); found != views.end()) {
            return *found->second;
        }
        const vk::ImageViewUsageCreateInfo usage{
            .usage = !attachment ? Usage::eSampled
                     : image.format.depth ? Usage::eDepthStencilAttachment
                                          : Usage::eColorAttachment,
        };
        auto view = device_.createImageView({
            .pNext = &usage, .image = *image.image, .viewType = vk::ImageViewType::e2D, .format = image.format.format,
            .components = attachment ? vk::ComponentMapping{} : image.format.swizzle,
            .subresourceRange = {image.format.aspects(), level, 1, face, 1},
        });
        return *views.emplace(key, std::move(view)).first->second;
    }

    [[nodiscard]] const ImageRef& resource(const std::shared_ptr<Image>& image) const {
        if (!image || image->maker() != this) {
            throw Refusal(image ? "The image belongs to another renderer" : "The image is null");
        }
        return static_cast<const VulkanImage&>(*image).resource();
    }

    [[nodiscard]] ImageRef resource(const ImageView& view) const {
        auto result = resource(view.image);
        if (view.level >= result->description.levels || view.face >= result->faces()) {
            throw Refusal(text("The image has no level {} of face {}", view.level, view.face));
        }
        return result;
    }

    static void check_rect(const ImageResource& image, std::uint32_t level, const Rect& rect) {
        const auto extent = image.extent(level);
        const auto width = static_cast<std::int32_t>(extent.width);
        const auto height = static_cast<std::int32_t>(extent.height);
        const auto block = static_cast<std::int32_t>(image.format.block);
        if (rect.left < 0 || rect.top < 0 || rect.right > width || rect.bottom > height || rect.left >= rect.right ||
            rect.top >= rect.bottom || image.description.kind == ImageKind::volume || rect.left % block ||
            rect.top % block || (rect.right % block && rect.right != width) ||
            (rect.bottom % block && rect.bottom != height)) {
            throw Refusal(text("Invalid copy rectangle ({}, {}, {}, {}) for a {}x{} surface", rect.left,
                                      rect.top, rect.right, rect.bottom, width, height));
        }
    }

    static vk::Rect2D clipped(const Rect& rect, vk::Extent2D extent) {
        const auto width = static_cast<std::int32_t>(extent.width);
        const auto height = static_cast<std::int32_t>(extent.height);
        const auto left = std::clamp(rect.left, 0, width);
        const auto top = std::clamp(rect.top, 0, height);
        return {{left, top}, {static_cast<std::uint32_t>(std::max(std::clamp(rect.right, 0, width) - left, 0)),
                              static_cast<std::uint32_t>(std::max(std::clamp(rect.bottom, 0, height) - top, 0))}};
    }

    static VulkanFinishedImage describe(const ImageResource& image, vk::ImageView view, Layout layout) {
        return {.image = *image.image, .view = view, .format = image.format.format,
                .extent = {image.description.width, image.description.height}, .layout = layout};
    }

    // Queues the barrier that a use needs, and returns whether there is one.
    bool transition(ImageResource& image, Layout layout, Stages stages, Accesses accesses) {
        constexpr Accesses all_writes = Access::eTransferWrite | Access::eColorAttachmentWrite |
                                        Access::eDepthStencilAttachmentWrite;
        const auto writes = accesses & all_writes;
        if (image.layout == layout && !writes && !image.writes && (image.stages & stages) == stages &&
            (image.accesses & accesses) == accesses) {
            return false;
        }
        barriers_.push_back({
            .srcStageMask = image.stages, .srcAccessMask = image.writes, .dstStageMask = stages,
            .dstAccessMask = accesses, .oldLayout = image.layout, .newLayout = layout,
            .srcQueueFamilyIndex = vk::QueueFamilyIgnored, .dstQueueFamilyIndex = vk::QueueFamilyIgnored,
            .image = *image.image, .subresourceRange = image.everything(),
        });
        image.layout = layout;
        image.stages = stages;
        image.writes = writes;
        image.accesses = accesses;
        return true;
    }

    void flush_barriers(const vk::raii::CommandBuffer& command) {
        if (!barriers_.empty()) {
            command.pipelineBarrier2({.imageMemoryBarrierCount = static_cast<std::uint32_t>(barriers_.size()),
                                      .pImageMemoryBarriers = barriers_.data()});
            barriers_.clear();
            ++statistics_.work.barriers;
        }
    }

    struct AspectCopies {
        std::array<vk::BufferImageCopy, 2> regions{};
        std::uint32_t count{};
        operator vk::ArrayProxy<const vk::BufferImageCopy>() const { return {count, regions.data()}; }
    };

    static AspectCopies aspect_copies(const ImageResource& image, std::uint32_t level, std::uint32_t face,
                                      vk::Offset3D offset, vk::Extent3D extent, vk::DeviceSize main_offset,
                                      vk::DeviceSize stencil_offset) {
        AspectCopies result;
        result.regions[0] = {
            .bufferOffset = main_offset,
            .imageSubresource = {image.format.depth ? Aspect::eDepth : Aspect::eColor, level, face, 1},
            .imageOffset = offset, .imageExtent = extent,
        };
        result.count = 1;
        if (image.format.stencil) {
            result.regions[1] = result.regions[0];
            result.regions[1].bufferOffset = stencil_offset;
            result.regions[1].imageSubresource.aspectMask = Aspect::eStencil;
            result.count = 2;
        }
        return result;
    }

    // Zeroes subresources that were never written, before the first use that could read them.
    void prepare(ImageResource& image) {
        if (!image.any_unwritten) {
            return;
        }
        if (image.format.depth && image.description.levels == 1) { // Its first pass does it.
            image.unwritten[0] = image.any_unwritten = false;
            image.depth = ImageResource::Depth::fresh;
            image.stencil = 0;
            image.stencil_stored = false;
            return;
        }
        auto& command = upload_commands(image);
        const bool blocks = image.format.block != 1 && !image.format.decoded();
        transition(image, Layout::eTransferDstOptimal, blocks ? Stage::eCopy : Stage::eClear, Access::eTransferWrite);
        flush_barriers(command);
        for (std::uint32_t level = 0; level < image.description.levels; ++level) {
            for (std::uint32_t face = 0; face < image.faces(); ++face) {
                if (!image.unwritten[image.subresource(level, face)]) {
                    continue;
                }
                const vk::ImageSubresourceRange range{image.format.aspects(), level, 1, face, 1};
                if (blocks) {
                    const auto extent = image.extent(level);
                    const auto size = vk::DeviceSize{(extent.width + 3) / 4} * ((extent.height + 3) / 4) *
                                      extent.depth * image.format.host_bytes;
                    const auto zeros = reserve(size);
                    std::memset(zeros.data, 0, static_cast<std::size_t>(size));
                    command.copyBufferToImage(zeros.buffer, *image.image, Layout::eTransferDstOptimal,
                                              aspect_copies(image, level, face, {}, extent, zeros.offset, 0));
                } else if (image.format.depth) {
                    command.clearDepthStencilImage(*image.image, Layout::eTransferDstOptimal,
                                                   vk::ClearDepthStencilValue{0, 0}, range);
                } else {
                    // Zeroed DXT1 blocks are opaque black.
                    const bool opaque = image.format.decoded() && image.format.guest_bytes == 8;
                    const vk::ClearColorValue black{.float32 = std::array{0.0f, 0.0f, 0.0f, opaque ? 1.0f : 0.0f}};
                    command.clearColorImage(*image.image, Layout::eTransferDstOptimal, black, range);
                }
                statistics_.work.clears += !blocks;
                image.unwritten[image.subresource(level, face)] = false;
            }
        }
        image.any_unwritten = false;
    }

    void write(ImageResource& image, std::uint32_t level, std::uint32_t face, const ImageRegion& region,
               std::span<const std::byte> bytes, std::uint32_t row_pitch, std::uint32_t slice_pitch) {
        const auto& format = image.format;
        const auto extent = image.extent(level);
        const auto block = format.block;
        const auto padded = [&](std::uint32_t size) { return (size + block - 1) / block * block; };
        const auto fits = [](std::uint32_t start, std::uint32_t size, std::uint32_t limit) {
            return size && start <= limit && size <= limit - start;
        };
        if (!fits(region.left, region.width, padded(extent.width)) ||
            !fits(region.top, region.height, padded(extent.height)) ||
            !fits(region.front, region.depth, extent.depth) || region.left % block || region.top % block ||
            region.left >= extent.width || region.top >= extent.height) {
            throw Refusal(text("The region {}x{}x{} at ({}, {}, {}) is outside a {}x{}x{} level", region.width,
                                      region.height, region.depth, region.left, region.top, region.front, extent.width,
                                      extent.height, extent.depth));
        }
        const vk::Extent3D size{std::min(region.width, extent.width - region.left),
                                std::min(region.height, extent.height - region.top), region.depth};
        if (block != 1 && ((size.width % block && region.left + size.width != extent.width) ||
                           (size.height % block && region.top + size.height != extent.height))) {
            throw Refusal("A compressed region must be aligned to blocks");
        }
        const auto columns = padded(size.width) / block;
        const auto rows = padded(size.height) / block;
        const auto guest_row = static_cast<std::size_t>(columns) * format.guest_bytes;
        // A decoded row of blocks is four rows of texels, fewer at the lower edge.
        const auto host_row = format.decoded() ? std::size_t{size.width} * 4 * format.host_bytes
                                               : static_cast<std::size_t>(columns) * format.host_bytes;
        const auto slice_bytes = format.decoded() ? std::size_t{size.width} * size.height * format.host_bytes
                                                  : host_row * rows;
        const auto row_count = static_cast<std::size_t>(rows) * size.depth;
        const auto needed = static_cast<std::size_t>(size.depth - 1) * slice_pitch +
                            static_cast<std::size_t>(rows - 1) * row_pitch + guest_row;
        if ((rows > 1 && row_pitch < guest_row) || bytes.size() < needed) {
            throw Refusal(text("{} bytes with pitch {} are too few for a {}x{}x{} region", bytes.size(),
                                      row_pitch, size.width, size.height, size.depth));
        }
        const auto stencil_start = (slice_bytes * size.depth + 15) & ~std::size_t{15};
        const auto upload = reserve(stencil_start + (format.stencil ? columns * row_count : 0));
        for (std::size_t slice = 0; slice < size.depth; ++slice) {
            for (std::size_t row = 0; row < rows; ++row) {
                const auto index = slice * rows + row;
                const auto* from = bytes.data() + slice * slice_pitch + row * row_pitch;
                if (format.decoded()) {
                    const auto top = static_cast<std::uint32_t>(row) * block;
                    decode_blocks(image.description.format, from, upload.data + slice * slice_bytes + row * host_row,
                                  size.width, std::min(size.height - top, block));
                } else if (format.conversion == Conversion::none) {
                    std::memcpy(upload.data + index * host_row, from, guest_row);
                } else {
                    convert_to_host(format, from, upload.data + index * host_row,
                                    format.stencil ? upload.data + stencil_start + index * columns : nullptr, columns);
                }
            }
        }
        const auto subresource = image.subresource(level, face);
        const bool whole = size == extent;
        if (image.any_unwritten && ((!whole && image.unwritten[subresource]) || format.depth)) {
            prepare(image);
        }
        settle_depth(image);
        image.stencil.reset();
        auto& command = upload_commands(image);
        transition(image, Layout::eTransferDstOptimal, Stage::eCopy, Access::eTransferWrite);
        flush_barriers(command);
        const vk::Offset3D offset{static_cast<std::int32_t>(region.left), static_cast<std::int32_t>(region.top),
                                  static_cast<std::int32_t>(region.front)};
        command.copyBufferToImage(upload.buffer, *image.image, Layout::eTransferDstOptimal,
                                  aspect_copies(image, level, face, offset, size, upload.offset,
                                                upload.offset + stencil_start));
        ++image.version;
        if (image.any_unwritten) {
            image.unwritten[subresource] = false;
            image.any_unwritten = std::ranges::find(image.unwritten, true) != image.unwritten.end();
        }
    }

    // ---- Rendering passes

    [[nodiscard]] PassTargets pass_targets(const Targets& targets) const {
        PassTargets result;
        for (std::size_t i = 0; i < targets.color.size(); ++i) {
            if (!targets.color[i]) {
                continue;
            }
            result.color[i] = {resource(targets.color[i]), targets.color[i].level, targets.color[i].face};
            if (!result.color[i].image->description.render_target) {
                throw Refusal(text("Color target {} is not a render target", i));
            }
        }
        if (targets.depth) {
            result.depth = {resource(targets.depth), targets.depth.level, targets.depth.face};
            if (!result.depth.image->description.depth_stencil) {
                throw Refusal("The depth target is not a depth image");
            }
        }
        if (!result.color_count() && !result.depth.image) {
            throw Refusal("There is no render target");
        }
        return result;
    }

    // The same for a draw, whose targets are mostly the last one's. What is kept of an image that is gone may outlive
    // its last use by the card, and is not drawn to again.
    [[nodiscard]] const PassTargets& draw_targets(const Targets& targets) {
        const auto same = [&](const ImageView& view, const Attachment& last) {
            if (!view.image || !last.image) {
                return !view.image && !last.image;
            }
            return view.image->maker() == this && view.level == last.level && view.face == last.face &&
                   static_cast<const VulkanImage&>(*view.image).resource().get() == last.image.get();
        };
        bool known = drawn_extent_.width && same(targets.depth, drawn_targets_.depth);
        for (std::size_t i = 0; known && i < render_targets; ++i) {
            known = same(targets.color[i], drawn_targets_.color[i]);
        }
        if (!known) {
            drawn_extent_ = vk::Extent2D{};
            drawn_targets_ = pass_targets(targets);
            drawn_extent_ = drawn_targets_.extent();
        }
        return drawn_targets_;
    }

    // Why a pass ends, which says what of its depth is still wanted.
    enum class PassEnd {
        interrupted, // It may go on.
        switched,    // Others are drawn to.
        frame,       // The frame is done, and nobody asked for its depth.
        settled,     // Begun only to have all in memory.
    };
    // What a pass begins by clearing, all over.
    struct PassClears {
        std::array<std::optional<vk::ClearColorValue>, render_targets> color{};
        std::optional<float> depth;
        std::optional<std::uint32_t> stencil;
    };

    void begin_pass(const PassTargets& targets) {
        recorded_ = true;
        if (pass_active_ && targets == pass_) {
            return;
        }
        if (pass_active_) {
            const auto left = pass_.color;
            end_pass(PassEnd::switched);
            // A texture drawn is made ready to be sampled here: later it would end the pass it is sampled in.
            for (const auto& target : left) {
                if (target.image && target.image->textured && !targets.uses(target.image.get())) {
                    transition(*target.image, Layout::eShaderReadOnlyOptimal, Stage::eFragmentShader,
                               Access::eShaderSampledRead);
                }
            }
        }
        targets.each([&](const Attachment& target) {
            if (target.image->format.depth) {
                transition(*target.image, Layout::eAttachmentOptimal,
                           Stage::eEarlyFragmentTests | Stage::eLateFragmentTests,
                           Access::eDepthStencilAttachmentRead | Access::eDepthStencilAttachmentWrite);
            } else {
                transition(*target.image, Layout::eAttachmentOptimal, Stage::eColorAttachmentOutput,
                           Access::eColorAttachmentRead | Access::eColorAttachmentWrite);
            }
            target.image->main_serial = current_->serial;
        });
        pass_barriers_.swap(barriers_);
        barriers_.clear();
        pass_ = targets;
        pass_clears_ = {};
        pass_stencil_ = targets.depth.image ? targets.depth.image->stencil : std::nullopt;
        pass_active_ = true;
    }

    // Whether the next pass will clear the depth, as all before it did. It is a guess where the image is used again in
    // another frame; if it was wrong once, all depth is stored from then on. A card with memory of its own gains next to
    // nothing by it, and stores all.
    [[nodiscard]] bool drops_depth(PassEnd why) const {
        constexpr std::uint32_t sure = 8;
        const auto& image = *pass_.depth.image;
        if (keep_depth_ || !guess_depth_ || why == PassEnd::interrupted || why == PassEnd::settled || image.cleared_starts < sure) {
            return false;
        }
        // A frame that turns to a texture in the middle comes back to its own depth.
        return why == PassEnd::frame ||
               std::ranges::none_of(pass_.color, [](const Attachment& a) { return a.image && a.image->handed_over; });
    }

    // Records the pass that ends: what it waits for, what it loads, its commands and what it stores.
    void end_pass(PassEnd why = PassEnd::interrupted) {
        if (!pass_active_) {
            return;
        }
        close_segment();
        finish_pipelines();
        pass_active_ = false;
        using Load = vk::AttachmentLoadOp;
        using Store = vk::AttachmentStoreOp;
        using Depth = ImageResource::Depth;
        const auto extent = pass_.extent();
        const auto covered = [&](const ImageResource& image) {
            return image.description.levels == 1 && image.faces() == 1 && image.extent(0) == vk::Extent3D{extent.width, extent.height, 1};
        };
        auto& work = statistics_.work;
        const auto count = [&](const vk::RenderingAttachmentInfo& info, std::uint64_t texel_bytes) {
            const auto bytes = std::uint64_t{extent.width} * extent.height * texel_bytes;
            work.loaded += info.loadOp == Load::eLoad ? bytes : 0;
            work.stored += info.storeOp == Store::eStore ? bytes : 0;
        };
        // What an image held isn't wanted where the pass clears all of it.
        const auto forget = [&](const ImageResource& image) {
            for (auto& barrier : pass_barriers_) {
                if (barrier.image == *image.image && barrier.newLayout == Layout::eAttachmentOptimal) {
                    barrier.oldLayout = Layout::eUndefined;
                }
            }
        };
        std::array<vk::RenderingAttachmentInfo, render_targets> colors{};
        for (std::size_t i = 0; i < colors.size(); ++i) {
            const auto& target = pass_.color[i];
            if (!target.image) {
                continue;
            }
            colors[i] = {.imageView = single_view(*target.image, target.level, target.face, true),
                         .imageLayout = Layout::eAttachmentOptimal, .loadOp = Load::eLoad, .storeOp = Store::eStore};
            if (const auto& clear = pass_clears_.color[i]) {
                colors[i].loadOp = Load::eClear;
                colors[i].clearValue.color = *clear;
                if (covered(*target.image)) {
                    forget(*target.image);
                }
            }
            count(colors[i], target.image->format.host_bytes);
        }
        vk::RenderingAttachmentInfo depth{};
        vk::RenderingAttachmentInfo stencil{};
        const bool has_stencil = pass_.depth.image && pass_.depth.image->format.stencil;
        if (pass_.depth.image) {
            auto& image = *pass_.depth.image;
            depth = {.imageView = single_view(image, pass_.depth.level, pass_.depth.face, true),
                     .imageLayout = Layout::eAttachmentOptimal, .loadOp = Load::eLoad, .storeOp = Store::eStore};
            stencil = depth;
            const bool whole = covered(image);
            const bool cleared = pass_clears_.depth && whole;
            if (!cleared && image.depth == Depth::dropped) {
                keep_depth_ = true;
                report("A depth image was still wanted after its frame: depth is stored from now on");
            }
            image.cleared_starts = cleared ? image.cleared_starts + 1 : 0;
            const auto fill = pass_clears_.depth ? pass_clears_.depth
                              : image.depth == Depth::stored ? std::optional<float>()
                                                             : std::optional(image.depth == Depth::dropped ? 1.0f : 0.0f);
            if (fill) {
                depth.loadOp = Load::eClear;
                depth.clearValue.depthStencil.depth = *fill;
            }
            if (const auto value = pass_clears_.stencil ? pass_clears_.stencil : pass_stencil_) {
                stencil.loadOp = Load::eClear;
                stencil.clearValue.depthStencil.stencil = *value;
            }
            if (whole && depth.loadOp == Load::eClear && (!has_stencil || stencil.loadOp == Load::eClear)) {
                forget(image);
            }
            const bool drops = whole && drops_depth(why);
            depth.storeOp = drops ? Store::eDontCare : Store::eStore;
            image.depth = drops ? Depth::dropped : Depth::stored;
            if (drops && !image.stencil) {
                image.stencil = 0; // As good as any other.
            }
            image.stencil_stored = !has_stencil || !whole || !image.stencil || why == PassEnd::settled;
            stencil.storeOp = image.stencil_stored ? Store::eStore : Store::eDontCare;
            count(depth, image.format.host_bytes == 2 ? 2 : float_depth(image.format.format) ? 4 : 3);
            if (has_stencil) {
                count(stencil, 1);
            }
        }
        const auto& command = current_->main;
        if (!pass_barriers_.empty()) {
            command.pipelineBarrier2({
                .imageMemoryBarrierCount = static_cast<std::uint32_t>(pass_barriers_.size()),
                .pImageMemoryBarriers = pass_barriers_.data(),
            });
            pass_barriers_.clear();
            ++work.barriers;
        }
        command.beginRendering({
            .renderArea = {{0, 0}, extent}, .layerCount = 1, .colorAttachmentCount = pass_.color_count(),
            .pColorAttachments = colors.data(), .pDepthAttachment = pass_.depth.image ? &depth : nullptr,
            .pStencilAttachment = has_stencil ? &stencil : nullptr,
        });
        pass_commands_.play(command);
        command.endRendering();
        ++statistics_.rendering_passes;
        ++work.passes;
        pass_ = {};
    }

    // Makes an image readable by pixel programs, leaving the current pass only if a barrier is needed.
    void sample(ImageResource& image) {
        if (image.layout != Layout::eShaderReadOnlyOptimal) {
            auto& command = upload_commands(image);
            transition(image, Layout::eShaderReadOnlyOptimal, Stage::eFragmentShader, Access::eShaderSampledRead);
            flush_barriers(command);
        }
        image.textured = true;
        image.main_serial = current_->serial;
    }

    // D3D9 leaves reading a bound target undefined. Sampling its contents before the draw is well defined here.
    const ImageRef& snapshot(ImageResource& image) {
        if (!image.snapshot) {
            auto desc = image.description;
            desc.render_target = false;
            image.snapshot = create_resource(desc);
            std::ranges::fill(image.snapshot->unwritten, false);
            image.snapshot->any_unwritten = false;
        }
        if (image.snapshot_version != image.version) {
            auto& command = main_commands();
            transition(image, Layout::eTransferSrcOptimal, Stage::eCopy, Access::eTransferRead);
            transition(*image.snapshot, Layout::eTransferDstOptimal, Stage::eCopy, Access::eTransferWrite);
            image.main_serial = image.snapshot->main_serial = current_->serial;
            flush_barriers(command);
            std::vector<vk::ImageCopy> regions;
            for (std::uint32_t level = 0; level < image.description.levels; ++level) {
                const vk::ImageSubresourceLayers layers{Aspect::eColor, level, 0, image.faces()};
                regions.push_back({.srcSubresource = layers, .dstSubresource = layers, .extent = image.extent(level)});
            }
            command.copyImage(*image.image, Layout::eTransferSrcOptimal, *image.snapshot->image,
                              Layout::eTransferDstOptimal, regions);
            image.snapshot_version = image.version;
        }
        return image.snapshot;
    }

    // ---- Samplers

    [[nodiscard]] vk::Sampler sampler(const SamplerState& state, const ImageResource& image) {
        constexpr std::uint32_t border = 4;
        SamplerState key = state;
        const auto filter = [&](std::uint32_t& value, const char* name) {
            if (value > 3) {
                throw Refusal(text("Unsupported D3DTEXTUREFILTERTYPE {} for {}", value, name));
            }
            value = std::max(value, 1u);
        };
        filter(key.magnify, "magnification");
        filter(key.minify, "minification");
        if (key.mip > 2) {
            throw Refusal(text("Unsupported D3DTEXTUREFILTERTYPE {} for mipmaps", key.mip));
        }
        const auto features = physical_features(image.format.format);
        if (!(features & Feature::eSampledImageFilterLinear)) {
            if (key.magnify > 1 || key.minify > 1 || key.mip > 1) {
                report(text("{} has no linear filtering and is point sampled",
                                   format_name(image.description.format)));
            }
            key.magnify = key.minify = 1;
            key.mip = std::min(key.mip, 1u);
        }
        const bool anisotropic = (key.minify == 3 || key.magnify == 3) && key.max_anisotropy > 1 &&
                                 options_.features.anisotropy;
        const auto anisotropy = anisotropic
            ? std::min(static_cast<float>(key.max_anisotropy), limits_.maxSamplerAnisotropy) : 1.0f;
        key.magnify = std::min(key.magnify, 2u);
        key.minify = std::min(key.minify, 2u);
        if (image.description.kind != ImageKind::volume) {
            key.address_w = 3;
        }
        const bool bordered = key.address_u == border || key.address_v == border || key.address_w == border;
        key.border_color = bordered ? image_border_color(key.border_color, image.format.swizzle) : 0;
        if (!options_.features.custom_border_color && !standard_border(key.border_color)) {
            const auto wanted = std::exchange(key.border_color, nearest_border(key.border_color));
            report(text("The device lacks custom border colors: {} instead of {}", hex(key.border_color), hex(wanted)));
        }
        const bool mapped = bordered && options_.features.border_swizzle;
        const auto swizzle = mapped ? image.format.swizzle : vk::ComponentMapping{};
        const bool srgb = mapped && key.srgb && image.format.srgb != vk::Format::eUndefined;
        const auto bias = std::isfinite(key.lod_bias)
            ? std::clamp(key.lod_bias, -limits_.maxSamplerLodBias, limits_.maxSamplerLodBias) : 0.0f;
        const auto base = std::min(key.max_mip_level, image.description.levels - 1);

        SamplerKey words;
        for (const auto word : {key.address_u, key.address_v, key.address_w, key.border_color, key.magnify, key.minify,
                                key.mip, base}) {
            words.add(word);
        }
        for (const auto channel : {swizzle.r, swizzle.g, swizzle.b, swizzle.a}) {
            words.add(channel);
        }
        words.add(srgb ? 1u : 0u);
        words.add(bias);
        words.add(anisotropy);
        // Vulkan wants this format named beside a custom color.
        const auto named = !standard_border(key.border_color) && image.format.format == vk::Format::eB4G4R4A4UnormPack16
            ? image.format.format : vk::Format::eUndefined;
        words.add(named);
        if (const auto found = samplers_.find(words); found != samplers_.end()) {
            return *found->second;
        }

        const auto address = [&](std::uint32_t value) {
            using A = vk::SamplerAddressMode;
            switch (value) {
            case 1: return A::eRepeat;
            case 2: return A::eMirroredRepeat;
            case 3: return A::eClampToEdge;
            case 4: return A::eClampToBorder;
            case 5:
                if (options_.features.mirror_once) {
                    return A::eMirrorClampToEdge;
                }
                [[fallthrough]];
            default: throw Refusal(text("Unsupported D3DTEXTUREADDRESS {}", value));
            }
        };
        const vk::SamplerBorderColorComponentMappingCreateInfoEXT border_mapping{.components = swizzle, .srgb = srgb};
        const vk::SamplerCustomBorderColorCreateInfoEXT custom{
            .pNext = mapped ? &border_mapping : nullptr,
            .customBorderColor = vk::ClearColorValue{.float32 = color_components(key.border_color)}, .format = named,
        };
        vk::SamplerCreateInfo info{
            .pNext = mapped ? &border_mapping : nullptr,
            .magFilter = static_cast<vk::Filter>(key.magnify - 1),
            .minFilter = static_cast<vk::Filter>(key.minify - 1),
            .mipmapMode = key.mip == 2 ? vk::SamplerMipmapMode::eLinear : vk::SamplerMipmapMode::eNearest,
            .addressModeU = address(key.address_u), .addressModeV = address(key.address_v),
            .addressModeW = address(key.address_w), .mipLodBias = bias, .anisotropyEnable = anisotropy > 1,
            .maxAnisotropy = anisotropy, .minLod = static_cast<float>(base),
            // A quarter level keeps the minification filter selectable while only the base level is read.
            .maxLod = key.mip ? vk::LodClampNone : static_cast<float>(base) + 0.25f,
            .borderColor = vk::BorderColor::eFloatTransparentBlack,
        };
        if (key.border_color == 0xff000000) {
            info.borderColor = vk::BorderColor::eFloatOpaqueBlack;
        } else if (key.border_color == 0xffffffff) {
            info.borderColor = vk::BorderColor::eFloatOpaqueWhite;
        } else if (key.border_color) {
            if (custom_borders_ >= options_.features.custom_borders) {
                report(text("More than {} samplers with a border color of their own", options_.features.custom_borders));
                const auto nearest = nearest_border(key.border_color);
                info.borderColor = !nearest ? vk::BorderColor::eFloatTransparentBlack
                                            : nearest == 0xff000000 ? vk::BorderColor::eFloatOpaqueBlack
                                                                    : vk::BorderColor::eFloatOpaqueWhite;
            } else {
                ++custom_borders_;
                info.borderColor = vk::BorderColor::eFloatCustomEXT;
                info.pNext = &custom;
            }
        }
        return *samplers_.emplace(words, device_.createSampler(info)).first->second;
    }

    [[nodiscard]] vk::FormatFeatureFlags physical_features(vk::Format format) {
        const auto [entry, added] = format_features_.try_emplace(format);
        if (added) {
            entry->second = physical_.getFormatProperties(format).optimalTilingFeatures;
        }
        return entry->second;
    }

    // ---- Descriptors

    struct ConstantBlock {
        vk::Buffer buffer;
        std::uint32_t offset{};
        std::uint32_t size{};
        std::vector<std::byte> contents; // Upload memory is slow to read back.
    };

    void upload_constants(ConstantBlock& block, std::span<const std::byte> bytes) {
        const auto size = std::max<std::uint32_t>(static_cast<std::uint32_t>(bytes.size()), 16);
        if (size > limits_.maxUniformBufferRange) {
            throw Refusal(text("{} constant bytes exceed the uniform buffer limit", size));
        }
        if (block.size == size && block.contents.size() == bytes.size() &&
            (bytes.empty() || !std::memcmp(block.contents.data(), bytes.data(), bytes.size()))) {
            return;
        }
        const auto upload = reserve(size, std::max<vk::DeviceSize>(limits_.minUniformBufferOffsetAlignment, 16));
        if (!bytes.empty()) {
            std::memcpy(upload.data, bytes.data(), bytes.size());
            block.contents.resize(bytes.size());
            std::memcpy(block.contents.data(), bytes.data(), bytes.size());
        } else {
            block.contents.clear();
        }
        block.buffer = upload.buffer;
        block.offset = static_cast<std::uint32_t>(upload.offset);
        block.size = size;
    }

    [[nodiscard]] vk::DescriptorSet descriptor_set(
        std::uint32_t mask, const std::array<vk::DescriptorImageInfo, pixel_samplers>& images) {
        SetKey key;
        for (const auto& block : constants_) {
            key.add(handle_bits(block.buffer));
            key.add(block.size);
        }
        key.add(mask);
        for (auto left = mask; left; left &= left - 1) {
            const auto& image = images[static_cast<std::size_t>(std::countr_zero(left))];
            key.add(handle_bits(image.imageView));
            key.add(handle_bits(image.sampler));
        }
        if (last_set_ && key == last_set_key_) {
            return last_set_;
        }
        last_set_key_ = key;
        if (const auto found = sets_.find(key); found != sets_.end()) {
            return last_set_ = found->second;
        }
        last_set_ = nullptr;
        auto& frame = *current_;
        const auto pool_index = frame.sets / sets_per_pool;
        if (pool_index == frame.set_pools.size()) {
            constexpr std::array sizes{
                vk::DescriptorPoolSize{vk::DescriptorType::eUniformBufferDynamic, sets_per_pool * 2},
                vk::DescriptorPoolSize{vk::DescriptorType::eCombinedImageSampler, sets_per_pool * pixel_samplers},
            };
            frame.set_pools.push_back(device_.createDescriptorPool({
                .maxSets = sets_per_pool, .poolSizeCount = static_cast<std::uint32_t>(sizes.size()),
                .pPoolSizes = sizes.data(),
            }));
        }
        const vk::DescriptorSetAllocateInfo allocation{
            .descriptorPool = *frame.set_pools[pool_index], .descriptorSetCount = 1, .pSetLayouts = &*set_layout_,
        };
        // The pool owns the set, so it is not wrapped in an owning handle.
        vk::DescriptorSet set;
        const auto status = device_.getDispatcher()->vkAllocateDescriptorSets(
            static_cast<VkDevice>(*device_), reinterpret_cast<const VkDescriptorSetAllocateInfo*>(&allocation),
            reinterpret_cast<VkDescriptorSet*>(&set));
        if (status != VK_SUCCESS) {
            throw Refusal("No Vulkan descriptor set is available", out_of_video_memory);
        }
        ++frame.sets;
        std::array<vk::DescriptorBufferInfo, 2> buffers{};
        std::array<vk::WriteDescriptorSet, texture_binding + pixel_samplers> writes{};
        std::uint32_t count = 0;
        for (std::uint32_t i = 0; i < buffers.size(); ++i) {
            buffers[i] = vk::DescriptorBufferInfo{.buffer = constants_[i].buffer, .offset = 0, .range = constants_[i].size};
            writes[count++] = {.dstSet = set, .dstBinding = i, .descriptorCount = 1,
                               .descriptorType = vk::DescriptorType::eUniformBufferDynamic, .pBufferInfo = &buffers[i]};
        }
        for (std::uint32_t i = 0; i < pixel_samplers; ++i) {
            if (mask & 1u << i) {
                writes[count++] = {.dstSet = set, .dstBinding = texture_binding + i, .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                                   .pImageInfo = &images[i]};
            }
        }
        device_.updateDescriptorSets(vk::ArrayProxy<const vk::WriteDescriptorSet>(count, writes.data()), {});
        sets_.emplace(key, set);
        return last_set_ = set;
    }

    // ---- Buffers

    [[nodiscard]] std::shared_ptr<DeviceBuffer> create_static_buffer(std::span<const std::byte> bytes) {
        using BufferUsage = vk::BufferUsageFlagBits;
        auto result = std::make_shared<DeviceBuffer>();
        result->buffer = device_.createBuffer({
            .size = bytes.size(),
            .usage = BufferUsage::eTransferDst | BufferUsage::eVertexBuffer | BufferUsage::eIndexBuffer,
        });
        result->memory = memory_.allocate(result->buffer.getMemoryRequirements(), false);
        result->buffer.bindMemory(result->memory.memory(), result->memory.offset());
        const auto upload = reserve(bytes.size());
        std::memcpy(upload.data, bytes.data(), bytes.size());
        current_->prologue.copyBuffer(upload.buffer, *result->buffer,
                                      vk::BufferCopy{.srcOffset = upload.offset, .size = bytes.size()});
        recorded_ = buffers_copied_ = true;
        return result;
    }

    // Streams a buffer while it keeps changing, and gives it device memory once one revision is used repeatedly.
    [[nodiscard]] std::optional<BufferRange> cached_buffer(std::uint64_t identity, std::uint64_t revision,
                                                           std::uint32_t offset, std::span<const std::byte> bytes,
                                                           std::size_t used) {
        if (!identity || bytes.empty()) {
            return std::nullopt;
        }
        auto& near = near_buffers_[identity % near_buffers_.size()];
        if (near.first != identity) {
            near = {identity, &buffers_[identity]}; // (The map never moves its values.)
        }
        auto& entry = *near.second;
        if (entry.revision != revision) {
            if (entry.buffer) {
                retire(std::move(entry.buffer));
            }
            entry = {};
            entry.revision = revision;
        }
        const auto covered = [&] {
            return entry.buffer && offset >= entry.base &&
                   offset - entry.base + bytes.size() <= entry.size;
        };
        if (!covered()) {
            ++entry.sightings;
            entry.streamed += used;
            if (!entry.buffer && (entry.sightings < 2 || (entry.streamed < bytes.size() && entry.sightings < 8))) {
                return std::nullopt;
            }
            auto buffer = create_static_buffer(bytes);
            if (entry.buffer) {
                retire(std::move(entry.buffer));
            }
            entry.buffer = std::move(buffer);
            entry.base = offset;
            entry.size = bytes.size();
            ++statistics_.cached_buffers;
        }
        return BufferRange{*entry.buffer->buffer, offset - entry.base};
    }

    // ---- Pipelines

    [[nodiscard]] const ShaderModule& shader(const ProgramRef& program) {
        if (const auto found = shaders_.find(program.get()); found != shaders_.end()) {
            return found->second;
        }
        ShaderModule entry{.program = program, .module = shader_module(device_, program->spirv)};
        entry.outputs = program->stage == ProgramStage::pixel ? fragment_outputs(program->spirv) : 0;
        return shaders_.emplace(program.get(), std::move(entry)).first->second;
    }

    struct PipelineParts {
        vk::ShaderModule vertex;
        vk::ShaderModule fragment;
        vk::PrimitiveTopology topology{vk::PrimitiveTopology::eTriangleList};
        vk::PolygonMode fill{vk::PolygonMode::eFill};
        std::span<const vk::VertexInputBindingDescription> bindings;
        std::span<const vk::VertexInputAttributeDescription> attributes;
        std::array<vk::PipelineColorBlendAttachmentState, render_targets> blends{};
        std::array<vk::Format, render_targets> colors{};
        std::uint32_t color_count{};
        vk::Format depth{};
        vk::Format stencil{};
    };

    [[nodiscard]] vk::raii::Pipeline create_pipeline(const PipelineParts& parts) const {
        const std::array stages{
            vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eVertex, .module = parts.vertex,
                                              .pName = "main"},
            vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eFragment, .module = parts.fragment,
                                              .pName = "main"},
        };
        const vk::PipelineVertexInputStateCreateInfo inputs{
            .vertexBindingDescriptionCount = static_cast<std::uint32_t>(parts.bindings.size()),
            .pVertexBindingDescriptions = parts.bindings.data(),
            .vertexAttributeDescriptionCount = static_cast<std::uint32_t>(parts.attributes.size()),
            .pVertexAttributeDescriptions = parts.attributes.data(),
        };
        const vk::PipelineInputAssemblyStateCreateInfo assembly{.topology = parts.topology};
        const vk::PipelineViewportStateCreateInfo viewport{.viewportCount = 1, .scissorCount = 1};
        const vk::PipelineRasterizationStateCreateInfo raster{.polygonMode = parts.fill, .lineWidth = 1};
        const vk::PipelineMultisampleStateCreateInfo samples{.rasterizationSamples = vk::SampleCountFlagBits::e1};
        const vk::PipelineDepthStencilStateCreateInfo depth_stencil{.maxDepthBounds = 1};
        const vk::PipelineColorBlendStateCreateInfo blend{.attachmentCount = parts.color_count,
                                                          .pAttachments = parts.blends.data()};
        using D = vk::DynamicState;
        constexpr std::array dynamic_states{
            D::eViewport, D::eScissor, D::ePrimitiveTopology, D::eCullMode, D::eFrontFace, D::eDepthTestEnable,
            D::eDepthWriteEnable, D::eDepthCompareOp, D::eStencilTestEnable, D::eStencilOp, D::eStencilCompareMask,
            D::eStencilWriteMask, D::eStencilReference, D::eDepthBiasEnable, D::eDepthBias, D::eBlendConstants,
            D::eVertexInputBindingStride, // The last: without vertex streams there is none to set.
        };
        const vk::PipelineDynamicStateCreateInfo dynamic{
            .dynamicStateCount = static_cast<std::uint32_t>(dynamic_states.size() - (parts.bindings.empty() ? 1 : 0)),
            .pDynamicStates = dynamic_states.data(),
        };
        const vk::PipelineRenderingCreateInfo rendering{
            .colorAttachmentCount = parts.color_count, .pColorAttachmentFormats = parts.colors.data(),
            .depthAttachmentFormat = parts.depth, .stencilAttachmentFormat = parts.stencil,
        };
        return device_.createGraphicsPipeline(pipeline_cache_.cache, vk::GraphicsPipelineCreateInfo{
            .pNext = &rendering, .stageCount = static_cast<std::uint32_t>(stages.size()), .pStages = stages.data(),
            .pVertexInputState = &inputs, .pInputAssemblyState = &assembly, .pViewportState = &viewport,
            .pRasterizationState = &raster, .pMultisampleState = &samples, .pDepthStencilState = &depth_stencil,
            .pColorBlendState = &blend, .pDynamicState = &dynamic, .layout = *pipeline_layout_,
        });
    }

    [[nodiscard]] VertexLayout vertex_layout(const DrawCall& call) const {
        VertexLayout result;
        result.stream_binding.fill(-1);
        const auto mask = call.vertex_program->attribute_mask;
        std::uint32_t supplied = 0;
        std::array<VertexElement, 16> converted{};
        std::uint32_t converted_count = 0;
        for (const auto& element : call.elements) {
            if (element.location >= 16 || element.stream >= vertex_streams || element.type >= vertex_types.size()) {
                throw Refusal(text("Invalid vertex element: stream {}, D3DDECLTYPE {}, location {}",
                                          element.stream, element.type, element.location));
            }
            const auto bit = 1u << element.location;
            if (!(mask & bit)) {
                continue;
            }
            if (supplied & bit) {
                throw Refusal(text("Two vertex elements use location {}", element.location));
            }
            supplied |= bit;
            const auto& type = vertex_types[element.type];
            const auto& stream = call.streams[element.stream];
            // (A stride set when it is bound may not be less than what it holds.)
            const bool fits = !stream.stride || element.offset + type.bytes <= stream.stride;
            const bool aligned = (element.offset | stream.stride | stream.offset) % type.alignment == 0 &&
                                 stream.stride % options_.features.stride_alignment == 0;
            if (!native_vertex_[element.type] || !aligned || !fits) {
                converted[converted_count++] = element;
                continue;
            }
            auto& binding = result.stream_binding[element.stream];
            if (binding < 0) {
                binding = static_cast<std::int32_t>(result.binding_count);
                result.bindings[result.binding_count++] = vk::VertexInputBindingDescription{.binding = static_cast<std::uint32_t>(binding),
                                                           .stride = stream.stride};
            }
            result.attributes[result.attribute_count++] = {
                .location = element.location, .binding = static_cast<std::uint32_t>(binding), .format = type.format,
                .offset = element.offset,
            };
        }
        result.first_converted = result.binding_count;
        result.converted = converted;
        result.converted_count = converted_count;
        for (std::uint32_t i = 0; i < converted_count; ++i) {
            const auto binding = result.binding_count++;
            result.bindings[binding] = vk::VertexInputBindingDescription{.binding = binding, .stride = 16};
            result.attributes[result.attribute_count++] = {.location = converted[i].location, .binding = binding,
                                                           .format = vk::Format::eR32G32B32A32Sfloat};
        }
        for (std::uint32_t missing = mask & 0xffff & ~supplied; missing; missing &= missing - 1) {
            const auto location = static_cast<std::uint32_t>(std::countr_zero(missing));
            if (!result.defaults) {
                result.defaults = true;
                result.bindings[result.binding_count] = vk::VertexInputBindingDescription{.binding = result.binding_count, .stride = 0};
                ++result.binding_count;
            }
            result.attributes[result.attribute_count++] = {
                .location = location, .binding = result.binding_count - 1, .format = vk::Format::eR32G32B32A32Sfloat,
                .offset = location == *attribute_location(10, 0) ? 16u : 0u,
            };
        }
        if (result.binding_count > limits_.maxVertexInputBindings) {
            throw Refusal("The vertex declaration needs too many Vulkan bindings");
        }
        return result;
    }

    struct SavedPipeline {
        PipelineKey key;
        PipelineParts parts;
        std::array<vk::VertexInputBindingDescription, 32> bindings{};
        std::array<vk::VertexInputAttributeDescription, 16> attributes{};
    };
    void for_this_card(PipelineKey& key);
    [[nodiscard]] bool can_make(const PipelineParts& parts);
    [[nodiscard]] bool from_key(const PipelineKey& key, const std::function<ProgramRef(std::uint64_t)>& find,
                                SavedPipeline& result);
    // A pipeline that may still be in the making (work), and then what it is made from.
    struct PipelineSlot {
        vk::raii::Pipeline pipeline{nullptr};
        std::unique_ptr<SavedPipeline> from;
        std::shared_ptr<qilin::gfx::MakeAhead::Work> work;
    };
    // Before a pass is recorded: its commands bind them.
    void finish_pipelines() {
        try {
            for (auto* const slot : pass_slots_) {
                if (slot->work) {
                    const qilin::load_cost::Timed timed(qilin::load_cost::Part::pipeline);
                    ahead_->need(*slot->work);
                    slot->work.reset();
                    slot->from.reset();
                }
            }
            pass_slots_.clear();
        } catch (...) { // Without it none of the pass can be drawn.
            pass_slots_.clear();
            pass_commands_.clear();
            pass_barriers_.clear();
            pass_ = {};
            pass_active_ = false;
            bound_pipeline_ = nullptr;
            bound_set_ = nullptr;
            bound_bindings_ = 0;
            throw;
        }
    }
    void take_prepared() {
        const std::lock_guard lock(prepared_mutex_);
        for (auto& [key, pipeline] : prepared_) {
            if (const auto [entry, added] = pipelines_.try_emplace(key); added) {
                entry->second.pipeline = std::move(pipeline);
            }
        }
        prepared_.clear();
    }
    [[nodiscard]] PipelineSlot* pipeline(const DrawCall& call, const PassTargets& targets, const VertexLayout& layout,
                                        const Topology& shape);
    // What a draw's programs, elements, blending and formats come to. It holds while the pipelines do, for good.
    struct Recipe {
        VertexLayout layout;
        PipelineSlot* pipeline{};
    };
    [[nodiscard]] const Recipe& recipe(const DrawCall& call, const PassTargets& targets, const Topology& shape);
    [[nodiscard]] const Geometry& geometry(const DrawCall& call, const VertexLayout& layout, bool fan);
    void set_dynamic_state(const DynamicState& state);
    void draw_copy(const ImageRef& source, const ImageView& source_view, const Rect& from, const ImageRef& destination,
                   const ImageView& destination_view, const Rect& to, CopyFilter filter);

    std::shared_ptr<void> owner_;
    const vk::raii::PhysicalDevice& physical_;
    const vk::raii::Device& device_;
    VulkanRendererOptions options_;
    vk::PhysicalDeviceLimits limits_;
    MemoryPool memory_;
    vk::raii::Queue queue_;
    PipelineCache pipeline_cache_;
    vk::raii::Semaphore timeline_{nullptr};
    vk::raii::DescriptorSetLayout set_layout_{nullptr};
    vk::raii::PipelineLayout pipeline_layout_{nullptr};
    std::array<bool, vertex_types.size()> native_vertex_{};
    std::map<vk::Format, vk::FormatFeatureFlags> format_features_;
    std::unordered_map<SamplerKey, vk::raii::Sampler, WordKeyHash> samplers_;
    std::unordered_map<const Program*, ShaderModule> shaders_;
    std::unordered_map<PipelineKey, PipelineSlot, WordKeyHash> pipelines_;
    std::vector<PipelineSlot*> pass_slots_; // Of the pass's pipelines, those not made yet.
    std::map<vk::Format, vk::raii::Pipeline> copy_pipelines_;
    std::unordered_map<std::uint64_t, CachedBuffer> buffers_;
    std::array<std::pair<std::uint64_t, CachedBuffer*>, 1024> near_buffers_{}; // Some of them, by their identity.
    std::shared_ptr<DeviceBuffer> defaults_;
    std::array<ImageRef, 3> black_;
    std::vector<std::uint32_t> free_slots_; // Outlives the frames, whose retired segments return their slots.
    std::shared_ptr<HostBuffer> readback_;
    std::vector<std::shared_ptr<HostBuffer>> free_chunks_;
    std::size_t idle_chunks_{}; // The fewest of them lately: so many were not needed.
    std::array<Frame, frames_in_flight> frames_;
    std::size_t frame_index_{};
    Frame* current_{};
    std::uint64_t serial_{};
    std::uint64_t completed_{};
    bool recorded_{};
    std::atomic<bool> lost_{}; // Asked on any thread.
    std::mutex let_go_mutex_;
    ImageRef let_go_;

    // State of the main command buffer of the current frame.
    std::vector<vk::ImageMemoryBarrier2> barriers_;
    PassTargets pass_;
    bool pass_active_{};
    PassTargets drawn_targets_; // The last draw's, if their extent is not zero.
    vk::Extent2D drawn_extent_;
    PassCommands pass_commands_;
    PassClears pass_clears_;
    std::optional<std::uint32_t> pass_stencil_; // All of the stencil, as the pass began.
    std::vector<vk::ImageMemoryBarrier2> pass_barriers_;
    bool keep_depth_{};      // Dropping it was wrong once.
    bool transient_depth_{}; // Depth images are made to stay in the card's tiles.
    bool lazy_memory_{};     // The device has some for them.
    bool guess_depth_{};  // drops_depth is worth it here
    bool depth_read_{};      // And one was read or written outside a pass: not again.
    bool buffers_copied_{};  // In this frame's prologue.
    const PipelineSlot* bound_pipeline_{}; // None: a copy's, or not known.
    vk::DescriptorSet bound_set_;
    std::uint32_t bound_bindings_{};
    std::array<vk::Buffer, 32> bound_buffers_{};
    std::array<vk::DeviceSize, 32> bound_buffer_offsets_{};
    std::array<vk::DeviceSize, 32> bound_strides_{};
    struct BoundIndices {
        vk::Buffer buffer;
        vk::DeviceSize offset{};
        vk::IndexType type{};
        bool operator==(const BoundIndices&) const = default;
    };
    BoundIndices bound_indices_;
    // The last draw's, as the next often needs the same.
    SetKey last_set_key_;
    vk::DescriptorSet last_set_;
    PipelineKey last_pipeline_key_;
    PipelineSlot* last_pipeline_{};
    std::unordered_map<RecipeKey, Recipe, WordKeyHash> recipes_;
    RecipeKey last_recipe_key_;
    const Recipe* last_recipe_{};
    Geometry geometry_; // The last draw's, kept for its memory alone.
    struct LastSampler {
        SamplerState state;
        vk::Format format{};
        vk::ComponentMapping swizzle;
        ImageKind kind{};
        std::uint32_t levels{};
        vk::Sampler sampler;
    };
    std::array<LastSampler, pixel_samplers> last_samplers_{};
    std::uint32_t custom_borders_{}; // Of samplers_.
    std::array<std::uint32_t, 2> bound_offsets_{};
    std::optional<DynamicState> dynamic_;
    std::unordered_map<SetKey, vk::DescriptorSet, WordKeyHash> sets_;
    std::array<ConstantBlock, 2> constants_{};

    std::vector<vk::raii::QueryPool> query_pools_;
    std::shared_ptr<Segment> segment_;
    std::unordered_map<std::uint64_t, Occlusion> occlusions_;
    std::vector<std::uint64_t> running_;
    std::uint64_t last_occlusion_{};

    std::set<std::string> reported_;
    VulkanRendererStatistics statistics_;
    double clock_ms_{}; // One tick of the card's clock.
    std::uint64_t clock_mask_{};

    std::vector<PipelineKey> announced_; // Of the last session.
    std::mutex prepared_mutex_;
    std::vector<std::pair<PipelineKey, vk::raii::Pipeline>> prepared_; // By the thread.
    std::atomic<bool> stop_preparing_{}, preparing_{};
    std::thread preparer_;
    std::unique_ptr<qilin::gfx::MakeAhead> ahead_ = std::make_unique<qilin::gfx::MakeAhead>();
};

VulkanImage::~VulkanImage() { core_->let_go(std::move(resource_)); }

Core::PipelineSlot* Core::pipeline(const DrawCall& call, const PassTargets& targets, const VertexLayout& layout,
                            const Topology& shape) {
    constexpr std::array fills{vk::PolygonMode::ePoint, vk::PolygonMode::eLine, vk::PolygonMode::eFill};
    if (!call.output.fill || call.output.fill > fills.size()) {
        throw Refusal(text("Unsupported D3DFILLMODE {}", call.output.fill));
    }
    PipelineParts parts;
    parts.topology = shape.family;
    parts.fill = shape.family == vk::PrimitiveTopology::eTriangleList ? fills[call.output.fill - 1]
                                                                     : vk::PolygonMode::eFill;
    if (parts.fill != vk::PolygonMode::eFill && !options_.features.fill_modes) {
        throw Refusal("The device lacks point and wireframe fill modes");
    }
    if (shape.family == vk::PrimitiveTopology::ePointList && !options_.features.default_point_size) {
        report("Point lists need a vertex program that writes PointSize on this device");
    }
    const auto& vertex = shader(call.vertex_program);
    const auto& fragment = shader(call.pixel_program);
    parts.vertex = *vertex.module;
    parts.fragment = *fragment.module;
    parts.bindings = std::span(layout.bindings).first(layout.binding_count);
    parts.attributes = std::span(layout.attributes).first(layout.attribute_count);
    parts.color_count = targets.color_count();
    for (std::uint32_t i = 0; i < parts.color_count; ++i) {
        if (!targets.color[i].image) {
            continue;
        }
        const auto& format = targets.color[i].image->format;
        parts.colors[i] = format.format;
        if (fragment.outputs & 1u << i) {
            parts.blends[i] = blend_state(call.output, format.alpha);
            if (parts.blends[i].blendEnable && !(physical_features(format.format) & Feature::eColorAttachmentBlend)) {
                throw Refusal(text("{} cannot be blended",
                                          format_name(targets.color[i].image->description.format)));
            }
        }
    }
    if (!options_.features.independent_blend) {
        for (std::uint32_t i = 1; i < parts.color_count; ++i) {
            if (parts.blends[i] != parts.blends[0]) {
                throw Refusal("The device lacks independent blending for these render targets");
            }
        }
    }
    if (targets.depth.image) {
        parts.depth = targets.depth.image->format.format;
        parts.stencil = targets.depth.image->format.stencil ? parts.depth : vk::Format::eUndefined;
    }

    PipelineKey key;
    key.add(program_identity(call.vertex_program));
    key.add(program_identity(call.pixel_program));
    key.add(static_cast<std::uint32_t>(parts.topology) | static_cast<std::uint32_t>(parts.fill) << 8 |
            parts.color_count << 16 | layout.attribute_count << 24 |
            (parts.stencil != vk::Format::eUndefined ? 0x80000000u : 0u));
    key.add(parts.depth);
    for (std::uint32_t i = 0; i < parts.color_count; ++i) {
        const auto& blend = parts.blends[i];
        key.add(parts.colors[i]);
        key.add(static_cast<std::uint32_t>(blend.srcColorBlendFactor) |
                static_cast<std::uint32_t>(blend.dstColorBlendFactor) << 5 |
                static_cast<std::uint32_t>(blend.srcAlphaBlendFactor) << 10 |
                static_cast<std::uint32_t>(blend.dstAlphaBlendFactor) << 15 | blend.blendEnable << 20);
        key.add(static_cast<std::uint32_t>(blend.colorBlendOp) | static_cast<std::uint32_t>(blend.alphaBlendOp) << 4 |
                static_cast<std::uint32_t>(blend.colorWriteMask) << 8);
    }
    for (const auto& attribute : parts.attributes) {
        key.add(attribute.location | attribute.binding << 8 | attribute.offset << 16);
        key.add(attribute.format);
    }
    key.add(layout.binding_count); // Their strides are set when they are bound.
    if (last_pipeline_ && key == last_pipeline_key_) {
        return last_pipeline_;
    }
    last_pipeline_key_ = key;
    if (const auto found = pipelines_.find(key); found != pipelines_.end()) {
        return last_pipeline_ = &found->second;
    }
    last_pipeline_ = nullptr;
    if (preparer_.joinable()) {
        take_prepared();
        if (const auto found = pipelines_.find(key); found != pipelines_.end()) {
            return &found->second;
        }
    }
    ++statistics_.pipelines;
    auto& slot = pipelines_[key]; // (The map never moves its values.)
    slot.from = std::make_unique<SavedPipeline>();
    auto& from = *slot.from;
    from.parts = parts;
    std::ranges::copy(parts.bindings, from.bindings.begin());
    std::ranges::copy(parts.attributes, from.attributes.begin());
    from.parts.bindings = std::span(from.bindings).first(parts.bindings.size());
    from.parts.attributes = std::span(from.attributes).first(parts.attributes.size());
    slot.work = ahead_->ask([this, &slot] { slot.pipeline = create_pipeline(slot.from->parts); });
    return &slot;
}

// The key has all that vertex_layout and pipeline look at, as it is; the two are asked once for each.
const Core::Recipe& Core::recipe(const DrawCall& call, const PassTargets& targets, const Topology& shape) {
    const auto& output = call.output;
    RecipeKey key;
    key.add(program_identity(call.vertex_program));
    key.add(program_identity(call.pixel_program));
    std::uint32_t colors = 0;
    for (std::uint32_t i = 0; i < render_targets; ++i) {
        colors |= targets.color[i].image ? 1u << i : 0u;
    }
    key.add(static_cast<std::uint32_t>(shape.family) | (output.blend ? 0x100u : 0u) |
            (output.separate_alpha_blend ? 0x200u : 0u) | (targets.depth.image ? 0x400u : 0u) | colors << 12 |
            static_cast<std::uint32_t>(std::min<std::size_t>(call.elements.size(), 255)) << 16);
    key.add(output.fill);
    key.add(output.color_write);
    if (output.blend) {
        for (const auto word : {output.source_blend, output.destination_blend, output.blend_op, output.source_blend_alpha,
                                output.destination_blend_alpha, output.blend_op_alpha}) {
            key.add(word);
        }
    }
    targets.each([&](const Attachment& target) { key.add(target.image->description.format); });
    const bool keyed = call.elements.size() <= 16; // More have two at one location, which is refused.
    if (keyed) {
        for (const auto& element : call.elements) {
            key.add(static_cast<std::uint32_t>(element.stream | element.type << 8 | element.location << 16));
            key.add(static_cast<std::uint32_t>(element.offset));
        }
        for (auto streams = streams_of(call.elements); streams; streams &= streams - 1) {
            const auto& stream = call.streams[static_cast<std::size_t>(std::countr_zero(streams))];
            key.add(stream.stride);
            key.add(stream.offset & 15u); // Its alignment.
        }
        if (last_recipe_ && key == last_recipe_key_) {
            return *last_recipe_;
        }
        if (const auto found = recipes_.find(key); found != recipes_.end()) {
            last_recipe_key_ = key;
            return *(last_recipe_ = &found->second);
        }
    }
    last_recipe_ = nullptr;
    if (recipes_.size() >= recipe_limit) {
        recipes_.clear();
    }
    Recipe made{.layout = vertex_layout(call)};
    made.pipeline = pipeline(call, targets, made.layout, shape);
    const auto& kept = recipes_.insert_or_assign(key, std::move(made)).first->second;
    if (keyed) {
        last_recipe_key_ = key;
        last_recipe_ = &kept;
    }
    return kept;
}

// Of two depth formats a card may have either (depth_format): a key made with the other one is one of this card's too.
void Core::for_this_card(PipelineKey& key) {
    using F = vk::Format;
    constexpr std::uint32_t depth = 5;
    if (key.count <= depth) {
        return;
    }
    const auto usable = [&](F format) {
        return static_cast<bool>(physical_features(format) & Feature::eDepthStencilAttachment);
    };
    const auto packed = usable(F::eD24UnormS8Uint) ? F::eD24UnormS8Uint : F::eD32SfloatS8Uint;
    const auto format = static_cast<F>(key.words[depth]);
    if (format == F::eD24UnormS8Uint || format == F::eD32SfloatS8Uint) {
        key.words[depth] = static_cast<std::uint32_t>(packed);
    } else if (format == F::eX8D24UnormPack32 && !usable(format)) {
        key.words[depth] = static_cast<std::uint32_t>(F::eD32Sfloat);
    }
}

// A saved pipeline may come from a card with more features than this one.
bool Core::can_make(const PipelineParts& parts) {
    if (parts.fill != vk::PolygonMode::eFill && !options_.features.fill_modes) {
        return false;
    }
    if (parts.depth != vk::Format::eUndefined &&
        !(physical_features(parts.depth) & Feature::eDepthStencilAttachment)) {
        return false;
    }
    for (std::uint32_t i = 0; i < parts.color_count; ++i) {
        const auto needed = Feature::eColorAttachment |
            (parts.blends[i].blendEnable ? Feature::eColorAttachmentBlend : vk::FormatFeatureFlags{});
        if ((parts.colors[i] != vk::Format::eUndefined && (physical_features(parts.colors[i]) & needed) != needed) ||
            (i && !options_.features.independent_blend && parts.blends[i] != parts.blends[0])) {
            return false;
        }
    }
    return parts.bindings.size() <= limits_.maxVertexInputBindings &&
           std::ranges::all_of(parts.attributes, [&](const auto& attribute) {
               return static_cast<bool>(physical_.getFormatProperties(attribute.format).bufferFeatures &
                                        Feature::eVertexBuffer);
           });
}

// The reverse of the key that pipeline() makes. False for a program that is gone, or what this card can't draw.
bool Core::from_key(const PipelineKey& key, const std::function<ProgramRef(std::uint64_t)>& find, SavedPipeline& result) {
    const auto& words = key.words;
    std::uint32_t at = 0;
    const auto program = [&](ProgramStage stage) -> const ShaderModule* {
        const auto found = find(words[at] | std::uint64_t{words[at + 1]} << 32);
        at += 2;
        return found && found->stage == stage ? &shader(found) : nullptr;
    };
    if (key.count < 6) {
        return false;
    }
    const auto* const vertex = program(ProgramStage::vertex);
    const auto* const fragment = program(ProgramStage::pixel);
    if (!vertex || !fragment) {
        return false;
    }
    auto& parts = result.parts;
    parts.vertex = *vertex->module;
    parts.fragment = *fragment->module;
    const auto shape = words[at++];
    parts.topology = static_cast<vk::PrimitiveTopology>(shape & 0xff);
    parts.fill = static_cast<vk::PolygonMode>(shape >> 8 & 0xff);
    parts.color_count = shape >> 16 & 0xff;
    const auto attributes = shape >> 24 & 0x7f;
    const auto fixed = 6 + parts.color_count * 3 + attributes * 2;
    if (parts.color_count > render_targets || attributes > result.attributes.size() || key.count != fixed + 1 ||
        words[fixed] > result.bindings.size()) {
        return false;
    }
    parts.depth = static_cast<vk::Format>(words[at++]);
    parts.stencil = shape >> 31 ? parts.depth : vk::Format::eUndefined;
    for (std::uint32_t i = 0; i < parts.color_count; ++i) {
        parts.colors[i] = static_cast<vk::Format>(words[at++]);
        const auto factors = words[at++];
        const auto operations = words[at++];
        const auto factor = [&](std::uint32_t shift) { return static_cast<vk::BlendFactor>(factors >> shift & 0x1f); };
        parts.blends[i] = {
            .blendEnable = factors >> 20 & 1, .srcColorBlendFactor = factor(0), .dstColorBlendFactor = factor(5),
            .colorBlendOp = static_cast<vk::BlendOp>(operations & 0xf), .srcAlphaBlendFactor = factor(10),
            .dstAlphaBlendFactor = factor(15), .alphaBlendOp = static_cast<vk::BlendOp>(operations >> 4 & 0xf),
            .colorWriteMask = static_cast<vk::ColorComponentFlags>(operations >> 8 & 0xf),
        };
    }
    for (std::uint32_t i = 0; i < attributes; ++i) {
        const auto place = words[at++];
        result.attributes[i] = {.location = place & 0xff, .binding = place >> 8 & 0xff,
                                .format = static_cast<vk::Format>(words[at++]), .offset = place >> 16};
    }
    const auto bindings = words[at];
    for (std::uint32_t i = 0; i < bindings; ++i) {
        result.bindings[i] = vk::VertexInputBindingDescription{.binding = i};
    }
    parts.bindings = std::span(result.bindings).first(bindings);
    parts.attributes = std::span(result.attributes).first(attributes);
    return can_make(parts);
}

const Core::Geometry& Core::geometry(const DrawCall& call, const VertexLayout& layout, bool fan) {
    auto& result = geometry_;
    result.indices = nullptr;
    result.index_offset = 0;
    result.first = 0;
    result.vertex_offset = 0;
    const bool indexed = !call.indices.empty();
    const std::uint32_t index_size = call.indices_32 ? 4 : 2;
    const auto index_bytes = std::uint64_t{call.vertex_count} * index_size;
    const auto index_start = std::uint64_t{call.first} * index_size;
    if (indexed && index_start + index_bytes > call.indices.size()) {
        throw Refusal(text("Indices {} to {} exceed a buffer of {} bytes", call.first,
                                  std::uint64_t{call.first} + call.vertex_count, call.indices.size()));
    }
    const auto index_at = [&](std::size_t position) -> std::uint32_t {
        const auto* from = call.indices.data() + index_start + position * index_size;
        return call.indices_32 ? load<std::uint32_t>(from) : load<std::uint16_t>(from);
    };

    std::array<BufferRange, vertex_streams> cached; // Without a buffer: not cached.
    std::uint32_t streams = 0;
    bool streaming = layout.converted_count != 0 || !indexed;
    for (std::size_t i = 0; i < vertex_streams; ++i) {
        if (layout.stream_binding[i] < 0) {
            continue;
        }
        streams |= 1u << i;
        const auto& stream = call.streams[i];
        if (stream.bytes.empty()) {
            throw Refusal(text("Vertex stream {} is not set", i));
        }
        cached[i] = cached_buffer(stream.identity, stream.revision, stream.offset, stream.bytes,
                                  static_cast<std::size_t>(call.vertex_count) * stream.stride).value_or(BufferRange{});
        streaming = streaming || !cached[i].buffer;
    }

    // The first vertex that the draw reads, and how many follow. Unknown if every stream is cached.
    std::int64_t start = call.first;
    std::uint64_t vertices = call.vertex_count;
    if (indexed && streaming) {
        std::uint32_t low = std::numeric_limits<std::uint32_t>::max();
        std::uint32_t high = 0;
        for (std::size_t i = 0; i < call.vertex_count; ++i) {
            const auto index = index_at(i);
            low = std::min(low, index);
            high = std::max(high, index);
        }
        start = std::int64_t{call.base_vertex} + low;
        vertices = std::uint64_t{high} - low + 1;
        if (low > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())) {
            throw Refusal(text("Vertex index {} is too large", low));
        }
        result.vertex_offset = -static_cast<std::int32_t>(low);
    } else if (indexed) {
        start = 0;
        result.vertex_offset = call.base_vertex;
    }
    if (start < 0) {
        throw Refusal(text("The draw reads vertex {}", start));
    }
    const auto first_vertex = static_cast<std::uint64_t>(start);

    const auto bind = [&](std::uint32_t binding, vk::Buffer buffer, vk::DeviceSize offset) {
        result.buffers[binding] = buffer;
        result.offsets[binding] = offset;
        result.strides[binding] = layout.bindings[binding].stride;
    };
    constexpr std::uint64_t maximum_stream = 64u << 20;
    for (; streams; streams &= streams - 1) {
        const auto i = static_cast<std::size_t>(std::countr_zero(streams));
        const auto& stream = call.streams[i];
        const auto binding = static_cast<std::uint32_t>(layout.stream_binding[i]);
        const auto offset = first_vertex * stream.stride;
        // A cached stream that a draw overruns is streamed too, so that the excess reads as zero.
        const auto size = stream.stride ? vertices * stream.stride : 256;
        if (cached[i].buffer && (!streaming || offset + size <= stream.bytes.size() || !stream.stride)) {
            bind(binding, cached[i].buffer, cached[i].offset + offset);
            continue;
        }
        if (size > maximum_stream) {
            throw Refusal(text("The draw streams {} bytes from stream {}", size, i));
        }
        const auto upload = reserve(size);
        const auto available = offset < stream.bytes.size()
            ? std::min<std::uint64_t>(size, stream.bytes.size() - offset) : 0;
        std::memcpy(upload.data, stream.bytes.data() + (available ? offset : 0), static_cast<std::size_t>(available));
        std::memset(upload.data + available, 0, static_cast<std::size_t>(size - available));
        bind(binding, upload.buffer, upload.offset);
    }
    for (std::uint32_t i = 0; i < layout.converted_count; ++i) {
        const auto& element = layout.converted[i];
        const auto& stream = call.streams[element.stream];
        if (vertices * 16 > maximum_stream) {
            throw Refusal(text("The draw converts {} vertices", vertices));
        }
        const auto upload = reserve(vertices * 16);
        for (std::uint64_t vertex = 0; vertex < vertices; ++vertex) {
            const auto at = (first_vertex + vertex) * stream.stride + element.offset;
            std::array<float, 4> value{};
            if (at + vertex_types[element.type].bytes <= stream.bytes.size()) {
                value = decode_vertex(element.type, stream.bytes.data() + at);
            }
            store(upload.data + vertex * 16, value);
        }
        bind(layout.first_converted + i, upload.buffer, upload.offset);
    }
    if (layout.defaults) {
        bind(layout.binding_count - 1, *defaults_->buffer, 0);
    }
    result.bindings = layout.binding_count;
    result.count = call.vertex_count;

    if (fan) {
        // Triangle i is (i + 1, i + 2, 0), which keeps the winding and the vertex used for flat shading.
        const auto triangles = call.vertex_count - 2;
        result.count = triangles * 3;
        result.index_type = vk::IndexType::eUint32;
        const auto upload = reserve(std::uint64_t{result.count} * 4);
        const auto vertex = [&](std::uint32_t position) { return indexed ? index_at(position) : position; };
        const auto hub = vertex(0);
        for (std::uint32_t i = 0; i < triangles; ++i) {
            store(upload.data + std::size_t{i} * 12,
                  std::array<std::uint32_t, 3>{vertex(i + 1), vertex(i + 2), hub});
        }
        result.indices = upload.buffer;
        result.index_offset = upload.offset;
    } else if (indexed) {
        result.index_type = call.indices_32 ? vk::IndexType::eUint32 : vk::IndexType::eUint16;
        if (const auto range = cached_buffer(call.index_identity, call.index_revision, 0, call.indices,
                                             static_cast<std::size_t>(index_bytes))) {
            result.indices = range->buffer;
            result.index_offset = range->offset;
            result.first = call.first;
        } else {
            const auto upload = reserve(index_bytes);
            std::memcpy(upload.data, call.indices.data() + index_start, static_cast<std::size_t>(index_bytes));
            result.indices = upload.buffer;
            result.index_offset = upload.offset;
        }
    }
    return result;
}

void Core::set_dynamic_state(const DynamicState& state) {
    if (dynamic_ == state) {
        return;
    }
    using Face = vk::StencilFaceFlagBits;
    auto& pass = pass_commands_;
    const auto* const old = dynamic_ ? &*dynamic_ : nullptr;
    const auto differs = [&](auto member) { return !old || old->*member != state.*member; };
    using S = DynamicState;
    if (differs(&S::viewport)) {
        pass.add([value = state.viewport](const Commands& to) { to.setViewport(0, value); });
    }
    if (differs(&S::scissor)) {
        pass.add([value = state.scissor](const Commands& to) { to.setScissor(0, value); });
    }
    if (differs(&S::topology)) {
        pass.add([value = state.topology](const Commands& to) { to.setPrimitiveTopology(value); });
    }
    if (differs(&S::cull)) {
        pass.add([value = state.cull](const Commands& to) { to.setCullMode(value); });
    }
    if (!old) {
        pass.add([](const Commands& to) { to.setFrontFace(vk::FrontFace::eClockwise); });
    }
    if (differs(&S::depth_test)) {
        pass.add([value = state.depth_test](const Commands& to) { to.setDepthTestEnable(value); });
    }
    if (differs(&S::depth_write)) {
        pass.add([value = state.depth_write](const Commands& to) { to.setDepthWriteEnable(value); });
    }
    if (differs(&S::depth_compare)) {
        pass.add([value = state.depth_compare](const Commands& to) { to.setDepthCompareOp(value); });
    }
    if (differs(&S::stencil_test)) {
        pass.add([value = state.stencil_test](const Commands& to) { to.setStencilTestEnable(value); });
    }
    if (differs(&S::front) || differs(&S::back)) {
        pass.add([both = std::array{state.front, state.back}](const Commands& to) {
            for (std::size_t i = 0; i < both.size(); ++i) {
                const auto face = i ? Face::eBack : Face::eFront;
                const auto& ops = both[i];
                to.setStencilOp(face, ops.failOp, ops.passOp, ops.depthFailOp, ops.compareOp);
                to.setStencilCompareMask(face, ops.compareMask);
                to.setStencilWriteMask(face, ops.writeMask);
                to.setStencilReference(face, ops.reference);
            }
        });
    }
    if (differs(&S::bias) || differs(&S::slope)) {
        pass.add([bias = state.bias, slope = state.slope](const Commands& to) {
            to.setDepthBiasEnable(bias != 0 || slope != 0);
            to.setDepthBias(bias, 0, slope);
        });
    }
    if (differs(&S::blend)) {
        pass.add([value = state.blend](const Commands& to) { to.setBlendConstants(value.data()); });
    }
    dynamic_ = state;
}

void Core::draw(const DrawCall& call) {
    const auto shape = topology(call.primitive);
    const auto& targets = draw_targets(call.targets);
    const auto check_program = [](const ProgramRef& program, ProgramStage stage, std::span<const std::byte> constants,
                                  const char* name) {
        if (!program || program->stage != stage) {
            throw Refusal(text("The {} program is missing or has the wrong stage", name));
        }
        if (constants.size() != program->constant_bytes) {
            throw Refusal(text("The {} program takes {} constant bytes, not {}", name, program->constant_bytes,
                                      constants.size()));
        }
    };
    check_program(call.vertex_program, ProgramStage::vertex, call.vertex_constants, "vertex");
    check_program(call.pixel_program, ProgramStage::pixel, call.pixel_constants, "pixel");
    if (call.vertex_program->clip_distances && !options_.features.clip_distances) {
        throw Refusal("The device lacks user clip planes");
    }
    if (!call.vertex_count || (shape.fan && call.vertex_count < 3) || !call.viewport.width || !call.viewport.height) {
        return;
    }

    // Clockwise triangles in the framebuffer are D3D9 front faces, because programs flip y into Vulkan clip space.
    const auto& output = call.output;
    const auto extent = drawn_extent_;
    DynamicState dynamic;
    if (call.viewport.width > limits_.maxViewportDimensions[0] ||
        call.viewport.height > limits_.maxViewportDimensions[1] || call.viewport.x > 32768 || call.viewport.y > 32768) {
        throw Refusal("The viewport exceeds the device limits");
    }
    dynamic.viewport = vk::Viewport{
        .x = static_cast<float>(call.viewport.x), .y = static_cast<float>(call.viewport.y),
        .width = static_cast<float>(call.viewport.width), .height = static_cast<float>(call.viewport.height),
        .minDepth = std::clamp(call.viewport.min_z, 0.0f, 1.0f),
        .maxDepth = std::clamp(call.viewport.max_z, 0.0f, 1.0f),
    };
    Rect bounds{static_cast<std::int32_t>(call.viewport.x), static_cast<std::int32_t>(call.viewport.y),
                static_cast<std::int32_t>(call.viewport.x + call.viewport.width),
                static_cast<std::int32_t>(call.viewport.y + call.viewport.height)};
    if (call.placement && call.scissor) {
        const auto& place = *call.placement;
        dynamic.viewport.x = place.x;
        dynamic.viewport.y = place.y;
        dynamic.viewport.width = place.width;
        dynamic.viewport.height = place.height;
        bounds = *call.scissor;
    } else if (call.scissor) {
        bounds = {std::max(bounds.left, call.scissor->left), std::max(bounds.top, call.scissor->top),
                  std::min(bounds.right, call.scissor->right), std::min(bounds.bottom, call.scissor->bottom)};
    }
    dynamic.scissor = clipped(bounds, extent);
    if (!dynamic.scissor.extent.width || !dynamic.scissor.extent.height) {
        return;
    }
    dynamic.topology = shape.topology;
    switch (output.cull) {
    case 1: break;
    case 2: dynamic.cull = vk::CullModeFlagBits::eFront; break;
    case 3: dynamic.cull = vk::CullModeFlagBits::eBack; break;
    default: throw Refusal(text("Unsupported D3DCULL {}", output.cull));
    }
    dynamic.blend = color_components(output.blend_factor);
    if (targets.depth.image) {
        const auto& format = targets.depth.image->format;
        dynamic.depth_test = output.depth_test;
        dynamic.depth_write = output.depth_test && output.depth_write;
        dynamic.depth_compare = output.depth_test ? compare_op(output.depth_compare) : vk::CompareOp::eAlways;
        if (output.stencil && format.stencil) {
            const auto face = [&](const StencilFace& from) {
                return vk::StencilOpState{
                    .failOp = stencil_op(from.fail), .passOp = stencil_op(from.pass),
                    .depthFailOp = stencil_op(from.depth_fail), .compareOp = compare_op(from.compare),
                    .compareMask = output.stencil_read_mask & format.stencil_mask,
                    .writeMask = output.stencil_write_mask & format.stencil_mask,
                    .reference = output.stencil_reference & format.stencil_mask,
                };
            };
            dynamic.stencil_test = true;
            dynamic.front = face(output.front);
            dynamic.back = output.two_sided_stencil ? face(output.back) : dynamic.front;
        }
        if (!std::isfinite(output.depth_bias) || !std::isfinite(output.slope_scale_depth_bias)) {
            throw Refusal("The depth bias is not finite");
        }
        // D3D9 adds the bias directly. Vulkan scales it by the smallest resolvable depth difference.
        dynamic.bias = output.depth_bias * (format.format == vk::Format::eD16Unorm ? 65536.0f : 16777216.0f);
        dynamic.slope = output.slope_scale_depth_bias;
    }

    const auto& [layout, state] = recipe(call, targets, shape);
    std::array<ImageResource*, pixel_samplers> textures{}; // Of those in the mask; the call keeps them alive.
    std::array<vk::DescriptorImageInfo, pixel_samplers> images;
    const auto mask = call.pixel_program->sampler_mask & 0xffff;
    for (auto left = mask; left; left &= left - 1) {
        const auto i = static_cast<std::size_t>(std::countr_zero(left));
        const auto kind = call.pixel_program->sampler_kinds[i];
        textures[i] = (call.textures[i] ? resource(call.textures[i]) : black_[static_cast<std::size_t>(kind)]).get();
        if (textures[i]->format.depth && !call.reads_depth) {
            throw Refusal(text("Sampler {} reads {}, which is a depth image", i,
                                      format_name(textures[i]->description.format)));
        }
        if (textures[i]->description.kind != kind) {
            throw Refusal(text("Sampler {} expects another kind of texture", i));
        }
        auto& last = last_samplers_[i];
        const auto& image = *textures[i];
        if (!last.sampler || last.format != image.format.format || last.kind != image.description.kind ||
            last.levels != image.description.levels || !(last.state == call.samplers[i]) ||
            last.swizzle != image.format.swizzle) {
            last = {.state = call.samplers[i], .format = image.format.format, .swizzle = image.format.swizzle,
                    .kind = image.description.kind, .levels = image.description.levels,
                    .sampler = sampler(call.samplers[i], image)};
        }
        images[i].sampler = last.sampler;
        images[i].imageLayout = Layout::eShaderReadOnlyOptimal;
    }

    const auto& shapes = geometry(call, layout, shape.fan);
    upload_constants(constants_[0], call.vertex_constants);
    upload_constants(constants_[1], call.pixel_constants);
    targets.each([&](const Attachment& target) { prepare(*target.image); });
    for (auto left = mask; left; left &= left - 1) {
        const auto i = static_cast<std::size_t>(std::countr_zero(left));
        prepare(*textures[i]);
        if (textures[i]->format.depth) {
            auto& depth = *textures[i];
            if (targets.uses(&depth)) {
                throw Refusal("A depth image is read and drawn to at once");
            }
            settle_depth(depth);
            images[i].imageView = depth_view(depth);
            if (!images[i].imageView) {
                throw Refusal("The card's programs can't read this depth image");
            }
            sample(depth);
            continue;
        }
        if (targets.uses(textures[i])) {
            textures[i] = snapshot(*textures[i]).get();
        }
        auto& image = *textures[i];
        sample(image);
        const bool srgb = call.samplers[i].srgb && image.format.srgb != vk::Format::eUndefined;
        if (srgb && !*image.sampled_srgb) {
            image.sampled_srgb = create_sampled_view(image, image.format.srgb);
        }
        images[i].imageView = srgb ? *image.sampled_srgb : *image.sampled;
    }
    const auto set = descriptor_set(mask, images);

    begin_pass(targets);
    auto& pass = pass_commands_;
    constexpr auto graphics = vk::PipelineBindPoint::eGraphics;
    if (dynamic.stencil_test) {
        targets.depth.image->stencil.reset();
    }
    if (bound_pipeline_ != state) {
        if (state->work) {
            pass_slots_.push_back(state);
        }
        pass.add([state](const Commands& to) { to.bindPipeline(graphics, *state->pipeline); });
        bound_pipeline_ = state;
    }
    const std::array offsets{constants_[0].offset, constants_[1].offset};
    if (bound_set_ != set || bound_offsets_ != offsets) {
        pass.add([layout_handle = *pipeline_layout_, set, offsets](const Commands& to) {
            to.bindDescriptorSets(graphics, layout_handle, 0, set, offsets);
        });
        bound_set_ = set;
        bound_offsets_ = offsets;
    }
    set_dynamic_state(dynamic);
    if (!shapes.bindings) {
        bound_bindings_ = 0; // A pipeline without vertex streams forgets their strides.
    }
    const bool same_buffers = bound_bindings_ >= shapes.bindings &&
        std::equal(shapes.buffers.begin(), shapes.buffers.begin() + shapes.bindings, bound_buffers_.begin()) &&
        std::equal(shapes.offsets.begin(), shapes.offsets.begin() + shapes.bindings, bound_buffer_offsets_.begin()) &&
        std::equal(shapes.strides.begin(), shapes.strides.begin() + shapes.bindings, bound_strides_.begin());
    if (!same_buffers) {
        bound_bindings_ = shapes.bindings;
        bound_buffers_ = shapes.buffers;
        bound_buffer_offsets_ = shapes.offsets;
        bound_strides_ = shapes.strides;
        // Few programs have more than four: no need to keep room for 32 with each draw.
        const auto bind = [&]<std::size_t Most>(std::integral_constant<std::size_t, Most>) {
            std::array<vk::Buffer, Most> buffers{};
            std::array<vk::DeviceSize, Most> starts{};
            std::array<vk::DeviceSize, Most> strides{};
            std::copy_n(shapes.buffers.begin(), shapes.bindings, buffers.begin());
            std::copy_n(shapes.offsets.begin(), shapes.bindings, starts.begin());
            std::copy_n(shapes.strides.begin(), shapes.bindings, strides.begin());
            pass.add([buffers, starts, strides, count = shapes.bindings](const Commands& to) {
                to.bindVertexBuffers2(0, vk::ArrayProxy<const vk::Buffer>(count, buffers.data()),
                                      vk::ArrayProxy<const vk::DeviceSize>(count, starts.data()), {},
                                      vk::ArrayProxy<const vk::DeviceSize>(count, strides.data()));
            });
        };
        if (shapes.bindings <= 4) {
            bind(std::integral_constant<std::size_t, 4>{});
        } else {
            bind(std::integral_constant<std::size_t, 32>{});
        }
    }
    open_segment();
    if (shapes.indices) {
        const BoundIndices indices{shapes.indices, shapes.index_offset, shapes.index_type};
        if (bound_indices_ != indices) {
            bound_indices_ = indices;
            pass.add([indices](const Commands& to) { to.bindIndexBuffer(indices.buffer, indices.offset, indices.type); });
        }
        pass.add([count = shapes.count, first = shapes.first, base = shapes.vertex_offset](const Commands& to) {
            to.drawIndexed(count, 1, first, base, 0);
        });
    } else {
        pass.add([count = shapes.count](const Commands& to) { to.draw(count, 1, 0, 0); });
    }
    targets.each([](const Attachment& target) { ++target.image->version; });
    ++statistics_.draws;
}

// Copies through a sampled view, whose swizzle supplies the channels that the source format lacks.
void Core::draw_copy(const ImageRef& source, const ImageView& source_view, const Rect& from,
                     const ImageRef& destination, const ImageView& destination_view, const Rect& to,
                     CopyFilter filter) {
    const auto format = destination->format.format;
    auto found = copy_pipelines_.find(format);
    if (found == copy_pipelines_.end()) {
        const auto vertex = shader_module(device_, copy_vertex_spirv);
        const auto fragment = shader_module(device_, copy_fragment_spirv);
        PipelineParts parts;
        parts.vertex = *vertex;
        parts.fragment = *fragment;
        parts.color_count = 1;
        parts.colors[0] = format;
        parts.blends[0] = blend_state({}, true);
        found = copy_pipelines_.emplace(format, create_pipeline(parts)).first;
    }
    const auto mode = filter == CopyFilter::linear ? 2u : 1u;
    std::array<vk::DescriptorImageInfo, pixel_samplers> images{};
    images[0] = {
        .sampler = sampler({.address_u = 3, .address_v = 3, .address_w = 3, .magnify = mode, .minify = mode}, *source),
        .imageView = single_view(*source, source_view.level, source_view.face, false),
        .imageLayout = Layout::eShaderReadOnlyOptimal,
    };
    PassTargets targets;
    targets.color[0] = {destination, destination_view.level, destination_view.face};
    upload_constants(constants_[0], {});
    upload_constants(constants_[1], {});
    const auto set = descriptor_set(1, images);
    prepare(*source);
    prepare(*destination);
    sample(*source);
    begin_pass(targets);

    const auto size = source->extent(source_view.level);
    const auto width = static_cast<float>(size.width);
    const auto height = static_cast<float>(size.height);
    const std::array<float, 4> area{static_cast<float>(from.left) / width, static_cast<float>(from.top) / height,
                                    static_cast<float>(from.right - from.left) / width,
                                    static_cast<float>(from.bottom - from.top) / height};
    DynamicState dynamic;
    dynamic.scissor = clipped(to, targets.extent());
    dynamic.viewport = vk::Viewport{.x = static_cast<float>(to.left), .y = static_cast<float>(to.top),
                        .width = static_cast<float>(to.right - to.left),
                        .height = static_cast<float>(to.bottom - to.top), .maxDepth = 1};
    dynamic.topology = vk::PrimitiveTopology::eTriangleList;
    bound_pipeline_ = nullptr;
    const std::array offsets{constants_[0].offset, constants_[1].offset};
    bound_set_ = set;
    bound_offsets_ = offsets;
    pass_commands_.add([state = vk::Pipeline(*found->second), layout_handle = *pipeline_layout_, set, offsets,
                        area](const Commands& on) {
        on.bindPipeline(vk::PipelineBindPoint::eGraphics, state);
        on.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, layout_handle, 0, set, offsets);
        on.pushConstants<std::array<float, 4>>(layout_handle, vk::ShaderStageFlagBits::eVertex, 0, area);
    });
    set_dynamic_state(dynamic);
    bound_bindings_ = 0; // A pipeline without vertex streams forgets their strides.
    pass_commands_.add([](const Commands& on) { on.draw(3, 1, 0, 0); });
    ++statistics_.work.copies;
    statistics_.work.copied += std::uint64_t{dynamic.scissor.extent.width} * dynamic.scissor.extent.height *
                               destination->format.host_bytes;
    ++destination->version;
}

class VulkanRenderer final : public Renderer {
public:
    explicit VulkanRenderer(std::shared_ptr<Core> core) : core_(std::move(core)) {}

    [[nodiscard]] bool supports_image(const ImageDesc& description) const override {
        return core_->image_problem(description).empty();
    }
    [[nodiscard]] std::shared_ptr<Image> create_image(const ImageDesc& description) override {
        std::shared_ptr<Image> result;
        static_cast<void>(core_->guarded("create_image", [&] { result = core_->create_image(description); }));
        return result;
    }
    std::uint32_t write_image(const ImageView& destination, const ImageRegion& region, std::span<const std::byte> bytes,
                              std::uint32_t row_pitch, std::uint32_t slice_pitch) override {
        const qilin::load_cost::Timed timed(qilin::load_cost::Part::image);
        return core_->guarded("write_image", [&] {
            core_->write_image(destination, region, bytes, row_pitch, slice_pitch);
        });
    }
    std::uint32_t read_image(const ImageView& source, std::span<std::byte> tight_bytes) override {
        return core_->guarded("read_image", [&] { core_->read_image(source, tight_bytes); });
    }
    std::uint32_t copy_image(const ImageView& source, const Rect& source_rect, const ImageView& destination,
                             const Rect& destination_rect, CopyFilter filter) override {
        return core_->guarded("copy_image", [&] {
            core_->copy_image(source, source_rect, destination, destination_rect, filter);
        });
    }
    std::uint32_t clear(const Targets& targets, std::span<const Rect> rects, std::uint32_t flags, std::uint32_t argb,
                        float z, std::uint32_t stencil) override {
        return core_->guarded("clear", [&] { core_->clear(targets, rects, flags, argb, z, stencil); });
    }
    std::uint32_t draw(const DrawCall& call) override {
        return core_->guarded("draw", [&] { core_->draw(call); });
    }
    void forget_buffer(std::uint64_t identity) noexcept override {
        const one_thread::Use use("forget_buffer");
        core_->forget_buffer(identity);
    }
    void flush() override {
        static_cast<void>(core_->guarded("flush", [&] { core_->flush(); }));
    }
    [[nodiscard]] std::vector<std::byte> save_pipelines() const override {
        const one_thread::Use use("save_pipelines");
        return core_->save_pipelines();
    }
    void prepare_pipelines(std::span<const std::byte> saved,
                           const std::function<ProgramRef(std::uint64_t)>& find) override {
        static_cast<void>(core_->guarded("prepare_pipelines", [&] { core_->prepare_pipelines(saved, find); }));
    }
    [[nodiscard]] std::uint64_t mark() override {
        const one_thread::Use use("mark");
        return core_->mark();
    }
    [[nodiscard]] bool reached(std::uint64_t mark) override {
        bool result = true; // A lost device leaves nothing to wait for.
        static_cast<void>(core_->guarded("reached", [&] { result = core_->reached(mark); }));
        return result;
    }
    [[nodiscard]] std::uint64_t begin_occlusion() override {
        std::uint64_t result = 0;
        static_cast<void>(core_->guarded("begin_occlusion", [&] { result = core_->begin_occlusion(); }));
        return result;
    }
    void end_occlusion(std::uint64_t query) override {
        static_cast<void>(core_->guarded("end_occlusion", [&] { core_->end_occlusion(query); }));
    }
    [[nodiscard]] std::optional<std::uint64_t> occlusion(std::uint64_t query) override {
        std::optional<std::uint64_t> result = 0;
        static_cast<void>(core_->guarded("occlusion", [&] { result = core_->occlusion(query); }));
        return result;
    }
    void forget_occlusion(std::uint64_t query) noexcept override {
        const one_thread::Use use("forget_occlusion");
        core_->forget_occlusion(query);
    }
    [[nodiscard]] VulkanRendererStatistics statistics() const {
        const one_thread::Use use("statistics");
        return core_->statistics();
    }
    [[nodiscard]] bool lost() const { return core_->lost(); }
    void lose() { core_->lose(); }
    void stop_preparing(std::chrono::milliseconds limit) {
        const one_thread::Use use("stop_preparing");
        core_->stop_preparing(limit);
    }
    void sample_depth(bool sampled) {
        const one_thread::Use use("sample_depth");
        core_->sample_depth(sampled);
    }
    std::uint32_t finish(const ImageView& color, const std::shared_ptr<Image>& depth, VulkanFinishedFrame& frame,
                         const std::array<ImageView, 2>& more, const std::shared_ptr<Image>& spent) {
        return core_->guarded("finish_vulkan_frame", [&] { core_->hand_over(color, depth, frame, more, spent); });
    }

private:
    std::shared_ptr<Core> core_;
};

bool has_extension(std::span<const vk::ExtensionProperties> advertised, std::string_view name) {
    return std::ranges::any_of(advertised, [&](const auto& extension) {
        return std::string_view(extension.extensionName.data()) == name;
    });
}

} // namespace

bool supports_vulkan_renderer(const vk::raii::PhysicalDevice& physical) {
    if (physical.getProperties().apiVersion < VK_API_VERSION_1_3) {
        return false;
    }
    const auto chain = physical.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan12Features,
                                             vk::PhysicalDeviceVulkan13Features>();
    const auto& newest = chain.get<vk::PhysicalDeviceVulkan13Features>();
    const auto color = physical.getFormatProperties(vk::Format::eB8G8R8A8Unorm).optimalTilingFeatures;
    constexpr auto needed = Feature::eColorAttachmentBlend | Feature::eSampledImageFilterLinear | Feature::eBlitSrc |
                            Feature::eBlitDst;
    return newest.dynamicRendering && newest.synchronization2 &&
           chain.get<vk::PhysicalDeviceVulkan12Features>().timelineSemaphore && (color & needed) == needed;
}

VulkanRendererDevice create_vulkan_renderer_device(const vk::raii::PhysicalDevice& physical, std::uint32_t queue_family,
                                                   std::span<const char* const> extensions) {
    return create_vulkan_renderer_device(physical, queue_family, VulkanDeviceAdditions{.extensions = extensions});
}

VulkanRendererDevice create_vulkan_renderer_device(const vk::raii::PhysicalDevice& physical, std::uint32_t queue_family,
                                                   const VulkanDeviceAdditions& additions) {
    if (!supports_vulkan_renderer(physical)) {
        throw std::runtime_error("The Vulkan device does not support the D3D9 renderer");
    }
    const auto advertised = physical.enumerateDeviceExtensionProperties();
    std::vector<const char*> enabled(additions.extensions.begin(), additions.extensions.end());
    const auto available = physical.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan12Features>();
    const auto& core = available.get<vk::PhysicalDeviceFeatures2>().features;

    vk::PhysicalDeviceVulkan13Features newest{
        .pNext = additions.next, .shaderTerminateInvocation = additions.terminate_invocation,
        .synchronization2 = VK_TRUE, .dynamicRendering = VK_TRUE,
    };
    vk::PhysicalDeviceVulkan12Features newer{
        .pNext = &newest,
        .samplerMirrorClampToEdge = available.get<vk::PhysicalDeviceVulkan12Features>().samplerMirrorClampToEdge,
        .timelineSemaphore = VK_TRUE,
    };
    vk::PhysicalDeviceFeatures2 features{.pNext = &newer};
    features.features.robustBufferAccess = core.robustBufferAccess;
    features.features.independentBlend = core.independentBlend;
    features.features.fillModeNonSolid = core.fillModeNonSolid;
    features.features.samplerAnisotropy = core.samplerAnisotropy;
    // QILIN_NO_BC=1: as on a device without them.
    const char* const no_blocks = std::getenv("QILIN_NO_BC");
    const bool blocks = !no_blocks || std::string_view(no_blocks) != "1";
    features.features.textureCompressionBC = blocks ? core.textureCompressionBC : VK_FALSE;
    // The feature stands for all of BC1 to BC7. A card that has only the three this game uses (the Raspberry Pi's) says so
    // format by format, and had its textures decoded, four to eight times as large.
    const bool first_three = blocks && std::ranges::all_of(
        std::array{vk::Format::eBc1RgbaUnormBlock, vk::Format::eBc1RgbaSrgbBlock, vk::Format::eBc2UnormBlock,
                   vk::Format::eBc2SrgbBlock, vk::Format::eBc3UnormBlock, vk::Format::eBc3SrgbBlock},
        [&](vk::Format format) {
            constexpr auto needed = Feature::eSampledImage | Feature::eSampledImageFilterLinear |
                                    Feature::eTransferSrc | Feature::eTransferDst;
            return (physical.getFormatProperties(format).optimalTilingFeatures & needed) == needed;
        });
    features.features.shaderClipDistance = core.shaderClipDistance;
    features.features.shaderStorageImageReadWithoutFormat = additions.storage_read_without_format;
    features.features.shaderStorageImageWriteWithoutFormat = additions.storage_write_without_format;
    features.features.shaderStorageImageExtendedFormats = additions.storage_extended_formats;
    features.features.largePoints = core.largePoints;
    features.features.occlusionQueryPrecise = core.occlusionQueryPrecise;
    VulkanRendererFeatures result{
        .anisotropy = core.samplerAnisotropy == VK_TRUE,
        .fill_modes = core.fillModeNonSolid == VK_TRUE,
        .independent_blend = core.independentBlend == VK_TRUE,
        .clip_distances = core.shaderClipDistance == VK_TRUE,
        .mirror_once = newer.samplerMirrorClampToEdge == VK_TRUE,
        .precise_occlusion = core.occlusionQueryPrecise == VK_TRUE,
        .block_textures = features.features.textureCompressionBC == VK_TRUE || first_three,
    };

    // QILIN_PLAIN_VULKAN=1: as on a device with none of the following.
    const char* const plain_vulkan = std::getenv("QILIN_PLAIN_VULKAN");
    const bool plain = plain_vulkan && std::string_view(plain_vulkan) == "1";
    result.optional_formats = !plain;
    // MoltenVK's least stride is Metal's. (The property that says so is a beta extension's.)
    if (plain || has_extension(advertised, "VK_KHR_portability_subset")) {
        result.stride_alignment = 4;
    }

    vk::PhysicalDeviceCustomBorderColorFeaturesEXT border{};
    vk::PhysicalDeviceBorderColorSwizzleFeaturesEXT border_swizzle{};
    if (!plain && has_extension(advertised, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME) &&
        has_extension(advertised, VK_EXT_BORDER_COLOR_SWIZZLE_EXTENSION_NAME)) {
        const auto chain = physical.getFeatures2<vk::PhysicalDeviceFeatures2,
                                                 vk::PhysicalDeviceCustomBorderColorFeaturesEXT,
                                                 vk::PhysicalDeviceBorderColorSwizzleFeaturesEXT>();
        border = chain.get<vk::PhysicalDeviceCustomBorderColorFeaturesEXT>();
        border_swizzle = chain.get<vk::PhysicalDeviceBorderColorSwizzleFeaturesEXT>();
        if (border.customBorderColors && border.customBorderColorWithoutFormat && border_swizzle.borderColorSwizzle) {
            enabled.push_back(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
            enabled.push_back(VK_EXT_BORDER_COLOR_SWIZZLE_EXTENSION_NAME);
            border.pNext = newest.pNext;
            border_swizzle.pNext = &border;
            newest.pNext = &border_swizzle;
            result.custom_border_color = result.border_swizzle = true;
            result.custom_borders =
                physical
                    .getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceCustomBorderColorPropertiesEXT>()
                    .get<vk::PhysicalDeviceCustomBorderColorPropertiesEXT>().maxCustomBorderColorSamplers;
        }
    }
    vk::PhysicalDeviceMaintenance5FeaturesKHR maintenance5{.maintenance5 = VK_TRUE};
    if (has_extension(advertised, VK_KHR_MAINTENANCE_5_EXTENSION_NAME) &&
        physical.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceMaintenance5FeaturesKHR>()
            .get<vk::PhysicalDeviceMaintenance5FeaturesKHR>().maintenance5) {
        enabled.push_back(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
        maintenance5.pNext = newest.pNext;
        newest.pNext = &maintenance5;
        result.default_point_size = true;
    }

    constexpr float priority = 1.0f;
    const vk::DeviceQueueCreateInfo queue{.queueFamilyIndex = queue_family, .queueCount = 1,
                                          .pQueuePriorities = &priority};
    return {physical.createDevice({
                .pNext = &features, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue,
                .enabledExtensionCount = static_cast<std::uint32_t>(enabled.size()),
                .ppEnabledExtensionNames = enabled.data(),
            }),
            result};
}

std::unique_ptr<Renderer> make_vulkan_renderer(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                                               std::uint32_t queue_family, VulkanRendererOptions options) {
    return std::make_unique<VulkanRenderer>(
        std::make_shared<Core>(nullptr, physical, device, queue_family, std::move(options)));
}

std::unique_ptr<Renderer> make_vulkan_renderer(std::shared_ptr<void> owner, const vk::raii::PhysicalDevice& physical,
                                               const vk::raii::Device& device, std::uint32_t queue_family,
                                               VulkanRendererOptions options) {
    return std::make_unique<VulkanRenderer>(
        std::make_shared<Core>(std::move(owner), physical, device, queue_family, std::move(options)));
}

std::uint32_t finish_vulkan_frame(Renderer& renderer, const ImageView& color, const std::shared_ptr<Image>& depth,
                                  VulkanFinishedFrame& frame, const std::array<ImageView, 2>& more,
                                  const std::shared_ptr<Image>& spent) {
    return dynamic_cast<VulkanRenderer&>(renderer).finish(color, depth, frame, more, spent);
}

void sample_vulkan_depth(Renderer& renderer, bool sampled) {
    dynamic_cast<VulkanRenderer&>(renderer).sample_depth(sampled);
}

// Asked after each of the game's calls, thousands a picture: no dynamic_cast, which took longer than many of them. (`renderer` is one of
// make_vulkan_renderer's: D3D9Device's own, the one that asks.)
bool vulkan_renderer_lost(const Renderer& renderer) { return static_cast<const VulkanRenderer&>(renderer).lost(); }
void lose_vulkan_renderer(Renderer& renderer) { dynamic_cast<VulkanRenderer&>(renderer).lose(); }
void stop_preparing_pipelines(Renderer& renderer, std::chrono::milliseconds limit) {
    dynamic_cast<VulkanRenderer&>(renderer).stop_preparing(limit);
}

VulkanRendererStatistics vulkan_renderer_statistics(const Renderer& renderer) {
    return dynamic_cast<const VulkanRenderer&>(renderer).statistics();
}

} // namespace pirates::d3d9
