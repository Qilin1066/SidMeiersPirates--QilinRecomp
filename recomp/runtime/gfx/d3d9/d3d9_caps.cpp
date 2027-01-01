#include "d3d9_caps.hpp"
#include "d3d9_abi.hpp"
#include "d3d9_state.hpp"

#include <cstring>

namespace pirates::d3d9 {

static_assert(sizeof(D3DCAPS9) == device_caps_size);

void write_device_caps(std::span<std::byte, device_caps_size> destination) noexcept {
    D3DCAPS9 caps{};
    caps.DeviceType = D3DDEVTYPE_HAL;
    caps.AdapterOrdinal = D3DADAPTER_DEFAULT;
    caps.Caps2 = D3DCAPS2_FULLSCREENGAMMA | D3DCAPS2_DYNAMICTEXTURES;
    caps.Caps3 = D3DCAPS3_COPY_TO_VIDMEM | D3DCAPS3_COPY_TO_SYSTEMMEM;
    caps.PresentationIntervals = D3DPRESENT_INTERVAL_IMMEDIATE | D3DPRESENT_INTERVAL_ONE;
    caps.DevCaps = D3DDEVCAPS_EXECUTESYSTEMMEMORY | D3DDEVCAPS_EXECUTEVIDEOMEMORY | D3DDEVCAPS_TLVERTEXSYSTEMMEMORY |
                   D3DDEVCAPS_TLVERTEXVIDEOMEMORY | D3DDEVCAPS_TEXTUREVIDEOMEMORY | D3DDEVCAPS_DRAWPRIMTLVERTEX |
                   D3DDEVCAPS_CANRENDERAFTERFLIP | D3DDEVCAPS_DRAWPRIMITIVES2 | D3DDEVCAPS_DRAWPRIMITIVES2EX |
                   D3DDEVCAPS_HWTRANSFORMANDLIGHT | D3DDEVCAPS_HWRASTERIZATION;
    // OutputState has one color write mask, so INDEPENDENTWRITEMASKS is absent.
    caps.PrimitiveMiscCaps = D3DPMISCCAPS_MASKZ | D3DPMISCCAPS_CULLNONE | D3DPMISCCAPS_CULLCW | D3DPMISCCAPS_CULLCCW |
                             D3DPMISCCAPS_COLORWRITEENABLE | D3DPMISCCAPS_CLIPTLVERTS | D3DPMISCCAPS_TSSARGTEMP |
                             D3DPMISCCAPS_BLENDOP | D3DPMISCCAPS_PERSTAGECONSTANT | D3DPMISCCAPS_SEPARATEALPHABLEND |
                             D3DPMISCCAPS_FOGVERTEXCLAMPED;
    // Dithering, W buffers and multisampling have no counterpart in the renderer contract.
    caps.RasterCaps = D3DPRASTERCAPS_ZTEST | D3DPRASTERCAPS_FOGVERTEX | D3DPRASTERCAPS_FOGTABLE |
                      D3DPRASTERCAPS_MIPMAPLODBIAS | D3DPRASTERCAPS_FOGRANGE | D3DPRASTERCAPS_ANISOTROPY |
                      D3DPRASTERCAPS_WFOG | D3DPRASTERCAPS_ZFOG | D3DPRASTERCAPS_COLORPERSPECTIVE |
                      D3DPRASTERCAPS_SCISSORTEST | D3DPRASTERCAPS_SLOPESCALEDEPTHBIAS | D3DPRASTERCAPS_DEPTHBIAS;
    caps.ZCmpCaps = D3DPCMPCAPS_NEVER | D3DPCMPCAPS_LESS | D3DPCMPCAPS_EQUAL | D3DPCMPCAPS_LESSEQUAL |
                    D3DPCMPCAPS_GREATER | D3DPCMPCAPS_NOTEQUAL | D3DPCMPCAPS_GREATEREQUAL | D3DPCMPCAPS_ALWAYS;
    caps.AlphaCmpCaps = caps.ZCmpCaps;
    caps.DestBlendCaps = D3DPBLENDCAPS_ZERO | D3DPBLENDCAPS_ONE | D3DPBLENDCAPS_SRCCOLOR | D3DPBLENDCAPS_INVSRCCOLOR |
                         D3DPBLENDCAPS_SRCALPHA | D3DPBLENDCAPS_INVSRCALPHA | D3DPBLENDCAPS_DESTALPHA |
                         D3DPBLENDCAPS_INVDESTALPHA | D3DPBLENDCAPS_DESTCOLOR | D3DPBLENDCAPS_INVDESTCOLOR |
                         D3DPBLENDCAPS_SRCALPHASAT | D3DPBLENDCAPS_BLENDFACTOR;
    caps.SrcBlendCaps = caps.DestBlendCaps | D3DPBLENDCAPS_BOTHSRCALPHA | D3DPBLENDCAPS_BOTHINVSRCALPHA;
    caps.ShadeCaps = D3DPSHADECAPS_COLORGOURAUDRGB | D3DPSHADECAPS_SPECULARGOURAUDRGB |
                     D3DPSHADECAPS_ALPHAGOURAUDBLEND | D3DPSHADECAPS_FOGGOURAUD;
    caps.TextureCaps = D3DPTEXTURECAPS_PERSPECTIVE | D3DPTEXTURECAPS_ALPHA | D3DPTEXTURECAPS_TEXREPEATNOTSCALEDBYSIZE |
                       D3DPTEXTURECAPS_PROJECTED | D3DPTEXTURECAPS_CUBEMAP | D3DPTEXTURECAPS_VOLUMEMAP |
                       D3DPTEXTURECAPS_MIPMAP | D3DPTEXTURECAPS_MIPVOLUMEMAP | D3DPTEXTURECAPS_MIPCUBEMAP;
    caps.VolumeTextureFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MIPFPOINT |
                                   D3DPTFILTERCAPS_MIPFLINEAR | D3DPTFILTERCAPS_MAGFPOINT | D3DPTFILTERCAPS_MAGFLINEAR;
    caps.TextureFilterCaps = caps.VolumeTextureFilterCaps | D3DPTFILTERCAPS_MINFANISOTROPIC;
    caps.CubeTextureFilterCaps = caps.TextureFilterCaps;
    caps.TextureAddressCaps = D3DPTADDRESSCAPS_WRAP | D3DPTADDRESSCAPS_MIRROR | D3DPTADDRESSCAPS_CLAMP |
                              D3DPTADDRESSCAPS_BORDER | D3DPTADDRESSCAPS_INDEPENDENTUV | D3DPTADDRESSCAPS_MIRRORONCE;
    caps.VolumeTextureAddressCaps = caps.TextureAddressCaps;
    caps.LineCaps = D3DLINECAPS_TEXTURE | D3DLINECAPS_ZTEST | D3DLINECAPS_BLEND | D3DLINECAPS_ALPHACMP |
                    D3DLINECAPS_FOG;
    caps.MaxTextureWidth = 4096; // Every Vulkan 1.3 device has these extents.
    caps.MaxTextureHeight = 4096;
    caps.MaxVolumeExtent = 256;
    caps.MaxTextureRepeat = 8192;
    caps.MaxTextureAspectRatio = 4096;
    caps.MaxAnisotropy = 16;
    caps.MaxVertexW = 1e10f;
    caps.GuardBandLeft = -32768.0f;
    caps.GuardBandTop = -32768.0f;
    caps.GuardBandRight = 32768.0f;
    caps.GuardBandBottom = 32768.0f;
    caps.StencilCaps = D3DSTENCILCAPS_KEEP | D3DSTENCILCAPS_ZERO | D3DSTENCILCAPS_REPLACE | D3DSTENCILCAPS_INCRSAT |
                       D3DSTENCILCAPS_DECRSAT | D3DSTENCILCAPS_INVERT | D3DSTENCILCAPS_INCR | D3DSTENCILCAPS_DECR |
                       D3DSTENCILCAPS_TWOSIDED;
    caps.FVFCaps = D3DFVFCAPS_DONOTSTRIPELEMENTS | static_cast<std::uint32_t>(texture_stages);
    caps.TextureOpCaps = D3DTEXOPCAPS_DISABLE | D3DTEXOPCAPS_SELECTARG1 | D3DTEXOPCAPS_SELECTARG2 |
                         D3DTEXOPCAPS_MODULATE | D3DTEXOPCAPS_MODULATE2X | D3DTEXOPCAPS_MODULATE4X | D3DTEXOPCAPS_ADD |
                         D3DTEXOPCAPS_ADDSIGNED | D3DTEXOPCAPS_ADDSIGNED2X | D3DTEXOPCAPS_SUBTRACT |
                         D3DTEXOPCAPS_ADDSMOOTH | D3DTEXOPCAPS_BLENDDIFFUSEALPHA | D3DTEXOPCAPS_BLENDTEXTUREALPHA |
                         D3DTEXOPCAPS_BLENDFACTORALPHA | D3DTEXOPCAPS_BLENDTEXTUREALPHAPM |
                         D3DTEXOPCAPS_BLENDCURRENTALPHA | D3DTEXOPCAPS_MODULATEALPHA_ADDCOLOR |
                         D3DTEXOPCAPS_MODULATECOLOR_ADDALPHA | D3DTEXOPCAPS_MODULATEINVALPHA_ADDCOLOR |
                         D3DTEXOPCAPS_MODULATEINVCOLOR_ADDALPHA | D3DTEXOPCAPS_BUMPENVMAP | D3DTEXOPCAPS_DOTPRODUCT3 |
                         D3DTEXOPCAPS_MULTIPLYADD | D3DTEXOPCAPS_LERP;
    caps.MaxTextureBlendStages = static_cast<std::uint32_t>(texture_stages);
    caps.MaxSimultaneousTextures = static_cast<std::uint32_t>(texture_stages);
    // POSITION1 and NORMAL1 have no attribute location, so TWEENING is absent.
    caps.VertexProcessingCaps = D3DVTXPCAPS_TEXGEN | D3DVTXPCAPS_MATERIALSOURCE7 | D3DVTXPCAPS_DIRECTIONALLIGHTS |
                                D3DVTXPCAPS_POSITIONALLIGHTS | D3DVTXPCAPS_LOCALVIEWER | D3DVTXPCAPS_TEXGEN_SPHEREMAP;
    caps.MaxActiveLights = 8;
    caps.MaxUserClipPlanes = 6;
    caps.MaxVertexBlendMatrices = 4;
    caps.MaxVertexBlendMatrixIndex = 255;
    caps.MaxPointSize = 1.0f; // No point size or sprites: PSIZE has no attribute location.
    caps.MaxPrimitiveCount = 0x000fffff;
    caps.MaxVertexIndex = 0x00ffffff;
    caps.MaxStreams = static_cast<std::uint32_t>(vertex_streams);
    caps.MaxStreamStride = 508;
    caps.VertexShaderVersion = D3DVS_VERSION(2, 0);
    caps.MaxVertexShaderConst = 256;
    caps.PixelShaderVersion = D3DPS_VERSION(2, 0);
    caps.PixelShader1xMaxValue = 8.0f;
    caps.DevCaps2 = D3DDEVCAPS2_STREAMOFFSET | D3DDEVCAPS2_CAN_STRETCHRECT_FROM_TEXTURES |
                    D3DDEVCAPS2_VERTEXELEMENTSCANSHARESTREAMOFFSET;
    caps.NumberOfAdaptersInGroup = 1;
    // UDEC3 and DEC3N have no Vulkan vertex format that every device supports.
    caps.DeclTypes = D3DDTCAPS_UBYTE4 | D3DDTCAPS_UBYTE4N | D3DDTCAPS_SHORT2N | D3DDTCAPS_SHORT4N |
                     D3DDTCAPS_USHORT2N | D3DDTCAPS_USHORT4N | D3DDTCAPS_FLOAT16_2 | D3DDTCAPS_FLOAT16_4;
    caps.NumSimultaneousRTs = 1;
    caps.StretchRectFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MAGFPOINT |
                                 D3DPTFILTERCAPS_MAGFLINEAR;
    caps.VS20Caps.NumTemps = D3DVS20_MIN_NUMTEMPS;
    caps.VS20Caps.StaticFlowControlDepth = D3DVS20_MIN_STATICFLOWCONTROLDEPTH;
    caps.PS20Caps.NumTemps = D3DPS20_MIN_NUMTEMPS;
    caps.PS20Caps.NumInstructionSlots = D3DPS20_MIN_NUMINSTRUCTIONSLOTS;
    caps.MaxVShaderInstructionsExecuted = 65535;
    caps.MaxPShaderInstructionsExecuted = D3DPS20_MIN_NUMINSTRUCTIONSLOTS;
    std::memcpy(destination.data(), &caps, sizeof(caps));
}

namespace {

struct FormatUse {
    bool color{};
    bool depth{};
    bool target{};
    bool blend{};
    bool filter{};
    bool srgb{};
    bool volume{};
    bool bump{};
};

FormatUse format_use(std::uint32_t format) noexcept {
    constexpr FormatUse plain{.color = true, .blend = true, .filter = true, .volume = true};
    constexpr auto target = [](FormatUse use) {
        use.target = true;
        return use;
    };
    constexpr auto srgb = [](FormatUse use) {
        use.srgb = true;
        return use;
    };
    switch (format) {
    case D3DFMT_A8R8G8B8:
    case D3DFMT_X8R8G8B8: return target(srgb(plain));
    case D3DFMT_R5G6B5:
    case D3DFMT_X1R5G5B5:
    case D3DFMT_A1R5G5B5:
    case D3DFMT_A16B16G16R16F: return target(plain);
    case D3DFMT_R8G8B8: return srgb(plain);
    case D3DFMT_A4R4G4B4:
    case D3DFMT_X4R4G4B4:
    case D3DFMT_A8:
    case D3DFMT_L8:
    case D3DFMT_A8L8: return plain;
    case D3DFMT_V8U8: return {.color = true, .blend = true, .filter = true, .volume = true, .bump = true};
    // Vulkan requires neither linear filtering nor blending of 32-bit floats.
    case D3DFMT_R32F: return {.color = true, .target = true, .volume = true};
    case D3DFMT_DXT1:
    case D3DFMT_DXT2:
    case D3DFMT_DXT3:
    case D3DFMT_DXT4:
    case D3DFMT_DXT5: return {.color = true, .blend = true, .filter = true, .srgb = true};
    case D3DFMT_D16:
    case D3DFMT_D24S8:
    case D3DFMT_D24X8:
    case D3DFMT_D32: return {.depth = true};
    default: return {};
    }
}

} // namespace

std::uint32_t check_format(std::uint32_t adapter_format, std::uint32_t usage, std::uint32_t resource_type,
                           std::uint32_t format) noexcept {
    constexpr auto invalid_call = static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
    constexpr auto not_available = static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
    constexpr std::uint32_t queries = D3DUSAGE_QUERY_FILTER | D3DUSAGE_QUERY_LEGACYBUMPMAP | D3DUSAGE_QUERY_SRGBREAD |
                                      D3DUSAGE_QUERY_SRGBWRITE | D3DUSAGE_QUERY_POSTPIXELSHADER_BLENDING |
                                      D3DUSAGE_QUERY_VERTEXTEXTURE | D3DUSAGE_QUERY_WRAPANDMIP;
    const bool target = (usage & D3DUSAGE_RENDERTARGET) != 0;
    const bool depth = (usage & D3DUSAGE_DEPTHSTENCIL) != 0;
    const bool generate = (usage & D3DUSAGE_AUTOGENMIPMAP) != 0;
    const bool dynamic = (usage & D3DUSAGE_DYNAMIC) != 0;
    const bool surface = resource_type == D3DRTYPE_SURFACE;
    const bool volume = resource_type == D3DRTYPE_VOLUME || resource_type == D3DRTYPE_VOLUMETEXTURE;
    if (!format || !(surface || volume || resource_type == D3DRTYPE_TEXTURE || resource_type == D3DRTYPE_CUBETEXTURE) ||
        (target && depth) || (dynamic && (target || depth)) || (surface && (dynamic || generate || usage & queries)) ||
        (volume && (target || depth || generate))) {
        return invalid_call;
    }
    if (adapter_format != D3DFMT_X8R8G8B8 && adapter_format != D3DFMT_R5G6B5 && adapter_format != D3DFMT_X1R5G5B5) {
        return not_available;
    }
    // Points, patches, displacement maps and the D3D9Ex usages are not offered.
    constexpr std::uint32_t known = D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL | D3DUSAGE_AUTOGENMIPMAP |
                                    D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY | D3DUSAGE_SOFTWAREPROCESSING | queries;
    const auto use = format_use(format);
    if (usage & ~known || (!use.color && !use.depth)) {
        return not_available;
    }
    if (use.depth) {
        return surface && depth ? static_cast<std::uint32_t>(D3D_OK) : not_available;
    }
    const auto asks = [&](std::uint32_t query) { return (usage & query) != 0; };
    // OutputState has no sRGB write flag and the contract has no vertex textures.
    if (depth || (target && !use.target) || (volume && !use.volume) || asks(D3DUSAGE_QUERY_SRGBWRITE) ||
        asks(D3DUSAGE_QUERY_VERTEXTEXTURE) || (asks(D3DUSAGE_QUERY_POSTPIXELSHADER_BLENDING) && !use.blend) ||
        (asks(D3DUSAGE_QUERY_FILTER) && !use.filter) || (asks(D3DUSAGE_QUERY_SRGBREAD) && !use.srgb) ||
        (asks(D3DUSAGE_QUERY_LEGACYBUMPMAP) && !use.bump)) {
        return not_available;
    }
    return static_cast<std::uint32_t>(generate ? D3DOK_NOAUTOGEN : D3D_OK);
}

} // namespace pirates::d3d9
