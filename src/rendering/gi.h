#pragma once

inline constexpr char giSource[] = R"GI(
Texture2D<float4> lit : register(t0);
Texture2D<float> depth : register(t1);
Texture2D<float4> material : register(t2);
Texture2D<float4> bounce : register(t3);
Texture2D<float4> rays : register(t4);
Texture2D<float4> receivers : register(t5);
RWTexture2D<float4> outputTexture : register(u0);

cbuffer Tile : register(b2)
{
    float4 invX : packoffset(c0);
    float4 invY : packoffset(c1);
    float4 invZ : packoffset(c2);
    float4 invW : packoffset(c3);
    float4 extent : packoffset(c5);
};

// Native e80a622a / 952a5dc8 pixel centres and inverse VP dot products.
// Store clip w rather than device depth to retain useful precision in FP16.
float4 surface(int2 p)
{
    float z = depth.Load(int3(p, 0));
    float2 ndc = (p + 0.5) * extent.zw * float2(2, -2) + float2(-1, 1);
    float4 h = float4(ndc, z, 1);
    float w = dot(invW, h);
    if (!(z > 0 && z < 1 && w > 1e-5)) return 0;
    // Subtract the perspective eye in homogeneous space. The z column
    // cancels, so adjacent pixels don't subtract large world positions.
    float3 eye = float3(invX.z, invY.z, invZ.z) / invW.z;
    float3 rayX = float3(invX.x, invY.x, invZ.x) - eye * invW.x;
    float3 rayY = float3(invX.y, invY.y, invZ.y) - eye * invW.y;
    float3 rayZ = float3(invX.w, invY.w, invZ.w) - eye * invW.w;
    return float4(rayX * ndc.x + rayY * ndc.y + rayZ, 1) / w;
}

float3 tangentAt(int2 p, int2 step, float4 center)
{
    float4 a = surface(p + step);
    float4 b = surface(p - step);
    // Choose the nearer depth neighbour rather than spanning a silhouette.
    if (a.w > 0 && (b.w == 0 || abs(a.w - center.w) < abs(b.w - center.w)))
        return a.xyz - center.xyz;
    return b.w > 0 ? center.xyz - b.xyz : 0;
}

float3 geometricNormal(int2 p, float4 center)
{
    float3 dx = tangentAt(p, int2(1, 0), center);
    float3 dy = tangentAt(p, int2(0, 1), center);
    float3 n = cross(dx, dy);
    if (dot(n, center.xyz) > 0) n = -n;
    return n * rsqrt(max(dot(n, n), 1e-20));
}

