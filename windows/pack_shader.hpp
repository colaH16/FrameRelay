#pragma once

// Shared with the WARP pixel tests. The plain shader has no cursor bindings.
namespace fr::capture {
inline constexpr char kShader[] = R"hlsl(
Texture2D<float4> Source : register(t0);
RWByteAddressBuffer Output : register(u0);
cbuffer Params : register(b0)
{
    uint Width;
    uint Height;
    uint Blocks;   // 6-pixel blocks per row
    uint Reserved;
};

#if DRAW_POINTER
Texture2D<uint4> PointerPixels : register(t1);
cbuffer PointerParams : register(b1)
{
    int2 PointerOrigin;
    uint2 PointerSize;
    uint PointerMasked;
    uint3 PointerPadding;
};

// The DXGI pointer is SDR. For XOR, work in 8-bit code values even on
// scRGB desktops. A zero XOR mask preserves the full HDR value exactly.
float3 PointerRgb(float3 rgb, int2 pixel)
{
    int2 pos = pixel - PointerOrigin;
    [branch] if (any((uint2)pos >= PointerSize)) return rgb;
    uint4 texel = PointerPixels.Load(int3(pos, 0));
    float3 color = (float3)texel.rgb / 255.0;
    if (PointerMasked && texel.a)
    {
        if (!any(texel.rgb)) return rgb;
        float3 base = saturate(rgb);
#if HDR
        base = lerp(12.92 * base, 1.055 * pow(base, 1.0 / 2.4) - 0.055,
                    step(0.0031308, base));
#endif
        uint3 codes = (uint3)round(base * 255.0);
        color = (float3)(codes ^ texel.rgb) / 255.0;
    }
#if HDR
    // sRGB to linear scRGB at its nominal reference white (80 nits).
    color = lerp(color / 12.92, pow((color + 0.055) / 1.055, 2.4),
                 step(0.04045, color));
#endif
    return PointerMasked ? color : lerp(rgb, color, (float)texel.a / 255.0);
}
#endif

float3 SourceRgb(int x, int y)
{
    int2 pixel = int2(clamp(x, 0, (int)Width - 1), y);
    float3 rgb = Source.Load(int3(pixel, 0)).rgb;
#if DRAW_POINTER
    return PointerRgb(rgb, pixel);
#else
    return rgb;
#endif
}

#if HDR
static const float3 LumaWeights = float3(0.2627, 0.6780, 0.0593); // BT.2020
static const float2 ChromaScale = float2(1.8814, 1.4746);

static const float3x3 Bt709ToBt2020 =
{
    0.627403896, 0.329283038, 0.043313066,
    0.069097289, 0.919540395, 0.011362316,
    0.016391439, 0.088013308, 0.895595253
};

float3 LoadRgb(int x, int y)
{
    // Negative scRGB is valid wide gamut; only bound it so infinities are tame.
    float3 c = clamp(SourceRgb(x, y), -512.0, 512.0);
    // scRGB 1.0 = 80 nits; PQ 1.0 = 10000 nits.
    float3 l = saturate(mul(Bt709ToBt2020, c) * (80.0 / 10000.0));
    float3 p = pow(l, 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * p) / (1.0 + 18.6875 * p), 78.84375);
}
#else
static const float3 LumaWeights = float3(0.2126, 0.7152, 0.0722); // BT.709
static const float2 ChromaScale = float2(1.8556, 1.5748);

// The UNORM view yields normalized, already gamma-encoded R'G'B'.
float3 LoadRgb(int x, int y)
{
    return SourceRgb(x, y);
}
#endif

float Luma(float3 c)
{
    return dot(c, LumaWeights);
}

uint QuantY(float3 c)
{
    return (uint)clamp(floor(64.0 + 876.0 * Luma(c) + 0.5), 64.0, 940.0);
}

