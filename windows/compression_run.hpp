#pragma once
#include "compression_core.hpp"

// Build 42. Synthetic GPU source for the offline compression test. Nothing here
// captures a screen, opens a socket or keeps image data.
namespace fr41 {

inline constexpr unsigned frame_width = 1920;
inline constexpr unsigned frame_height = 1200;
inline constexpr unsigned frame_rate = 60;
inline constexpr unsigned scene_count = 5;

// Self-contained. Entry point "main", profile cs_5_0, macro HDR = 0 or 1.
// Every pixel is a pure function of its position and the constants, so all
// modes see the same sequence. SDR writes gamma-encoded RGB, HDR linear scRGB.
//   0 HUD, saturated text, fine lines   1 dark gradients   2 motion
//   3 particle noise                    4 scene cuts every 15 frames
inline constexpr char generator_shader[] = R"hlsl(
#ifndef HDR
#define HDR 0
#endif

cbuffer Frame : register(b0)
{
    uint Scene;
    uint Tick;   // Frame number within the scene
    uint Seed;
    uint Padding;
};

#if HDR
RWTexture2D<float4> Target : register(u0);
#else
RWTexture2D<unorm float4> Target : register(u0);
#endif

static const uint2 Size = uint2(1920, 1200);

uint Hash(uint v)
{
    v ^= v >> 16;
    v *= 0x7feb352du;
    v ^= v >> 15;
    v *= 0x846ca68bu;
    v ^= v >> 16;
    return v;
}

uint Hash2(uint2 p, uint seed)
{
    return Hash(p.x + Hash(p.y + Hash(seed)));
}

float Unit(uint hash)
{
    return (float)(hash & 0xffffu) / 65535.0;
}

float3 HashColor(uint hash)
{
    return float3(hash & 255u, (hash >> 8) & 255u, (hash >> 16) & 255u) / 255.0;
}

// One of the seven fully saturated colors or white.
float3 Vivid(uint hash)
{
    uint bits = 1u + hash % 7u;
    return float3(bits & 1u, (bits >> 1) & 1u, (bits >> 2) & 1u);
}

float SmoothNoise(uint2 p, uint cell, uint seed)
{
    uint2 c = p / cell;
    float2 f = (float2)(p % cell) / (float)cell;
    f = f * f * (3.0 - 2.0 * f);
    float a = Unit(Hash2(c, seed));
    float b = Unit(Hash2(c + uint2(1, 0), seed));
    float d = Unit(Hash2(c + uint2(0, 1), seed));
    float e = Unit(Hash2(c + uint2(1, 1), seed));
    return lerp(lerp(a, b, f.x), lerp(d, e, f.x), f.y);
}

// 3x5 digits, top row first, leftmost pixel in the highest bit.
static const uint Glyphs[10] =
{
    0x7b6fu, 0x2c97u, 0x73e7u, 0x73cfu, 0x5bc9u,
    0x79cfu, 0x79efu, 0x7249u, 0x7befu, 0x7bcfu
};

bool TextPixel(uint2 p, uint scale, uint seed, out uint2 cell)
{
    uint2 unit = p / scale;
    cell = unit / uint2(4, 6);
    uint2 local = unit % uint2(4, 6);
    if (local.x >= 3u || local.y >= 5u)
        return false;
    uint bits = Glyphs[Hash2(cell, seed) % 10u];
    return ((bits >> (14u - local.y * 3u - local.x)) & 1u) != 0u;
}

// rgb = display code value, a = HDR multiple of the 80 nit reference.
float4 Hud(uint2 p, uint seed)
{
    float3 color = lerp(float3(0.10, 0.14, 0.20), float3(0.34, 0.30, 0.26),
                        SmoothNoise(p + uint2(Tick, 0), 256u, seed));
    float boost = 2.5;
    uint2 panel = p / uint2(480, 300);
    uint2 local = p % uint2(480, 300);
    uint kind = (panel.x + panel.y) % 4u;

    if (any(local < uint2(16, 16)) || any(local >= uint2(464, 284)))
        return float4(color, boost);
    uint2 q = local - uint2(16, 16);
    if (q.x == 0u || q.y == 0u || q.x == 447u || q.y == 267u)
        return float4(0.0, 1.0, 1.0, boost);

    color *= 0.35;
    uint2 cell;
    if (kind == 0u)
    {
        // Dense small text; one digit cell in sixteen changes every frame.
        uint2 at = q / uint2(4, 6);
        uint changing = (Hash2(at, seed + 7u) & 15u) == 0u ? Tick : 0u;
        if (TextPixel(q, 1u, seed + changing, cell))
            color = Vivid(Hash2(cell / uint2(8, 1), seed + 1u));
    }
    else if (kind == 1u)
    {
        if (TextPixel(q, 4u, seed + Tick / 6u, cell))
        {
            color = Vivid(Hash2(cell, seed + 2u));
            boost = 7.5;
        }
    }
    else if (kind == 2u)
    {
        // Single-pixel lines are the worst case for subsampled chroma.
        if (q.y < 88u)
            color = (q.x & 1u) ? float3(1.0, 0.0, 0.0) : float3(0.0, 0.0, 1.0);
        else if (q.y < 176u)
            color = (q.y & 1u) ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 1.0);
        else if (((q.x + q.y + Tick) % 12u) == 0u)
            color = float3(1.0, 1.0, 0.0);
    }
    else
    {
        // Animated gauges with text beside them.
        uint row = q.y / 24u;
        float phase = (float)((Tick * (1u + row % 3u) + Hash(row + seed) % 240u) % 240u);
        float extent = 40.0 + 200.0 * abs(phase / 120.0 - 1.0);
        if (q.y % 24u < 14u && (float)q.x < extent)
            color = Vivid(Hash(row + seed));
        else if (q.x >= 280u && TextPixel(q - uint2(280, 0), 2u, seed + Tick / 3u, cell))
            color = 1.0;
    }
    return float4(color, boost);
}

