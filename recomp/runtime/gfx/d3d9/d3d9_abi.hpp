#pragma once

#include <array>
#include <cstdint>

// The Direct3D 9 values and structures the front end uses, under their documented names, so that no Windows header is
// needed. Do not include <d3d9.h> beside this file: its macros have the same names.
namespace pirates::d3d9 {

inline constexpr std::uint32_t D3DADAPTER_DEFAULT = 0;

inline constexpr std::uint32_t D3DBACKBUFFER_TYPE_MONO = 0;

inline constexpr std::uint32_t D3DCAPS2_DYNAMICTEXTURES = 0x20000000;
inline constexpr std::uint32_t D3DCAPS2_FULLSCREENGAMMA = 0x20000;

inline constexpr std::uint32_t D3DCAPS3_COPY_TO_SYSTEMMEM = 0x200;
inline constexpr std::uint32_t D3DCAPS3_COPY_TO_VIDMEM = 0x100;

inline constexpr std::uint32_t D3DCLEAR_STENCIL = 4;
inline constexpr std::uint32_t D3DCLEAR_TARGET = 1;
inline constexpr std::uint32_t D3DCLEAR_ZBUFFER = 2;

inline constexpr std::uint32_t D3DCREATE_DISABLE_DRIVER_MANAGEMENT = 0x100;
inline constexpr std::uint32_t D3DCREATE_FPU_PRESERVE = 2;
inline constexpr std::uint32_t D3DCREATE_HARDWARE_VERTEXPROCESSING = 0x40;
inline constexpr std::uint32_t D3DCREATE_MIXED_VERTEXPROCESSING = 0x80;
inline constexpr std::uint32_t D3DCREATE_MULTITHREADED = 4;
inline constexpr std::uint32_t D3DCREATE_NOWINDOWCHANGES = 0x800;
inline constexpr std::uint32_t D3DCREATE_SOFTWARE_VERTEXPROCESSING = 0x20;

inline constexpr std::uint32_t D3DDECLTYPE_D3DCOLOR = 4;
inline constexpr std::uint32_t D3DDECLTYPE_FLOAT4 = 3;
inline constexpr std::uint32_t D3DDECLTYPE_UBYTE4 = 5;
inline constexpr std::uint32_t D3DDECLTYPE_UNUSED = 0x11;

inline constexpr std::uint32_t D3DDECLUSAGE_BLENDINDICES = 2;
inline constexpr std::uint32_t D3DDECLUSAGE_BLENDWEIGHT = 1;
inline constexpr std::uint32_t D3DDECLUSAGE_COLOR = 0xa;
inline constexpr std::uint32_t D3DDECLUSAGE_NORMAL = 3;
inline constexpr std::uint32_t D3DDECLUSAGE_POSITION = 0;
inline constexpr std::uint32_t D3DDECLUSAGE_POSITIONT = 9;
inline constexpr std::uint32_t D3DDECLUSAGE_PSIZE = 4;
inline constexpr std::uint32_t D3DDECLUSAGE_TEXCOORD = 5;

inline constexpr std::uint32_t D3DDEVCAPS2_CAN_STRETCHRECT_FROM_TEXTURES = 0x10;
inline constexpr std::uint32_t D3DDEVCAPS2_STREAMOFFSET = 1;
inline constexpr std::uint32_t D3DDEVCAPS2_VERTEXELEMENTSCANSHARESTREAMOFFSET = 0x40;

inline constexpr std::uint32_t D3DDEVCAPS_CANRENDERAFTERFLIP = 0x800;
inline constexpr std::uint32_t D3DDEVCAPS_DRAWPRIMITIVES2 = 0x2000;
inline constexpr std::uint32_t D3DDEVCAPS_DRAWPRIMITIVES2EX = 0x8000;
inline constexpr std::uint32_t D3DDEVCAPS_DRAWPRIMTLVERTEX = 0x400;
inline constexpr std::uint32_t D3DDEVCAPS_EXECUTESYSTEMMEMORY = 0x10;
inline constexpr std::uint32_t D3DDEVCAPS_EXECUTEVIDEOMEMORY = 0x20;
inline constexpr std::uint32_t D3DDEVCAPS_HWRASTERIZATION = 0x80000;
inline constexpr std::uint32_t D3DDEVCAPS_HWTRANSFORMANDLIGHT = 0x10000;
inline constexpr std::uint32_t D3DDEVCAPS_TEXTUREVIDEOMEMORY = 0x200;
inline constexpr std::uint32_t D3DDEVCAPS_TLVERTEXSYSTEMMEMORY = 0x40;
inline constexpr std::uint32_t D3DDEVCAPS_TLVERTEXVIDEOMEMORY = 0x80;

inline constexpr std::uint32_t D3DDEVTYPE_HAL = 1;
inline constexpr std::uint32_t D3DDEVTYPE_NULLREF = 4;

inline constexpr std::uint32_t D3DDMAPSAMPLER = 0x100;

inline constexpr std::uint32_t D3DDTCAPS_FLOAT16_2 = 0x100;
inline constexpr std::uint32_t D3DDTCAPS_FLOAT16_4 = 0x200;
inline constexpr std::uint32_t D3DDTCAPS_SHORT2N = 4;
inline constexpr std::uint32_t D3DDTCAPS_SHORT4N = 8;
inline constexpr std::uint32_t D3DDTCAPS_UBYTE4 = 1;
inline constexpr std::uint32_t D3DDTCAPS_UBYTE4N = 2;
inline constexpr std::uint32_t D3DDTCAPS_USHORT2N = 0x10;
inline constexpr std::uint32_t D3DDTCAPS_USHORT4N = 0x20;

inline constexpr std::uint32_t D3DERR_CONFLICTINGRENDERSTATE = 0x88760821;
inline constexpr std::uint32_t D3DERR_DEVICELOST = 0x88760868;
inline constexpr std::uint32_t D3DERR_DEVICENOTRESET = 0x88760869;
inline constexpr std::uint32_t D3DERR_INVALIDCALL = 0x8876086c;
inline constexpr std::uint32_t D3DERR_INVALIDDEVICE = 0x8876086b;
inline constexpr std::uint32_t D3DERR_MOREDATA = 0x88760867;
inline constexpr std::uint32_t D3DERR_NOTAVAILABLE = 0x8876086a;
inline constexpr std::uint32_t D3DERR_NOTFOUND = 0x88760866;
inline constexpr std::uint32_t D3DERR_OUTOFVIDEOMEMORY = 0x8876017c;

inline constexpr std::uint32_t D3DFMT_A16B16G16R16F = 0x71;
inline constexpr std::uint32_t D3DFMT_A1R5G5B5 = 0x19;
inline constexpr std::uint32_t D3DFMT_A2R10G10B10 = 0x23;
inline constexpr std::uint32_t D3DFMT_A4R4G4B4 = 0x1a;
inline constexpr std::uint32_t D3DFMT_A8 = 0x1c;
inline constexpr std::uint32_t D3DFMT_A8B8G8R8 = 0x20;
inline constexpr std::uint32_t D3DFMT_A8L8 = 0x33;
inline constexpr std::uint32_t D3DFMT_A8R8G8B8 = 0x15;
inline constexpr std::uint32_t D3DFMT_D16 = 0x50;
inline constexpr std::uint32_t D3DFMT_D16_LOCKABLE = 0x46;
inline constexpr std::uint32_t D3DFMT_D24S8 = 0x4b;
inline constexpr std::uint32_t D3DFMT_D24X8 = 0x4d;
inline constexpr std::uint32_t D3DFMT_D32 = 0x47;
inline constexpr std::uint32_t D3DFMT_D32F_LOCKABLE = 0x52;
inline constexpr std::uint32_t D3DFMT_DXT1 = 0x31545844;
inline constexpr std::uint32_t D3DFMT_DXT2 = 0x32545844;
inline constexpr std::uint32_t D3DFMT_DXT3 = 0x33545844;
inline constexpr std::uint32_t D3DFMT_DXT4 = 0x34545844;
inline constexpr std::uint32_t D3DFMT_DXT5 = 0x35545844;
inline constexpr std::uint32_t D3DFMT_INDEX16 = 0x65;
inline constexpr std::uint32_t D3DFMT_INDEX32 = 0x66;
inline constexpr std::uint32_t D3DFMT_L8 = 0x32;
inline constexpr std::uint32_t D3DFMT_R32F = 0x72;
inline constexpr std::uint32_t D3DFMT_R5G6B5 = 0x17;
inline constexpr std::uint32_t D3DFMT_R8G8B8 = 0x14;
inline constexpr std::uint32_t D3DFMT_UNKNOWN = 0;
inline constexpr std::uint32_t D3DFMT_V8U8 = 0x3c;
inline constexpr std::uint32_t D3DFMT_VERTEXDATA = 0x64;
inline constexpr std::uint32_t D3DFMT_X1R5G5B5 = 0x18;
inline constexpr std::uint32_t D3DFMT_X4R4G4B4 = 0x1e;
inline constexpr std::uint32_t D3DFMT_X8B8G8R8 = 0x21;
inline constexpr std::uint32_t D3DFMT_X8R8G8B8 = 0x16;

inline constexpr std::uint32_t D3DFVFCAPS_DONOTSTRIPELEMENTS = 0x80000;

inline constexpr std::uint32_t D3DFVF_DIFFUSE = 0x40;
inline constexpr std::uint32_t D3DFVF_LASTBETA_D3DCOLOR = 0x8000;
inline constexpr std::uint32_t D3DFVF_LASTBETA_UBYTE4 = 0x1000;
inline constexpr std::uint32_t D3DFVF_NORMAL = 0x10;
inline constexpr std::uint32_t D3DFVF_PSIZE = 0x20;
inline constexpr std::uint32_t D3DFVF_SPECULAR = 0x80;
inline constexpr std::uint32_t D3DFVF_TEXCOUNT_SHIFT = 8;
inline constexpr std::uint32_t D3DFVF_XYZ = 2;
inline constexpr std::uint32_t D3DFVF_XYZRHW = 4;
inline constexpr std::uint32_t D3DFVF_XYZW = 0x4002;

inline constexpr std::uint32_t D3DGETDATA_FLUSH = 1;

inline constexpr std::uint32_t D3DISSUE_BEGIN = 2;
inline constexpr std::uint32_t D3DISSUE_END = 1;

inline constexpr std::uint32_t D3DLIGHT_DIRECTIONAL = 3;
inline constexpr std::uint32_t D3DLIGHT_POINT = 1;

inline constexpr std::uint32_t D3DLINECAPS_ALPHACMP = 8;
inline constexpr std::uint32_t D3DLINECAPS_BLEND = 4;
inline constexpr std::uint32_t D3DLINECAPS_FOG = 0x10;
inline constexpr std::uint32_t D3DLINECAPS_TEXTURE = 1;
inline constexpr std::uint32_t D3DLINECAPS_ZTEST = 2;

inline constexpr std::uint32_t D3DLOCK_DISCARD = 0x2000;
inline constexpr std::uint32_t D3DLOCK_DONOTWAIT = 0x4000;
inline constexpr std::uint32_t D3DLOCK_NOOVERWRITE = 0x1000;
inline constexpr std::uint32_t D3DLOCK_NOSYSLOCK = 0x800;
inline constexpr std::uint32_t D3DLOCK_NO_DIRTY_UPDATE = 0x8000;
inline constexpr std::uint32_t D3DLOCK_READONLY = 0x10;

inline constexpr std::uint32_t D3DMULTISAMPLE_16_SAMPLES = 0x10;
inline constexpr std::uint32_t D3DMULTISAMPLE_NONE = 0;

inline constexpr std::uint32_t D3DOK_NOAUTOGEN = 0x876086f;

inline constexpr std::uint32_t D3DPBLENDCAPS_BLENDFACTOR = 0x2000;
inline constexpr std::uint32_t D3DPBLENDCAPS_BOTHINVSRCALPHA = 0x1000;
inline constexpr std::uint32_t D3DPBLENDCAPS_BOTHSRCALPHA = 0x800;
inline constexpr std::uint32_t D3DPBLENDCAPS_DESTALPHA = 0x40;
inline constexpr std::uint32_t D3DPBLENDCAPS_DESTCOLOR = 0x100;
inline constexpr std::uint32_t D3DPBLENDCAPS_INVDESTALPHA = 0x80;
inline constexpr std::uint32_t D3DPBLENDCAPS_INVDESTCOLOR = 0x200;
inline constexpr std::uint32_t D3DPBLENDCAPS_INVSRCALPHA = 0x20;
inline constexpr std::uint32_t D3DPBLENDCAPS_INVSRCCOLOR = 8;
inline constexpr std::uint32_t D3DPBLENDCAPS_ONE = 2;
inline constexpr std::uint32_t D3DPBLENDCAPS_SRCALPHA = 0x10;
inline constexpr std::uint32_t D3DPBLENDCAPS_SRCALPHASAT = 0x400;
inline constexpr std::uint32_t D3DPBLENDCAPS_SRCCOLOR = 4;
inline constexpr std::uint32_t D3DPBLENDCAPS_ZERO = 1;

inline constexpr std::uint32_t D3DPCMPCAPS_ALWAYS = 0x80;
inline constexpr std::uint32_t D3DPCMPCAPS_EQUAL = 4;
inline constexpr std::uint32_t D3DPCMPCAPS_GREATER = 0x10;
inline constexpr std::uint32_t D3DPCMPCAPS_GREATEREQUAL = 0x40;
inline constexpr std::uint32_t D3DPCMPCAPS_LESS = 2;
inline constexpr std::uint32_t D3DPCMPCAPS_LESSEQUAL = 8;
inline constexpr std::uint32_t D3DPCMPCAPS_NEVER = 1;
inline constexpr std::uint32_t D3DPCMPCAPS_NOTEQUAL = 0x20;

inline constexpr std::uint32_t D3DPMISCCAPS_BLENDOP = 0x800;
inline constexpr std::uint32_t D3DPMISCCAPS_CLIPTLVERTS = 0x200;
inline constexpr std::uint32_t D3DPMISCCAPS_COLORWRITEENABLE = 0x80;
inline constexpr std::uint32_t D3DPMISCCAPS_CULLCCW = 0x40;
inline constexpr std::uint32_t D3DPMISCCAPS_CULLCW = 0x20;
inline constexpr std::uint32_t D3DPMISCCAPS_CULLNONE = 0x10;
inline constexpr std::uint32_t D3DPMISCCAPS_FOGVERTEXCLAMPED = 0x100000;
inline constexpr std::uint32_t D3DPMISCCAPS_MASKZ = 2;
inline constexpr std::uint32_t D3DPMISCCAPS_PERSTAGECONSTANT = 0x8000;
inline constexpr std::uint32_t D3DPMISCCAPS_SEPARATEALPHABLEND = 0x20000;
inline constexpr std::uint32_t D3DPMISCCAPS_TSSARGTEMP = 0x400;

inline constexpr std::uint32_t D3DPOOL_DEFAULT = 0;
inline constexpr std::uint32_t D3DPOOL_MANAGED = 1;
inline constexpr std::uint32_t D3DPOOL_SCRATCH = 3;
inline constexpr std::uint32_t D3DPOOL_SYSTEMMEM = 2;

inline constexpr std::uint32_t D3DPRASTERCAPS_ANISOTROPY = 0x20000;
inline constexpr std::uint32_t D3DPRASTERCAPS_COLORPERSPECTIVE = 0x400000;
inline constexpr std::uint32_t D3DPRASTERCAPS_DEPTHBIAS = 0x4000000;
inline constexpr std::uint32_t D3DPRASTERCAPS_FOGRANGE = 0x10000;
inline constexpr std::uint32_t D3DPRASTERCAPS_FOGTABLE = 0x100;
inline constexpr std::uint32_t D3DPRASTERCAPS_FOGVERTEX = 0x80;
inline constexpr std::uint32_t D3DPRASTERCAPS_MIPMAPLODBIAS = 0x2000;
inline constexpr std::uint32_t D3DPRASTERCAPS_SCISSORTEST = 0x1000000;
inline constexpr std::uint32_t D3DPRASTERCAPS_SLOPESCALEDEPTHBIAS = 0x2000000;
inline constexpr std::uint32_t D3DPRASTERCAPS_WFOG = 0x100000;
inline constexpr std::uint32_t D3DPRASTERCAPS_ZFOG = 0x200000;
inline constexpr std::uint32_t D3DPRASTERCAPS_ZTEST = 0x10;

inline constexpr std::uint32_t D3DPRESENTFLAG_DEVICECLIP = 4;
inline constexpr std::uint32_t D3DPRESENTFLAG_DISCARD_DEPTHSTENCIL = 2;
inline constexpr std::uint32_t D3DPRESENTFLAG_LOCKABLE_BACKBUFFER = 1;
inline constexpr std::uint32_t D3DPRESENTFLAG_VIDEO = 0x10;

inline constexpr std::uint32_t D3DPRESENT_INTERVAL_DEFAULT = 0;
inline constexpr std::uint32_t D3DPRESENT_INTERVAL_IMMEDIATE = 0x80000000;
inline constexpr std::uint32_t D3DPRESENT_INTERVAL_ONE = 1;

inline constexpr std::uint32_t D3DPS20_MIN_NUMINSTRUCTIONSLOTS = 0x60;
inline constexpr std::uint32_t D3DPS20_MIN_NUMTEMPS = 0xc;

inline constexpr std::uint32_t D3DPSHADECAPS_ALPHAGOURAUDBLEND = 0x4000;
inline constexpr std::uint32_t D3DPSHADECAPS_COLORGOURAUDRGB = 8;
inline constexpr std::uint32_t D3DPSHADECAPS_FOGGOURAUD = 0x80000;
inline constexpr std::uint32_t D3DPSHADECAPS_SPECULARGOURAUDRGB = 0x200;

inline constexpr std::uint32_t D3DPTADDRESSCAPS_BORDER = 8;
inline constexpr std::uint32_t D3DPTADDRESSCAPS_CLAMP = 4;
inline constexpr std::uint32_t D3DPTADDRESSCAPS_INDEPENDENTUV = 0x10;
inline constexpr std::uint32_t D3DPTADDRESSCAPS_MIRROR = 2;
inline constexpr std::uint32_t D3DPTADDRESSCAPS_MIRRORONCE = 0x20;
inline constexpr std::uint32_t D3DPTADDRESSCAPS_WRAP = 1;

inline constexpr std::uint32_t D3DPTEXTURECAPS_ALPHA = 4;
inline constexpr std::uint32_t D3DPTEXTURECAPS_CUBEMAP = 0x800;
inline constexpr std::uint32_t D3DPTEXTURECAPS_MIPCUBEMAP = 0x10000;
inline constexpr std::uint32_t D3DPTEXTURECAPS_MIPMAP = 0x4000;
inline constexpr std::uint32_t D3DPTEXTURECAPS_MIPVOLUMEMAP = 0x8000;
inline constexpr std::uint32_t D3DPTEXTURECAPS_PERSPECTIVE = 1;
inline constexpr std::uint32_t D3DPTEXTURECAPS_PROJECTED = 0x400;
inline constexpr std::uint32_t D3DPTEXTURECAPS_TEXREPEATNOTSCALEDBYSIZE = 0x40;
inline constexpr std::uint32_t D3DPTEXTURECAPS_VOLUMEMAP = 0x2000;

inline constexpr std::uint32_t D3DPTFILTERCAPS_MAGFLINEAR = 0x2000000;
inline constexpr std::uint32_t D3DPTFILTERCAPS_MAGFPOINT = 0x1000000;
inline constexpr std::uint32_t D3DPTFILTERCAPS_MINFANISOTROPIC = 0x400;
inline constexpr std::uint32_t D3DPTFILTERCAPS_MINFLINEAR = 0x200;
inline constexpr std::uint32_t D3DPTFILTERCAPS_MINFPOINT = 0x100;
inline constexpr std::uint32_t D3DPTFILTERCAPS_MIPFLINEAR = 0x20000;
inline constexpr std::uint32_t D3DPTFILTERCAPS_MIPFPOINT = 0x10000;

inline constexpr std::uint32_t D3DPT_POINTLIST = 1;

inline constexpr std::uint32_t D3DQUERYTYPE_EVENT = 8;
inline constexpr std::uint32_t D3DQUERYTYPE_OCCLUSION = 9;

inline constexpr std::uint32_t D3DRS_ALPHABLENDENABLE = 0x1b;
inline constexpr std::uint32_t D3DRS_BLENDOP = 0xab;
inline constexpr std::uint32_t D3DRS_COLORWRITEENABLE = 0xa8;
inline constexpr std::uint32_t D3DRS_CULLMODE = 0x16;
inline constexpr std::uint32_t D3DRS_DEPTHBIAS = 0xc3;
inline constexpr std::uint32_t D3DRS_DESTBLEND = 0x14;
inline constexpr std::uint32_t D3DRS_FILLMODE = 8;
inline constexpr std::uint32_t D3DRS_POINTSPRITEENABLE = 0x9c;
inline constexpr std::uint32_t D3DRS_SCISSORTESTENABLE = 0xae;
inline constexpr std::uint32_t D3DRS_SLOPESCALEDEPTHBIAS = 0xaf;
inline constexpr std::uint32_t D3DRS_SRCBLEND = 0x13;
inline constexpr std::uint32_t D3DRS_STENCILENABLE = 0x34;
inline constexpr std::uint32_t D3DRS_STENCILFAIL = 0x35;
inline constexpr std::uint32_t D3DRS_STENCILFUNC = 0x38;
inline constexpr std::uint32_t D3DRS_STENCILMASK = 0x3a;
inline constexpr std::uint32_t D3DRS_STENCILPASS = 0x37;
inline constexpr std::uint32_t D3DRS_STENCILREF = 0x39;
inline constexpr std::uint32_t D3DRS_STENCILWRITEMASK = 0x3b;
inline constexpr std::uint32_t D3DRS_STENCILZFAIL = 0x36;
inline constexpr std::uint32_t D3DRS_ZENABLE = 7;
inline constexpr std::uint32_t D3DRS_ZFUNC = 0x17;
inline constexpr std::uint32_t D3DRS_ZWRITEENABLE = 0xe;

inline constexpr std::uint32_t D3DRTYPE_CUBETEXTURE = 5;
inline constexpr std::uint32_t D3DRTYPE_INDEXBUFFER = 7;
inline constexpr std::uint32_t D3DRTYPE_SURFACE = 1;
inline constexpr std::uint32_t D3DRTYPE_TEXTURE = 3;
inline constexpr std::uint32_t D3DRTYPE_VERTEXBUFFER = 6;
inline constexpr std::uint32_t D3DRTYPE_VOLUME = 2;
inline constexpr std::uint32_t D3DRTYPE_VOLUMETEXTURE = 4;

inline constexpr std::uint32_t D3DSBT_ALL = 1;
inline constexpr std::uint32_t D3DSBT_VERTEXSTATE = 3;

inline constexpr std::uint32_t D3DSTENCILCAPS_DECR = 0x80;
inline constexpr std::uint32_t D3DSTENCILCAPS_DECRSAT = 0x10;
inline constexpr std::uint32_t D3DSTENCILCAPS_INCR = 0x40;
inline constexpr std::uint32_t D3DSTENCILCAPS_INCRSAT = 8;
inline constexpr std::uint32_t D3DSTENCILCAPS_INVERT = 0x20;
inline constexpr std::uint32_t D3DSTENCILCAPS_KEEP = 1;
inline constexpr std::uint32_t D3DSTENCILCAPS_REPLACE = 4;
inline constexpr std::uint32_t D3DSTENCILCAPS_TWOSIDED = 0x100;
inline constexpr std::uint32_t D3DSTENCILCAPS_ZERO = 2;

inline constexpr std::uint32_t D3DSWAPEFFECT_COPY = 3;
inline constexpr std::uint32_t D3DSWAPEFFECT_DISCARD = 1;

inline constexpr std::uint32_t D3DTEXF_LINEAR = 2;
inline constexpr std::uint32_t D3DTEXF_POINT = 1;

inline constexpr std::uint32_t D3DTEXOPCAPS_ADD = 0x40;
inline constexpr std::uint32_t D3DTEXOPCAPS_ADDSIGNED = 0x80;
inline constexpr std::uint32_t D3DTEXOPCAPS_ADDSIGNED2X = 0x100;
inline constexpr std::uint32_t D3DTEXOPCAPS_ADDSMOOTH = 0x400;
inline constexpr std::uint32_t D3DTEXOPCAPS_BLENDCURRENTALPHA = 0x8000;
inline constexpr std::uint32_t D3DTEXOPCAPS_BLENDDIFFUSEALPHA = 0x800;
inline constexpr std::uint32_t D3DTEXOPCAPS_BLENDFACTORALPHA = 0x2000;
inline constexpr std::uint32_t D3DTEXOPCAPS_BLENDTEXTUREALPHA = 0x1000;
inline constexpr std::uint32_t D3DTEXOPCAPS_BLENDTEXTUREALPHAPM = 0x4000;
inline constexpr std::uint32_t D3DTEXOPCAPS_BUMPENVMAP = 0x200000;
inline constexpr std::uint32_t D3DTEXOPCAPS_DISABLE = 1;
inline constexpr std::uint32_t D3DTEXOPCAPS_DOTPRODUCT3 = 0x800000;
inline constexpr std::uint32_t D3DTEXOPCAPS_LERP = 0x2000000;
inline constexpr std::uint32_t D3DTEXOPCAPS_MODULATE = 8;
inline constexpr std::uint32_t D3DTEXOPCAPS_MODULATE2X = 0x10;
inline constexpr std::uint32_t D3DTEXOPCAPS_MODULATE4X = 0x20;
inline constexpr std::uint32_t D3DTEXOPCAPS_MODULATEALPHA_ADDCOLOR = 0x20000;
inline constexpr std::uint32_t D3DTEXOPCAPS_MODULATECOLOR_ADDALPHA = 0x40000;
inline constexpr std::uint32_t D3DTEXOPCAPS_MODULATEINVALPHA_ADDCOLOR = 0x80000;
inline constexpr std::uint32_t D3DTEXOPCAPS_MODULATEINVCOLOR_ADDALPHA = 0x100000;
inline constexpr std::uint32_t D3DTEXOPCAPS_MULTIPLYADD = 0x1000000;
inline constexpr std::uint32_t D3DTEXOPCAPS_SELECTARG1 = 2;
inline constexpr std::uint32_t D3DTEXOPCAPS_SELECTARG2 = 4;
inline constexpr std::uint32_t D3DTEXOPCAPS_SUBTRACT = 0x200;

inline constexpr std::uint32_t D3DTS_PROJECTION = 3;
inline constexpr std::uint32_t D3DTS_TEXTURE0 = 0x10;
inline constexpr std::uint32_t D3DTS_VIEW = 2;
inline constexpr std::uint32_t D3DTS_WORLD = 0x100;

inline constexpr std::uint32_t D3DUSAGE_AUTOGENMIPMAP = 0x400;
inline constexpr std::uint32_t D3DUSAGE_DEPTHSTENCIL = 2;
inline constexpr std::uint32_t D3DUSAGE_DYNAMIC = 0x200;
inline constexpr std::uint32_t D3DUSAGE_QUERY_FILTER = 0x20000;
inline constexpr std::uint32_t D3DUSAGE_QUERY_LEGACYBUMPMAP = 0x8000;
inline constexpr std::uint32_t D3DUSAGE_QUERY_POSTPIXELSHADER_BLENDING = 0x80000;
inline constexpr std::uint32_t D3DUSAGE_QUERY_SRGBREAD = 0x10000;
inline constexpr std::uint32_t D3DUSAGE_QUERY_SRGBWRITE = 0x40000;
inline constexpr std::uint32_t D3DUSAGE_QUERY_VERTEXTEXTURE = 0x100000;
inline constexpr std::uint32_t D3DUSAGE_QUERY_WRAPANDMIP = 0x200000;
inline constexpr std::uint32_t D3DUSAGE_RENDERTARGET = 1;
inline constexpr std::uint32_t D3DUSAGE_SOFTWAREPROCESSING = 0x10;
inline constexpr std::uint32_t D3DUSAGE_WRITEONLY = 8;

inline constexpr std::uint32_t D3DVERTEXTEXTURESAMPLER3 = 0x104;

inline constexpr std::uint32_t D3DVS20_MIN_NUMTEMPS = 0xc;
inline constexpr std::uint32_t D3DVS20_MIN_STATICFLOWCONTROLDEPTH = 1;

inline constexpr std::uint32_t D3DVTXPCAPS_DIRECTIONALLIGHTS = 8;
inline constexpr std::uint32_t D3DVTXPCAPS_LOCALVIEWER = 0x20;
inline constexpr std::uint32_t D3DVTXPCAPS_MATERIALSOURCE7 = 2;
inline constexpr std::uint32_t D3DVTXPCAPS_POSITIONALLIGHTS = 0x10;
inline constexpr std::uint32_t D3DVTXPCAPS_TEXGEN = 1;
inline constexpr std::uint32_t D3DVTXPCAPS_TEXGEN_SPHEREMAP = 0x100;

inline constexpr std::uint32_t D3D_OK = 0;
inline constexpr std::uint32_t D3D_SDK_VERSION = 0x20;

inline constexpr std::uint32_t E_NOINTERFACE = 0x80004002;
inline constexpr std::uint32_t E_OUTOFMEMORY = 0x8007000e;

inline constexpr std::uint32_t MAXD3DDECLLENGTH = 0x40;

inline constexpr std::uint32_t S_OK = 0;

constexpr std::uint32_t D3DVS_VERSION(std::uint32_t major, std::uint32_t minor) { return 0xfffe0000u | major << 8 | minor; }
constexpr std::uint32_t D3DPS_VERSION(std::uint32_t major, std::uint32_t minor) { return 0xffff0000u | major << 8 | minor; }

using Guid = std::array<std::uint32_t, 4>; // A GUID's bytes as little-endian words.
inline constexpr Guid IID_IDirect3D9{0x81bdcbca, 0x426d64d4, 0x01ad8dae, 0x5c27f447};
inline constexpr Guid IID_IDirect3DBaseTexture9{0x580ca87e, 0x4d541d3c, 0xd3b71d99, 0xce98c2e3};
inline constexpr Guid IID_IDirect3DCubeTexture9{0xfff32f81, 0x473ad953, 0xd6932392, 0x3fa9ab52};
inline constexpr Guid IID_IDirect3DDevice9{0xd0223b96, 0x43fdbf7a, 0x3ba4bd92, 0xebb9820d};
inline constexpr Guid IID_IDirect3DIndexBuffer9{0x7c9dd65e, 0x4529d3f7, 0x5878eeac, 0x35deac30};
inline constexpr Guid IID_IDirect3DPixelShader9{0x6d3bdbdc, 0x44155b02, 0x5ece52b8, 0x89b2cc8b};
inline constexpr Guid IID_IDirect3DQuery9{0xd9771460, 0x4f26a695, 0xb827d3bb, 0xcc41b540};
inline constexpr Guid IID_IDirect3DResource9{0x05eec05d, 0x43628f7d, 0xbad199b9, 0x04c757f3};
inline constexpr Guid IID_IDirect3DStateBlock9{0xb07c4fe5, 0x4ba8310d, 0x0f4f3ca2, 0x8b216f20};
inline constexpr Guid IID_IDirect3DSurface9{0x0cfbaf3a, 0x429a9ff6, 0x79a2b399, 0x9bb8f86a};
inline constexpr Guid IID_IDirect3DSwapChain9{0x794950f2, 0x458aadfc, 0xa1105e90, 0x3b500b0b};
inline constexpr Guid IID_IDirect3DTexture9{0x85c31227, 0x4f003de5, 0x1af13a9b, 0xb5188cc3};
inline constexpr Guid IID_IDirect3DVertexBuffer9{0xb64bb1b5, 0x4df6fd70, 0xd01991bf, 0xe35524a1};
inline constexpr Guid IID_IDirect3DVertexDeclaration9{0xdd13c59c, 0x409836fa, 0xedc7fba8, 0x4685dc39};
inline constexpr Guid IID_IDirect3DVertexShader9{0xefc5557e, 0x46136265, 0x8543948a, 0x36eb8978};
inline constexpr Guid IID_IDirect3DVolume9{0x24f416e6, 0x4aa71f67, 0x3fd38eb8, 0xa128316f};
inline constexpr Guid IID_IDirect3DVolumeTexture9{0x2518526c, 0x4111e789, 0xef47b9a7, 0xe6138d32};
inline constexpr Guid IID_IUnknown{0x00000000, 0x00000000, 0x000000c0, 0x46000000};

struct D3DDISPLAYMODE {
    std::uint32_t Width, Height, RefreshRate, Format;
};
static_assert(sizeof(D3DDISPLAYMODE) == 16);

struct D3DADAPTER_IDENTIFIER9 {
    char Driver[512];
    char Description[512];
    char DeviceName[32];
    std::uint32_t DriverVersion[2];
    std::uint32_t VendorId, DeviceId, SubSysId, Revision;
    Guid DeviceIdentifier;
    std::uint32_t WHQLLevel;
};
static_assert(sizeof(D3DADAPTER_IDENTIFIER9) == 1100);

struct D3DSHADERCAPS2_0 {
    std::uint32_t Caps;
    std::int32_t DynamicFlowControlDepth, NumTemps, StaticFlowControlDepth;
};
struct D3DPSHADERCAPS2_0 {
    std::uint32_t Caps;
    std::int32_t DynamicFlowControlDepth, NumTemps, StaticFlowControlDepth, NumInstructionSlots;
};
struct D3DCAPS9 {
    std::uint32_t DeviceType, AdapterOrdinal, Caps, Caps2, Caps3, PresentationIntervals, CursorCaps, DevCaps;
    std::uint32_t PrimitiveMiscCaps, RasterCaps, ZCmpCaps, SrcBlendCaps, DestBlendCaps, AlphaCmpCaps, ShadeCaps;
    std::uint32_t TextureCaps, TextureFilterCaps, CubeTextureFilterCaps, VolumeTextureFilterCaps;
    std::uint32_t TextureAddressCaps, VolumeTextureAddressCaps, LineCaps;
    std::uint32_t MaxTextureWidth, MaxTextureHeight, MaxVolumeExtent, MaxTextureRepeat, MaxTextureAspectRatio;
    std::uint32_t MaxAnisotropy;
    float MaxVertexW, GuardBandLeft, GuardBandTop, GuardBandRight, GuardBandBottom, ExtentsAdjust;
    std::uint32_t StencilCaps, FVFCaps, TextureOpCaps, MaxTextureBlendStages, MaxSimultaneousTextures;
    std::uint32_t VertexProcessingCaps, MaxActiveLights, MaxUserClipPlanes, MaxVertexBlendMatrices;
    std::uint32_t MaxVertexBlendMatrixIndex;
    float MaxPointSize;
    std::uint32_t MaxPrimitiveCount, MaxVertexIndex, MaxStreams, MaxStreamStride;
    std::uint32_t VertexShaderVersion, MaxVertexShaderConst, PixelShaderVersion;
    float PixelShader1xMaxValue;
    std::uint32_t DevCaps2;
    float MaxNpatchTessellationLevel;
    std::uint32_t Reserved5, MasterAdapterOrdinal, AdapterOrdinalInGroup, NumberOfAdaptersInGroup, DeclTypes;
    std::uint32_t NumSimultaneousRTs, StretchRectFilterCaps;
    D3DSHADERCAPS2_0 VS20Caps;
    D3DPSHADERCAPS2_0 PS20Caps;
    std::uint32_t VertexTextureFilterCaps, MaxVShaderInstructionsExecuted, MaxPShaderInstructionsExecuted;
    std::uint32_t MaxVertexShader30InstructionSlots, MaxPixelShader30InstructionSlots;
};
static_assert(sizeof(D3DCAPS9) == 304);

} // namespace pirates::d3d9
