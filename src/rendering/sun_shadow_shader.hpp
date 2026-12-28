#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "shader_code.h"

namespace sun_shadow
{
// Primal shadersobj.dat: deferred sun visibility PS only. The volumetric CS and
// forward lighting shaders also read cascades but have different outputs.
inline int variant(const void* dxbc, std::size_t size)
{
    struct Entry { unsigned size, flags; std::uint32_t checksum[4]; };
    // Flags: 1 terrain atlas, 2 vista, 4 clouds, 8 classification.
    static constexpr Entry entries[] = {
        {19164,  0, {0x615bf8e1, 0xf0c29469, 0x7d04d23e, 0xe84e290e}},
        {21468,  1, {0x2bf8a0e2, 0x5ae6b938, 0x1326c6d4, 0x124e90de}},
        {20980,  2, {0x904bc78b, 0xc86ad944, 0xd504330e, 0x0b756726}},
        {23280,  3, {0xa5391cbf, 0xd6c6828a, 0x96184fee, 0xa25d46dc}},
        {21588,  4, {0xe0f174f8, 0x4b3e2792, 0x405ebb47, 0xe76ac749}},
        {23888,  5, {0x72fd15e7, 0xd0ce190b, 0x038e4a4f, 0x1c7a0de1}},
        {23428,  6, {0xdece7352, 0x08cf9add, 0x8d8d2909, 0x24300a99}},
        {25700,  7, {0x2db3b14b, 0xba14f55f, 0xe2bbc5a9, 0x50d96288}},
        {19440,  8, {0x63493ce9, 0xe9c1e009, 0x8cdd9f2a, 0x0623996e}},
        {21860, 12, {0x79963d54, 0x8a3b6d98, 0xa3730edb, 0xebfb5f01}},
    };
    if (!dxbc || size < 20 || std::memcmp(dxbc, "DXBC", 4)) return -1;
    for (const auto& entry : entries)
        if (size == entry.size && !std::memcmp(static_cast<const char*>(dxbc) + 4,
                                               entry.checksum, sizeof(entry.checksum)))
            return entry.flags;
    return -1;
}

inline constexpr char source[] = R"hlsl(
#ifndef SUN_RADIUS
// Effective tangent of the sun's angular radius, including atmospheric spread.
#define SUN_RADIUS 0.006
#endif
#ifndef MAX_RADIUS
#define MAX_RADIUS 5.5
#endif

Texture2D<float> depthMap : register(t0);
SamplerState depthSampler : register(s0);
Texture2DArray<float> cascades : register(t1);
SamplerComparisonState shadowSampler : register(s1);
cbuffer Viewport : register(b0) {
    float4 viewRange : packoffset(c31);
    float4 depthParams : packoffset(c33);
    float4 camera : packoffset(c42);
    float4 shadowParams : packoffset(c55);
};
cbuffer Lighting : register(b1) {
    float4 rows[9] : packoffset(c8);
    float4 mapSize : packoffset(c18);
};
#if ATLAS
cbuffer Reconstruction : register(b3) { float4 invView[4]; };
#else
cbuffer Reconstruction : register(b2) { float4 invView[4]; };
#endif
#if CLASSIFIED
Texture2D<float> classification : register(t2);
#endif

#if CLOUD
SamplerState skySampler : register(s2);
#if ATLAS || CLASSIFIED
Texture2D<float4> clouds : register(t3);
#else
Texture2D<float4> clouds : register(t2);
#endif
#if ATLAS
cbuffer Sky : register(b4)
#else
cbuffer Sky : register(b3)
#endif
{ float4 sky[6]; };

float cloudVisibility(float3 world)
{
    float3 p = world - sky[2].xyz;
    float3 dir = normalize(-sky[3].xyz);
    float b = dot(p, dir);
    float3 q = normalize(p + dir * (sqrt(max(0, b*b + sky[0].z*sky[0].z - dot(p,p))) - b));
    float2 uv = float2(frac(-atan2(q.y,q.x) / 3.14159265) + sky[0].y * 0.3, 1 - saturate(q.z) * 0.915);
    // All five native cloud permutations store shadow opacity in alpha.
    float opacity = clouds.SampleLevel(skySampler, uv, 0).a * sky[4].y;
    float strength = lerp(sky[4].z, sky[4].w, smoothstep(sky[5].x, sky[5].y, length(p)));
    return 1 - opacity * opacity * strength;
}
#endif

float3 project(float4 p, int i)
{
    return float3(dot(p,rows[i]), dot(p,rows[i+1]), dot(p,rows[i+2]));
}

bool inside(float3 p)
{
    p.z -= 0.001;
    return all(p >= 0) && all(p <= 1);
}

float edgeFade(float3 p)
{
    float3 edge = min(p, 1-p);
    return saturate(10 * min(edge.x, min(edge.y, edge.z)));
}

// Native near-to-middle transitions always use nine taps, even when the
// middle split is also the final one. Non-near pixels run native code.
float middleSun(float3 p)
{
    float2 grid = p.xy * mapSize.xy + 0.5;
    float2 f = frac(grid);
    float2 base = floor(grid) - 0.5;
    float2 weights[3] = {4 - 3*f, float2(7,7), 1 + 3*f};
    float2 offsets[3] = {-2 + (3 - 2*f)/weights[0], (3 + f)/7, 2 + f/weights[2]};
    float sum = 0;
    [unroll] for (int row=0; row<3; ++row)
    [unroll] for (int col=0; col<3; ++col)
    {
        float2 uv = (base + float2(offsets[col].x,offsets[row].y)) * mapSize.zw;
        sum += weights[col].x * weights[row].y *
                      cascades.SampleCmpLevelZero(shadowSampler, float3(uv,1), p.z);
    }
    return sum / 144;
}

float filteredSun(float3 p, float kernel[8], float norm, int pairs)
{
    float2 grid = p.xy * mapSize.xy + 0.5;
    float2 f = frac(grid), base = floor(grid) - 0.5;
    float2 uv[7], weights[7];
    [unroll] for (int j=0; j<pairs; ++j)
    {
        // Fold adjacent comparisons into one bilinear PCF lookup, including
        // the subtexel phase. No stochastic rotation or hard-centre overlay.
        int k = 2*j - (pairs-1);
        float a = kernel[abs(k-1)], b = kernel[abs(k)], c = kernel[abs(k+1)];
        float2 right = lerp(c,b,f);
        weights[j] = lerp(b,a,f) + right;
        uv[j] = (base + k + right / max(weights[j],1e-6)) * mapSize.zw;
    }
    float visibility = 0;
    [unroll] for (int row=0; row<pairs; ++row)
    [unroll] for (int col=0; col<pairs; ++col)
    {
        float2 tap = float2(uv[col].x, uv[row].y);
        visibility += weights[col].x * weights[row].y *
                      cascades.SampleCmpLevelZero(shadowSampler, float3(tap,0), p.z);
    }
    return visibility / (norm*norm);
}

// Contact-hardening soft shadows: search for blockers, estimate the penumbra
// in light space, then filter visibility. Use a regular texel grid rather
// than screen-space noise so this works without a temporal AA pass.
// https://wojtsterna.com/wp-content/uploads/2023/02/contact_hardening_soft_shadows.pdf
// https://github.com/GPUOpen-Effects/ShadowFX
float filterSun(float3 p, float3 dx, float3 dy, out float polarity)
{
    const int slice = 0, i = 0;
    float3 x = project(float4(dx,0),i), y = project(float4(dy,0),i);
    float det = x.x*y.y - x.y*y.x;
    float2 slope = float2(x.z*y.y - x.y*y.z, x.x*y.z - x.z*y.x)
                 * mapSize.zw * (abs(det) > 1e-14 ? rcp(det) : 0);
    // Orthographic sun: convert depth separation to lateral texels with
    // the ratio of projection row lengths, independent of cascade extent.
    float scale = max(1e-6, length(rows[i].xyz) * mapSize.x / max(length(rows[i+2].xyz), 1e-8));
    slope = clamp(slope, -2 / scale, 2 / scale);
    float2 center = p.xy * mapSize.xy;
    float2 extent = min(center, mapSize.xy-center) - 0.5;
    // Limit the projected blur on magnified receivers. A fixed texel
    // radius otherwise grows to many screen pixels near the camera.
    float2 tx = x.xy * mapSize.xy, ty = y.xy * mapSize.xy;
    float footprint = abs(tx.x*ty.y - tx.y*ty.x) * rsqrt(max(1e-10, max(dot(tx,tx),dot(ty,ty))));
    float cap = clamp(7 * footprint, 4.0, MAX_RADIUS);
    float limit = max(0, min(cap, min(extent.x,extent.y)));
    // Probe one texel at a reference safely away from its stored depth. The
    // comparison sampler defines which side is lit, even for reversed depth.
    float2 probe = clamp(floor(center), 0, mapSize.xy-1);
    float stored = cascades.Load(int4(probe,slice,0));
    float reference = stored < 0.5 ? 0.75 : 0.25;
    float test = cascades.SampleCmpLevelZero(shadowSampler, float3((probe+0.5)*mapSize.zw,slice), reference);
    polarity = (test > 0.5) == (stored > reference) ? 1 : -1;

    // Cover the outer diagonals too. Estimate the mean separation before
    // clamping, so a few close leaves don't erase a high canopy's penumbra.
    const int2 probes[25] = {
        int2(0,0), int2(-2,0), int2(2,0), int2(0,-2), int2(0,2),
        int2(-2,-2), int2(-2,2), int2(2,-2), int2(2,2),
        int2(-6,0), int2(6,0), int2(0,-6), int2(0,6),
        int2(-4,-4), int2(-4,4), int2(4,-4), int2(4,4),
        int2(-5,-2), int2(-5,2), int2(5,-2), int2(5,2),
        int2(-2,-5), int2(-2,5), int2(2,-5), int2(2,5)
    };
    float sum = 0, weight = 0;
    [unroll] for (int j=0; j<25; ++j)
    {
        float2 cell = clamp(probe + probes[j], 0, mapSize.xy-1);
        float2 offset = cell + 0.5 - center;
        float z = j == 0 ? stored : cascades.Load(int4(cell,slice,0));
        float gap = polarity * (p.z + dot(offset,slope) - z);
        float influence = saturate((gap * scale * SUN_RADIUS + 3.5 - length(offset)) * 0.5);
        influence = gap > 1.0/65535 ? influence : 0;
        sum += gap * influence;
        weight += influence;
    }
    // Orthographic cascades: physical gap times light angle, not the
    // perspective depth ratio used for local lights. Keep thin casters
    // legible by reducing spread when only a few probes support it.
    float radius = min(limit, scale * SUN_RADIUS * sum / max(weight, 1e-6));
    radius *= lerp(0.62, 1.0, smoothstep(4, 12, weight));
    // Approximate convolution with a solar disk by adding its per-axis
    // variance (r^2/4) to Primal's native kernel. At contact use the
    // exact original weights. Normalize after truncation to conserve light.
    const float native[8] = {16,12,5,1,0,0,0,0};
    float result = 1;
    [branch] if (radius <= 0.15)
    {
        result = filteredSun(p, native, 52, 4);
    }
    else
    {
        float kernel[8] = {0,0,0,0,0,0,0,0};
        float norm = 0;
        float variance = 82.0/52 + 0.25 * radius * radius;
        float spread = smoothstep(0.15, 1.25, radius);
        [unroll] for (int n=0; n<=6; ++n)
        {
            kernel[n] = lerp(native[n], 16 * exp(-0.5*n*n/variance), spread);
            norm += kernel[n] * (n == 0 ? 1 : 2);
        }
        result = filteredSun(p, kernel, norm, 7);
    }
    return result;
}

// A caster can leave the close split before its receiver reaches the blend
// band. Use current wider-map coverage, not screen history, so moving away
// from a tree or removing a caster cannot leave stale silhouettes.
float coverMissingCasters(float visibility, float3 p, float polarity)
{
    float edge = smoothstep(0.0, 0.5, edgeFade(p));
    float texel = mapSize.z / max(length(rows[3].xyz), 1e-8);
    // Reject the ground itself and small depth mismatches on sloped terrain.
    p.z -= polarity * max(0.15, 3 * texel) * length(rows[5].xyz);
    if (!inside(p) || edge <= 0) return visibility;
    // Keep bilinear footprints one texel apart. A wider gap splits the
    // response of a one-texel branch into two dark ridges during a strafe.
    float2 d = 0.5 * mapSize.zw;
    float wider = 0;
    [unroll] for (int y=-1; y<=1; y+=2)
    [unroll] for (int x=-1; x<=1; x+=2)
        wider += cascades.SampleCmpLevelZero(shadowSampler, float3(p.xy + float2(x,y)*d,1), p.z);
    wider *= 0.25;
    return visibility - edge * 0.85 * max(0, visibility - wider);
}

float4 main(centroid noperspective float4 pos : SV_Position, float4 tex : TEXCOORD0) : SV_Target
{
#if CLASSIFIED
    float mask = classification[int2(pos.xy)];
    if (!(mask > -1 && mask <= 0)) discard;
#endif
    float depth = depthMap.SampleLevel(depthSampler, tex.xy, 0);
    float linearDepth = rcp(depthParams.x + depthParams.y * depth);
    float z = 1 - (viewRange.y - viewRange.x*viewRange.y/(linearDepth*viewRange.z)) * viewRange.w;
    float4 clipPos = float4(tex.xy * float2(2,-2) + float2(-1,1), z, 1);
    float3 relative = float3(dot(clipPos,invView[0]),dot(clipPos,invView[1]),dot(clipPos,invView[2])) / dot(clipPos,invView[3]);
    float4 world = float4(relative + camera.xyz,1);
    float3 dx = ddx(relative), dy = ddy(relative);
    float3 nearP = project(world,0);
    // This discard is a branch marker. spliceNative replaces it with the
    // original shader body, including its return, before creating the PS.
    if (!inside(nearP) || shadowParams.z < 1) discard;
    float polarity;
    float result = filterSun(nearP,dx,dy,polarity);
    float3 middleP = project(world,3);
    [branch] if (inside(middleP) && result > 0)
        result = coverMissingCasters(result,middleP,polarity);
    float fade = edgeFade(nearP);
    [branch] if (fade < 1)
        result = lerp(middleSun(middleP),result,fade);
#if CLOUD
    result *= cloudVisibility(world.xyz);
#endif
    return result.xxxx;
}
)hlsl";