float4 DarkGradient(uint2 p, uint seed)
{
    float2 uv = ((float2)p + 0.5) / (float2)Size;
    float shift = (float)(Tick % 1800u) / 1800.0;
    float2 center = float2(0.25 + 0.5 * shift, 0.35 + 0.3 * Unit(seed));
    float2 d = uv - center;
    float glow = saturate(1.0 - 1.6 * dot(d, d));
    float3 color = lerp(float3(0.004, 0.006, 0.012), float3(0.085, 0.070, 0.110), glow);
    color += float3(0.020, 0.030, 0.045) * uv.y;
    color += 0.015 * SmoothNoise(p + uint2(Tick / 2u, 0), 128u, seed);
    return float4(color, 1.0);
}

float4 Motion(uint2 p, uint seed)
{
    // Whole-pixel panning, with one layer moving against another.
    uint2 w = p + uint2(Tick * 12u, Tick * 3u);
    float3 color = lerp(float3(0.12, 0.22, 0.16), float3(0.72, 0.62, 0.42),
                        SmoothNoise(w, 128u, seed));
    color *= 0.70 + 0.30 * SmoothNoise(w, 16u, seed + 1u);
    uint tile = Hash2(w / 96u, seed + 2u);
    if ((tile & 3u) == 0u && all(w % 96u < 72u))
        color = 0.25 * color + 0.75 * HashColor(Hash(tile));
    color *= 0.90 + 0.10 * Unit(Hash2(w, seed + 3u));

    float boost = 2.5;
    [loop]
    for (uint i = 0u; i < 6u; ++i)
    {
        uint h = Hash(seed + 100u + i);
        int2 center = int2((h % 1920u + Tick * (8u + 3u * i)) % 1920u,
                           ((h >> 12) % 1200u + Tick * (5u + 2u * i)) % 1200u);
        int2 d = (int2)p - center;
        int radius = 36 + (int)(i * 10u);
        if (d.x * d.x + d.y * d.y < radius * radius)
        {
            color = Vivid(h) * (0.6 + 0.4 * (float)((d.x + d.y) & 7) / 7.0);
            boost = 5.0;
        }
    }
    return float4(color, boost);
}

float4 Particles(uint2 p, uint seed)
{
    float3 color = 0.10 + 0.12 * SmoothNoise(p, 256u, seed);
    // Fresh grain in every pixel of every frame.
    uint grain = Hash2(p, seed + 1u + Tick);
    color += (HashColor(grain) - 0.5) * 0.10;

    uint2 rising = p + uint2(0, Tick * 6u);
    uint2 cell = rising / 8u;
    uint h = Hash2(cell, seed + 5000u);
    int2 d = (int2)(rising % 8u) - (int2)(2u + (uint2(h, h >> 4) & 3u));
    float boost = 2.5;
    if ((h >> 8) % 100u < 18u && d.x * d.x + d.y * d.y <= (int)((h >> 16) & 3u))
    {
        float flicker = 0.4 + 0.6 * Unit(Hash(h + Tick));
        color = float3(1.0, 0.35 + 0.6 * Unit(h >> 12), 0.15) * flicker;
        boost = 12.5;
    }
    return float4(color, boost);
}

#if HDR
// The test pattern uses BT.2020 primaries, so scRGB also gets negative values.
static const float3x3 Bt2020ToBt709 =
{
     1.660491, -0.587641, -0.072850,
    -0.124550,  1.132900, -0.008349,
    -0.018151, -0.100579,  1.118730
};
#endif

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= Size))
        return;

    uint kind = Scene;
    uint seed = Seed;
    if (Scene == 4u)
    {
        uint cut = Tick / 15u;
        kind = cut % 4u;
        seed = Hash(Seed + 1u + cut);
    }

    float4 value;
    [branch]
    if (kind == 0u)
        value = Hud(id.xy, seed);
    else if (kind == 1u)
        value = DarkGradient(id.xy, seed);
    else if (kind == 2u)
        value = Motion(id.xy, seed);
    else
        value = Particles(id.xy, seed);

    float3 rgb = saturate(value.rgb);
