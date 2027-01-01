#include "d3d9_caps.hpp"
#include "d3d9_state.hpp"

#include <d3d9.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>

namespace {

using namespace pirates::d3d9;
constexpr auto available = static_cast<std::uint32_t>(D3D_OK);
constexpr auto not_available = static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
constexpr auto invalid_call = static_cast<std::uint32_t>(D3DERR_INVALIDCALL);

void check(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void verify_caps() {
    std::array<std::byte, device_caps_size + 8> bytes;
    bytes.fill(std::byte{0xcc});
    write_device_caps(std::span{bytes}.first<device_caps_size>());
    check(std::ranges::all_of(std::span{bytes}.subspan(device_caps_size), [](auto b) { return b == std::byte{0xcc}; }),
          "Caps overran their structure");
    D3DCAPS9 caps;
    std::memcpy(&caps, bytes.data(), sizeof(caps));
    check(caps.DeviceType == D3DDEVTYPE_HAL && caps.DevCaps & D3DDEVCAPS_HWTRANSFORMANDLIGHT &&
              caps.VertexShaderVersion == 0xfffe0200 && caps.PixelShaderVersion == 0xffff0200 &&
              caps.MaxTextureWidth == 4096 && caps.MaxTextureHeight == 4096 && caps.MaxTextureBlendStages == 8 &&
              caps.MaxSimultaneousTextures == 8 && caps.MaxStreams == vertex_streams && caps.MaxActiveLights == 8 &&
              caps.ZCmpCaps == 0xff && caps.AlphaCmpCaps == 0xff && caps.SrcBlendCaps == 0x3fff &&
              caps.DestBlendCaps == 0x27ff && caps.StencilCaps == 0x1ff && caps.TextureAddressCaps == 0x3f &&
              (caps.FVFCaps & D3DFVFCAPS_TEXCOORDCOUNTMASK) == 8,
          "Device caps");
    check(!(caps.PrimitiveMiscCaps & D3DPMISCCAPS_INDEPENDENTWRITEMASKS) && caps.NumSimultaneousRTs == 1 &&
              !(caps.TextureCaps & (D3DPTEXTURECAPS_POW2 | D3DPTEXTURECAPS_SQUAREONLY)) &&
              !(caps.FVFCaps & D3DFVFCAPS_PSIZE) && caps.MaxPointSize == 1.0f && !caps.VertexTextureFilterCaps,
          "Caps promise more than the contract");
}

void verify_formats() {
    constexpr std::uint32_t colors[]{D3DFMT_A8R8G8B8, D3DFMT_X8R8G8B8, D3DFMT_R5G6B5, D3DFMT_X1R5G5B5, D3DFMT_A1R5G5B5,
                                     D3DFMT_A4R4G4B4, D3DFMT_X4R4G4B4, D3DFMT_A8, D3DFMT_L8, D3DFMT_A8L8, D3DFMT_V8U8,
                                     D3DFMT_DXT1, D3DFMT_DXT2, D3DFMT_DXT3, D3DFMT_DXT4, D3DFMT_DXT5, D3DFMT_R8G8B8,
                                     D3DFMT_R32F, D3DFMT_A16B16G16R16F};
    constexpr std::uint32_t depths[]{D3DFMT_D16, D3DFMT_D24S8, D3DFMT_D24X8, D3DFMT_D32};
    constexpr std::uint32_t targets[]{D3DFMT_A8R8G8B8, D3DFMT_X8R8G8B8, D3DFMT_R5G6B5, D3DFMT_X1R5G5B5,
                                      D3DFMT_A1R5G5B5, D3DFMT_R32F, D3DFMT_A16B16G16R16F};
    const auto listed = [](const auto& list, std::uint32_t format) { return std::ranges::contains(list, format); };
    const auto verify = [&](std::uint32_t format) {
        const auto name = " of format " + std::to_string(format);
        const auto ask = [&](std::uint32_t usage, std::uint32_t type, std::uint32_t adapter = D3DFMT_X8R8G8B8) {
            return check_format(adapter, usage, type, format);
        };
        const auto expect = [](bool yes) { return yes ? available : not_available; };
        const bool color = listed(colors, format);
        const bool depth = listed(depths, format);
        check(!(color || depth) || format_info(format), "Missing layout" + name);
        for (const auto type : {D3DRTYPE_SURFACE, D3DRTYPE_TEXTURE, D3DRTYPE_CUBETEXTURE}) {
            check(ask(0, type) == expect(color), "Plain use" + name);
            check(ask(D3DUSAGE_RENDERTARGET, type) == expect(listed(targets, format)), "Render target use" + name);
            check(ask(D3DUSAGE_DEPTHSTENCIL, type) == expect(depth && type == D3DRTYPE_SURFACE), "Depth use" + name);
            check(ask(0, type, D3DFMT_A8R8G8B8) == not_available, "Adapter format" + name);
        }
        const auto generated = color ? static_cast<std::uint32_t>(D3DOK_NOAUTOGEN) : not_available;
        check(ask(D3DUSAGE_AUTOGENMIPMAP, D3DRTYPE_TEXTURE) == generated, "Mip generation" + name);
        check(ask(D3DUSAGE_QUERY_LEGACYBUMPMAP, D3DRTYPE_TEXTURE) == expect(format == D3DFMT_V8U8), "Bump use" + name);
        check(ask(D3DUSAGE_QUERY_FILTER, D3DRTYPE_TEXTURE) == expect(color && format != D3DFMT_R32F),
              "Filter use" + name);
        check(ask(D3DUSAGE_QUERY_SRGBWRITE, D3DRTYPE_TEXTURE) == not_available, "sRGB write use" + name);
    };
    for (std::uint32_t format = 1; format < 200; ++format) {
        verify(format);
    }
    for (const char kind : {'1', '2', '3', '4', '5', '6'}) {
        verify(MAKEFOURCC('D', 'X', 'T', kind));
    }
    verify(MAKEFOURCC('Y', 'U', 'Y', '2'));

    struct Query {
        std::uint32_t usage;
        std::uint32_t type;
        std::uint32_t format;
    };
    // The system d3d9.dll answers each of these with D3DERR_INVALIDCALL.
    constexpr Query invalid[]{
        {0, 0, D3DFMT_A8R8G8B8}, {0, D3DRTYPE_VERTEXBUFFER, D3DFMT_A8R8G8B8}, {0, D3DRTYPE_INDEXBUFFER, D3DFMT_INDEX16},
        {0, 8, D3DFMT_A8R8G8B8}, {0, D3DRTYPE_TEXTURE, D3DFMT_UNKNOWN}, {3, D3DRTYPE_TEXTURE, D3DFMT_A8R8G8B8},
        {D3DUSAGE_RENDERTARGET, D3DRTYPE_VOLUMETEXTURE, D3DFMT_A8R8G8B8},
        {D3DUSAGE_DYNAMIC, D3DRTYPE_SURFACE, D3DFMT_A8R8G8B8},
        {D3DUSAGE_AUTOGENMIPMAP, D3DRTYPE_SURFACE, D3DFMT_A8R8G8B8},
        {D3DUSAGE_AUTOGENMIPMAP, D3DRTYPE_VOLUMETEXTURE, D3DFMT_A8R8G8B8},
        {D3DUSAGE_QUERY_FILTER, D3DRTYPE_SURFACE, D3DFMT_A8R8G8B8},
        {D3DUSAGE_DYNAMIC | D3DUSAGE_RENDERTARGET, D3DRTYPE_TEXTURE, D3DFMT_A8R8G8B8}};
    for (const auto& query : invalid) {
        check(check_format(D3DFMT_X8R8G8B8, query.usage, query.type, query.format) == invalid_call,
              "Invalid query accepted");
    }
    check(check_format(D3DFMT_X8R8G8B8, 0, D3DRTYPE_VOLUMETEXTURE, D3DFMT_A8R8G8B8) == available &&
              check_format(D3DFMT_X8R8G8B8, D3DUSAGE_DMAP, D3DRTYPE_TEXTURE, D3DFMT_A8R8G8B8) == not_available &&
              check_format(D3DFMT_X8R8G8B8, D3DUSAGE_QUERY_VERTEXTEXTURE, D3DRTYPE_TEXTURE, D3DFMT_R32F) ==
                  not_available,
          "Volume, displacement or vertex texture query");
}

} // namespace

int main() {
    try {
        verify_caps();
        verify_formats();
        std::puts("PASS: D3D9 device caps and format queries");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