// Use the game's declarations and run its entire unmodified program on
// non-near pixels. Both paths start with fresh temps and end with RET.
inline Numbers spliceNative(const void* data, SIZE_T size, ID3DBlob* nearCode, bool classified)
{
    auto native = shader_read(data, size);
    auto nearPS = shader_read(nearCode->GetBufferPointer(), nearCode->GetBufferSize());
    const size_t code = shader_find_code(native), custom = shader_find_code(nearPS);
    if (!code || !custom) return {};
    const size_t end = shader_code_end(native, code), stop = shader_code_end(nearPS, custom);
    constexpr UINT discardOp = 13, ifOp = 31, endIf = 21, ret = 62;
    size_t temps = 0, local = 0, marker = 0;
    unsigned discards = 0;
    for (size_t i = code + 4, n; i < end; i += n) {
        n = shader_instruction_length(native, i, end);
        if (!n) return {};
        if (native[i] == instruction(DECLARE_TEMPORARIES, 2)) temps = i;
    }
    for (size_t i = custom + 4, n; i < stop; i += n) {
        n = shader_instruction_length(nearPS, i, stop);
        if (!n || kind_of(nearPS[i]) == CUSTOM_DATA) return {};
        if (nearPS[i] == instruction(DECLARE_TEMPORARIES, 2)) local = i;
        if (kind_of(nearPS[i]) == discardOp) {
            marker = i;
            ++discards;
        }
    }
    if (!temps || !local || marker <= local || discards != (classified ? 2u : 1u) ||
        native[end-1] != instruction(ret,1) || nearPS[stop-1] != instruction(ret,1)) return {};
    // DISCARD and IF share their condition operand and zero/nonzero test bit.
    nearPS[marker] = (nearPS[marker] & ~0x7ffu) | ifOp;
    const auto split = marker + shader_instruction_length(nearPS, marker, stop);
    native[temps+1] = (std::max)(native[temps+1], nearPS[local+1]);
    native.insert(native.begin()+end, instruction(endIf,1));
    native.insert(native.begin()+end+1, nearPS.begin()+split, nearPS.begin()+stop);
    native.insert(native.begin()+temps+2, nearPS.begin()+local+2, nearPS.begin()+split);
    shader_finish(native, code, static_cast<UINT>(native.size() - size/4));
    return native;
}
}
