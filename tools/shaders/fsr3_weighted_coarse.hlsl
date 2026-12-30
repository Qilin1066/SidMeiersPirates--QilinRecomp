// Project-authored, bounds-checked weighted reduction for the FSR color pyramid.
// The stock AMD SDK v2.4.0 pass supplies the first six mips before this optional stage.
cbuffer Extents : register(b0) {
    uint2 srcExtent;
    uint2 dstExtent;
};

Texture2D<float4> precedingMip : register(t0);
RWTexture2D<float4> nextMip : register(u0);

float4 readValid(uint2 pos) {
    if (any(pos >= srcExtent)) {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    return precedingMip.Load(int3(pos, 0));
}

[numthreads(8, 8, 1)]
void CS(uint2 pixel : SV_DispatchThreadID) {
    if (any(pixel >= dstExtent)) {
        return;
    }
    uint2 src = 2 * pixel;
    float4 a = readValid(src);
    float4 b = readValid(src + uint2(0, 1));
    float4 c = readValid(src + uint2(1, 0));
    float4 d = readValid(src + uint2(1, 1));
    float weight = a.a + b.a + c.a + d.a;
    float4 weighted = a * a.a + b * b.a + c * c.a + d * d.a;
    nextMip[pixel] = weight > 0.0 ? weighted / weight : float4(0.0, 0.0, 0.0, 0.0);
}