#if HDR
    rgb = mul(Bt2020ToBt709, pow(rgb, 2.2) * value.a);
#endif
    Target[id.xy] = float4(rgb, 1.0);
}
)hlsl";

// Not self-contained: append to fr::capture::kShader (HDR = 0 or 1,
// DRAW_POINTER = 0), so that color conversion, rounding and chroma filters are
// those of the sender. Separate P010 and NV12 plane passes avoid aliasing output
// views. 10-bit codes go to the high bits of each 16-bit component, 8-bit NV12
// codes fill their component.
inline constexpr char planar_shader[] = R"hlsl(
RWTexture2D<uint4> OutputY210 : register(u1);   // Y0 Cb Y1 Cr per pixel pair
RWTexture2D<uint> OutputLuma : register(u2);
RWTexture2D<uint2> OutputChroma : register(u3);

// Same co-sited 1-2-1 chroma as main().
[numthreads(8, 8, 1)]
void mainY210(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= Width / 2 || id.y >= Height)
        return;
    int x = (int)(id.x * 2);
    int y = (int)id.y;
    float3 before = LoadRgb(x - 1, y);
    float3 p0 = LoadRgb(x, y);
    float3 p1 = LoadRgb(x + 1, y);
    uint2 c = QuantC(before, p0, p1);
    OutputY210[id.xy] = uint4(QuantY(p0), c.x, QuantY(p1), c.y) << 6;
}

// Same 2x2 mean chroma as main420().
[numthreads(8, 8, 1)]
void mainP010(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= Width / 2 || id.y >= Height / 2)
        return;
    int x = (int)(id.x * 2);
    int y = (int)(id.y * 2);
    float3 t0 = LoadRgb(x, y);
    float3 t1 = LoadRgb(x + 1, y);
    float3 b0 = LoadRgb(x, y + 1);
    float3 b1 = LoadRgb(x + 1, y + 1);
    uint2 at = id.xy * 2;
    OutputLuma[at] = QuantY(t0) << 6;
    OutputLuma[at + uint2(1, 0)] = QuantY(t1) << 6;
    OutputLuma[at + uint2(0, 1)] = QuantY(b0) << 6;
    OutputLuma[at + uint2(1, 1)] = QuantY(b1) << 6;
}

[numthreads(8, 8, 1)]
void mainP010Chroma(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= Width / 2 || id.y >= Height / 2)
        return;
    int x = (int)(id.x * 2);
    int y = (int)(id.y * 2);
    float3 m = 0.25 * (LoadRgb(x,y) + LoadRgb(x+1,y) + LoadRgb(x,y+1) + LoadRgb(x+1,y+1));
    OutputChroma[id.xy] = QuantC(m, m, m) << 6;
}

// 8-bit limited range, quantized once from the float signal. Rounding the
// 10-bit codes again would move some values by a full step.
uint QuantY8(float3 c)
{
    return (uint)clamp(floor(16.0 + 219.0 * Luma(c) + 0.5), 16.0, 235.0);
}

uint2 QuantC8(float3 m)
{
    float y = Luma(m);
    float2 uv = float2((m.b - y) / ChromaScale.x, (m.r - y) / ChromaScale.y);
    return (uint2)clamp(floor(128.0 + 224.0 * uv + 0.5), 16.0, 240.0);
}

[numthreads(8, 8, 1)]
void mainNV12(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= Width / 2 || id.y >= Height / 2)
        return;
    int x = (int)(id.x * 2);
    int y = (int)(id.y * 2);
    uint2 at = id.xy * 2;
    OutputLuma[at] = QuantY8(LoadRgb(x, y));
    OutputLuma[at + uint2(1, 0)] = QuantY8(LoadRgb(x + 1, y));
    OutputLuma[at + uint2(0, 1)] = QuantY8(LoadRgb(x, y + 1));
    OutputLuma[at + uint2(1, 1)] = QuantY8(LoadRgb(x + 1, y + 1));
}

// Same 2x2 mean chroma as mainP010Chroma().
[numthreads(8, 8, 1)]
void mainNV12Chroma(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= Width / 2 || id.y >= Height / 2)
        return;
    int x = (int)(id.x * 2);
    int y = (int)(id.y * 2);
    OutputChroma[id.xy] = QuantC8(
        0.25 * (LoadRgb(x,y) + LoadRgb(x+1,y) + LoadRgb(x,y+1) + LoadRgb(x+1,y+1)));
}
)hlsl";

// Runs one test and calls report() exactly once. Returns 0 only if every frame
// completed, or the pixel sample was measured, and the report was written.
// Capability queries always fail here. No exception leaves this function.
int run(const Options& options);

} // namespace fr41