// Chroma co-sited with the even pixel, 1-2-1 filter. x = Cb, y = Cr.
uint2 QuantC(float3 a, float3 b, float3 c)
{
    float3 m = 0.25 * a + 0.5 * b + 0.25 * c;
    float y = Luma(m);
    float2 uv = float2((m.b - y) / ChromaScale.x, (m.r - y) / ChromaScale.y);
    return (uint2)clamp(floor(512.0 + 896.0 * uv + 0.5), 64.0, 960.0);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= Blocks || id.y >= Height)
        return;

    int x = (int)(id.x * 6);
    int y = (int)id.y;
    float3 before = LoadRgb(x - 1, y);
    float3 p0 = LoadRgb(x, y);
    float3 p1 = LoadRgb(x + 1, y);
    float3 p2 = LoadRgb(x + 2, y);
    float3 p3 = LoadRgb(x + 3, y);
    float3 p4 = LoadRgb(x + 4, y);
    float3 p5 = LoadRgb(x + 5, y);

    uint2 c0 = QuantC(before, p0, p1);
    uint2 c2 = QuantC(p1, p2, p3);
    uint2 c4 = QuantC(p3, p4, p5);

    uint4 words;
    words.x = c0.x       | (QuantY(p0) << 10) | (c0.y << 20);
    words.y = QuantY(p1) | (c2.x << 10)       | (QuantY(p2) << 20);
    words.z = c2.y       | (QuantY(p3) << 10) | (c4.x << 20);
    words.w = QuantY(p4) | (c4.y << 10)       | (QuantY(p5) << 20);
    Output.Store4((id.y * Blocks + id.x) * 16, words);
}

// Packs sixteen 10-bit codes into five little-endian words, first code lowest.
void StorePacked(uint address, uint4 s[4])
{
    uint4 words;
    words.x = s[0].x | (s[0].y << 10) | (s[0].z << 20) | (s[0].w << 30);
    words.y = (s[0].w >> 2) | (s[1].x << 8) | (s[1].y << 18) | (s[1].z << 28);
    words.z = (s[1].z >> 4) | (s[1].w << 6) | (s[2].x << 16) | (s[2].y << 26);
    words.w = (s[2].y >> 6) | (s[2].z << 4) | (s[2].w << 14) | (s[3].x << 24);
    Output.Store4(address, words);
    Output.Store(address + 16,
        (s[3].x >> 8) | (s[3].y << 2) | (s[3].z << 12) | (s[3].w << 22));
}

// One thread per 16x2 tile; here Blocks is the number of tiles per row.
[numthreads(8, 8, 1)]
void main420(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= Blocks || id.y >= Height / 2)
        return;

    int x = (int)(id.x * 16);
    int y = (int)(id.y * 2);
    const uint4 zero = uint4(0, 0, 0, 0);
    uint4 top[4] = { zero, zero, zero, zero };
    uint4 bottom[4] = { zero, zero, zero, zero };
    uint4 chroma[4] = { zero, zero, zero, zero };
    [loop]
    for (uint q = 0; q < 4; ++q)
    {
        int qx = x + (int)(q * 4);
        float3 t0 = LoadRgb(qx, y);
        float3 t1 = LoadRgb(qx + 1, y);
        float3 t2 = LoadRgb(qx + 2, y);
        float3 t3 = LoadRgb(qx + 3, y);
        float3 b0 = LoadRgb(qx, y + 1);
        float3 b1 = LoadRgb(qx + 1, y + 1);
        float3 b2 = LoadRgb(qx + 2, y + 1);
        float3 b3 = LoadRgb(qx + 3, y + 1);
        float3 m0 = 0.25 * (t0 + t1 + b0 + b1);
        float3 m1 = 0.25 * (t2 + t3 + b2 + b3);
        top[q] = uint4(QuantY(t0), QuantY(t1), QuantY(t2), QuantY(t3));
        bottom[q] = uint4(QuantY(b0), QuantY(b1), QuantY(b2), QuantY(b3));
        chroma[q] = uint4(QuantC(m0, m0, m0), QuantC(m1, m1, m1));
    }

    uint address = (id.y * Blocks + id.x) * 60;
    StorePacked(address, top);
    StorePacked(address + 20, bottom);
    StorePacked(address + 40, chroma);
}
)hlsl";
} // namespace fr::capture