float3 reflectance(int2 p)
{
    // GBufferT0 carries Y and alternating Co/Cg. Reconstruct the missing
    // component with the native luma weights. Metalness needs another MRT.
    float2 yc = material.Load(int3(p, 0)).xy;
    float4 y, c;
    int2 hi = int2(extent.xy) - 1;
    int2 offsets[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
    [unroll] for (int i = 0; i < 4; ++i)
    {
        int2 q = p + offsets[i];
        int axis = i / 2;
        float2 tap = q[axis] > 0 && q[axis] < hi[axis] ? material.Load(int3(q, 0)).xy : yc;
        y[i] = tap.x;
        c[i] = tap.y;
    }
    float4 weights = rcp(0.1 + 10 * abs(y - yc.x));
    float other = dot(weights, c) / dot(weights, 1.0.xxxx);
    float2 chroma = ((p.x ^ p.y) & 1) ? float2(other, yc.y) : float2(yc.y, other);
    chroma -= 127.0 / 255.0;
    float3 rgb = saturate(yc.x + float3(chroma.x - chroma.y, chroma.y, -chroma.x - chroma.y));
    return rgb * rgb;
}

float peak(float3 v) { return max(v.x, max(v.y, v.z)); }

[numthreads(8, 8, 1)]
void TraceGather(uint3 id : SV_DispatchThreadID)
{
    int2 p = id.xy * 2;
    if (any(p >= int2(extent.xy))) return;
    float z = receivers.Load(int3(id.xy, 0)).w;
    float3 irradiance = rays.Load(int3(id.xy, 0)).rgb;
    outputTexture[id.xy] = float4(irradiance / 3.14159265, z);
}

[numthreads(8, 8, 1)]
void Gather(uint3 id : SV_DispatchThreadID)
{
    int2 p = id.xy * 2;
    if (any(p >= int2(extent.xy))) return;
    float4 center = surface(p);
    if (center.w <= 0 || center.w > 80)
    {
        outputTexture[id.xy] = 0;
        return;
    }

    float3 n = geometricNormal(p, center);
    float3 eye = float3(invX.z, invY.z, invZ.z) / invW.z;
    float pixelSize = 2 * extent.w * center.w * length(float3(invX.y, invY.y, invZ.y) - eye * invW.y);
    // A fixed pixel cap misses the facing wall at close range. Sample out
    // to a fraction of the viewport, retaining short taps at the centre.
    const float range = 5.0;
    float radius = max(4, min(range / max(pixelSize, 1e-5), extent.y * 0.48));
    float angle = 6.2831853 * frac(52.982 * frac(dot(id.xy, float2(0.06711, 0.00584))));
    float2 dir = float2(cos(angle), sin(angle));
    float3 sum = 0;
    float support = 0;
    const int samples = 32;
    [loop] for (int i = 0; i < samples; ++i)
    {
        dir = float2(-0.737369 * dir.x - 0.675490 * dir.y, 0.675490 * dir.x - 0.737369 * dir.y);
        float t = (i + 0.5) / samples;
        int2 q = p + int2(round(dir * (2 + radius * t * (0.45 + 0.55 * t))));
        float4 source = surface(q);
        float3 delta = source.xyz - center.xyz;
        float d2 = dot(delta, delta);
        if (source.w <= 0 || d2 < 0.0001 || d2 >= range * range) continue;
        float3 L = delta * rsqrt(d2);
        float receiver = saturate(dot(n, L) - 0.04);
        if (receiver <= 0) continue;

        // Reject intervening foreground geometry at the projected midpoint.
        float mid = surface((p + q) >> 1).w;
        float expected = 2 * center.w * source.w / (center.w + source.w);
        if (mid > 0 && mid + max(0.08, 2 * pixelSize) < expected) continue;
        float emitter = saturate(dot(geometricNormal(q, source), -L));
        float3 color = max(lit.Load(int3(q, 0)).rgb, 0);
        // The snapshot includes specular. Reject hot, isolated highlights
        // against nearby lit colour and roll off bright patches uniformly.
        float3 nearby = max(lit.Load(int3(q + int2(1, 0), 0)).rgb,
                            lit.Load(int3(q + int2(0, 1), 0)).rgb);
        float power = peak(color);
        if (!(power <= 0.25 + 4 * peak(nearby))) continue;
        // The projected footprint already undersamples grazing emitters.
        // Soften their cosine without admitting backs or coplanar taps.
        float weight = receiver * sqrt(emitter) * (1 - d2 / (range * range));
        sum += color * (weight / (1 + power * 0.25));
        support += weight;
    }
    // Limit dense corners to the weighted mean incoming radiance. Sparse
    // hits must still cover part of the hemisphere to contribute fully.
    float3 irradiance = sum / max(support, samples * 0.075);
    outputTexture[id.xy] = float4(irradiance * saturate((80 - center.w) / 20), center.w);
}

float3 resolveBounce(int2 p, float3 original)
{
    float3 added = 0;
    float z = surface(p).w;
    if (z > 0 && z < 80)
    {
        float3 sum = 0;
        float total = 0;
        [unroll] for (int y = -1; y <= 1; ++y)
        [unroll] for (int x = -1; x <= 1; ++x)
        {
            int2 q = (p >> 1) + int2(x, y);
            float4 tap = bounce.Load(int3(q, 0));
            float2 offset = q - p * 0.5;
            float dz = (tap.w - z) / max(0.015, 0.006 * z);
            float weight = tap.w > 0 ? exp2(-dot(offset, offset) - dz * dz) : 0;
            sum += tap.rgb * weight;
            total += weight;
        }
        // Avoid amplifying weak matches at depth breaks. Apply the receiver
        // colour at full resolution and keep native lighting luminance in A.
        float3 extra = reflectance(p) * sum / max(total, 0.25);
        float limit = 0.035 + 0.4 * max(0, peak(original));
        added = extra * min(1, limit / max(peak(extra), 1e-5));
    }
    return added;
}

[numthreads(8, 8, 1)]
void Composite(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= uint2(extent.xy))) return;
    float4 original = lit.Load(int3(id.xy, 0));
    outputTexture[id.xy] = float4(original.rgb + resolveBounce(id.xy, original.rgb), original.a);
}
)GI";
