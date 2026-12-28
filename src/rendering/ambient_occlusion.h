#pragma once

// Single-pass adaptation of Intel XeGTAO's horizon search and visibility integral.
// https://github.com/GameTechDev/XeGTAO/blob/master/Source/Rendering/Shaders/XeGTAO.hlsli
// Copyright (C) 2016-2021, Intel Corporation. SPDX-License-Identifier: MIT
// GTAO has independent history. Both native SSBC filters supply their final
// powered visibility to the contact resolve below.
static constexpr char AMBIENT_OCCLUSION_SOURCE[] = R"(
cbuffer Viewport : register(b0)
{
    float4 viewX : packoffset(c12);
    float4 viewY : packoffset(c13);
    float4 viewZ : packoffset(c14);
    float4 clipDistances : packoffset(c31);
};
cbuffer SSBC : register(b1)
{
    float4 projection;
    float4 sizeAndInverse;
    float4 params0;
    float4 params1;
    float4 quad;
    float4 temporal;
};
Texture2D<float> depth : register(t0);
Texture2D<float4> noise : register(t1);
Texture2D<float4> normals : register(t2);
Texture2D<float2> motion : register(t4);
Texture2D<float> history : register(t5);
Texture2D<float4> traced : register(t6);
Texture2D<float4> receivers : register(t7);
SamplerState nullBorder : register(s1);
RWTexture2D<float> result : register(u0);

float3 positionAt(float2 uv, float z)
{
    return float3((uv * float2(2, -2) + float2(-1, 1)) * projection.xy, -1) * z;
}

float horizon(int2 pixel, float3 center, float3 view, float tangentCos, float invRadius)
{
    // Out-of-bounds loads return zero. Treat missing geometry as open sky.
    float z = depth.Load(int3(pixel, 0)) * clipDistances.y;
    float3 delta = positionAt((pixel + 0.5) * sizeAndInverse.zw, z) - center;
    float distanceSquared = max(dot(delta, delta), 1e-12);
    float inverseDistance = rsqrt(distanceSquared);
    float weight = saturate(2 - 2 * distanceSquared * inverseDistance * invRadius);
    return lerp(tangentCos, dot(delta, view) * inverseDistance, z > 0 ? weight : 0);
}

float visibility(uint2 pixel, float2 uv, float z, float3 world, out float3 bent)
{
    float3 normal = float3(dot(world, viewX.xyz), dot(world, viewY.xyz), dot(world, viewZ.xyz));
    normal *= rsqrt(max(dot(normal, normal), 1e-6));
    float3 center = positionAt(uv, z);
    float3 view = normalize(-center);
    // Bias towards the eye to avoid self-shadowing on nearly coplanar depth samples.
    center *= 0.9998;
    // Restrict the horizon to nearby geometry. Leave broad shading to SSBC.
    float radius = max(min(z * params0.z * 0.5, 0.8), 1e-5);
    float2 pixelsPerUnit = sizeAndInverse.xy / (2 * projection.xy * z);
    float2 random = noise.Load(int3(pixel & 3, 0)).xy * 2 - 1;
    float2 rotation = float2(dot(random.yx, temporal.xy), dot(random, float2(-temporal.x, temporal.y)));
    float angle = atan2(rotation.y, rotation.x + 1e-7);
    float phase = frac(dot(random, float2(5.3983, 7.4421)));
    float sum = 0, unoccluded = 0;
    float3 moment = 0, openMoment = 0;
    [loop] for (int slice = 0; slice < 3; ++slice)
    {
        float2 direction;
        sincos(angle + slice * 1.04719755, direction.y, direction.x);
        float3 axis = normalize(cross(view, float3(direction, 0)));
        float3 tangent = cross(axis, view);
        // Project the normal into this slice. Keep its length folded into the arc integral.
        float nx = dot(normal, tangent);
        float nz = saturate(dot(normal, view));
        float sinN = nx * rsqrt(max(nx * nx + nz * nz, 1e-8));
        float2 open = float2(-sinN, sinN);
        float2 horizons = open;
        float2 stepVector = direction * float2(1, -1) * pixelsPerUnit;
        float span = max(abs(stepVector.x), abs(stepVector.y));
        float2 ray = stepVector / max(span, 1e-6);
        float extent = max(1, span * min(radius, z * 0.1));
        [unroll] for (int step = 0; step < 3; ++step)
        {
            float t = (step + phase) / 3;
            int2 offset = int2(round(ray * (1 + (extent - 1) * t * t)));
            horizons.x = max(horizons.x, horizon(int2(pixel) + offset, center, view, open.x, rcp(radius)));
            horizons.y = max(horizons.y, horizon(int2(pixel) - offset, center, view, open.y, rcp(radius)));
        }
        // Use the known cosines to evaluate the double-angle terms without another sincos.
        float2 cosH = clamp(horizons, -1, 1);
        float2 sinSquared = saturate(1 - cosH * cosH);
        float2 sinH = sqrt(sinSquared);
        float2 signedArc = (acos(cosH) - cosH * sinH) * float2(1, -1);
        float2 arcs = nz * sinSquared + nx * signedArc;
        sum += (arcs.x + arcs.y) * 0.5;
        // First moment of the same visible arcs: integrate direction times
        // dot(normal, direction) * abs(sin(theta)). Drop the common 1/3.
        float mixed = sinH.x * sinSquared.x - sinH.y * sinSquared.y;
        float cosineSum = cosH.x + cosH.y;
        float cubeSum = dot(cosH * cosH, cosH);
        moment += tangent * (nx * (4 - 3 * cosineSum + cubeSum) + nz * mixed)
                + view * (nz * (2 - cubeSum) + nx * mixed);
        openMoment += tangent * (4 * nx) + view * (2 * nz);
        // Normalize against these same three open slices. Otherwise even a flat
        // wall darkens near the edges of a wide field of view.
        unoccluded += nz + nx * asin(clamp(sinN, -1, 1));
        phase = frac(phase + 0.618034);
    }
    float ao = unoccluded > 1e-5 ? saturate(sum / unoccluded) : 1;
    // Remove the open-slice moment before rotating back to world space.
    // This avoids a spurious bend from perspective-skewed slice spacing.
    float3 delta = moment - openMoment * ao;
    delta -= normal * dot(delta, normal);
    float3 offset = delta.x * viewX.xyz + delta.y * viewY.xyz + delta.z * viewZ.xyz;
    bent = world + offset / max(6 * ao, 0.5);
    return ao;
}

uint packBent(float3 n, uint2 pixel)
{
    // Leave bit 23 clear: AO bytes 127 and 255 would otherwise turn the
    // R32_FLOAT history payload into NaNs. Dither the 11x11 octahedral grid
    // spatially so the resolve can recover sub-cell directions.
    n /= max(dot(abs(n), float3(1, 1, 1)), 1e-6);
    float2 oct = n.z >= 0 ? n.xy : (1 - abs(n.yx)) * (n.xy >= 0 ? 1 : -1);
    float2 jitter = frac(52.982 * frac(float2(dot(pixel, float2(.06711, .00584)),
                                                dot(pixel, float2(.00584, .06711)))));
    uint2 q = uint2(saturate(oct * 0.5 + 0.5) * 10 + jitter);
    // Zero is reserved for stock SSBC data if gather replacement failed.
    return 1 + q.x + 11 * q.y;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint2 pixel = id.xy;
    if (any(pixel >= uint2(sizeAndInverse.xy))) return;
    float2 uv = (pixel + 0.5) * sizeAndInverse.zw;
    float raw = depth.Load(int3(pixel, 0));
    float z = raw * clipDistances.y;
    float fade = 1 - saturate((z - params1.z) * params1.w);
    float ao = 1;
    float3 world = normals.Load(int3(pixel, 0)).xyz * 2 - 1;
    float3 bent = world;
    if (z > 0 && fade > 0.01)
    {
        ao = lerp(1, visibility(pixel, uv, z, world, bent), fade);
        // A partial scene can add a missing blocker but cannot certify open space.
        int2 q = pixel >> 1;
        // Average the four-ray estimates before applying the one-sided
        // contact correction. Avoid snapping a blade to one 2x2 sample.
        uint rw,rh;
        receivers.GetDimensions(rw,rh);
        if (rw && rh) {
            float sum=0, weight=0;
            [unroll] for (int y=-1;y<=1;++y)
            [unroll] for (int x=-1;x<=1;++x) {
                int2 tap=q+int2(x,y);
                int2 d=2*tap-int2(pixel);
                float2 kernel=max(0,3-abs(d));
                float rtZ=receivers.Load(int3(tap,0)).w;
                float3 n=normals.Load(int3(2*tap,0)).xyz*2-1;
                float dz=abs(rtZ-z)/max(0.03,0.008*z);
                float a=kernel.x*kernel.y*(1-smoothstep(0.25,1,dz))*
                    smoothstep(0.55,0.95,dot(n,world))*(rtZ>0);
                sum+=a*traced.Load(int3(tap,0)).w;
                weight+=a;
            }
            float confidence=smoothstep(0,12,weight);
            ao=lerp(ao,min(ao,sum/max(weight,1e-5)),0.65*fade*confidence);
        }
        bent = lerp(world, bent, fade);
        float2 velocity = motion.Load(int3(pixel, 0));
        float2 previous = uv + velocity;
        uint packed = asuint(history.SampleLevel(nullBorder, previous, 0));
        float oldDepth = f16tof32(packed & 0xffff);
        float oldAO = (packed >> 24) / 255.0;
        float change = abs(oldDepth - raw) / raw;
        float blend = saturate(temporal.z + temporal.w * change);
        // A fast pan can preserve depth while exposing different occluders.
        // Shorten RT history only where motion or a large residual warrants it.
        if (rw && rh) {
            float motionPx = length(velocity * sizeAndInverse.xy);
            blend = max(blend, max(0.45*smoothstep(2,16,motionPx),
                                   0.35*smoothstep(0.12,0.32,abs(oldAO-ao))));
        }
        float2 edge = min(previous, 1 - previous) * sizeAndInverse.xy;
        if (oldDepth > 0 && !any((edge < 20) & (abs(velocity) * sizeAndInverse.xy > 2)))
            ao = lerp(oldAO, ao, blend);
    }
    // This is an R32_FLOAT view of a bit payload, not a numerical float conversion.
    result[pixel] = asfloat(f32tof16(raw) | (packBent(bent, pixel) << 16)
                          | (uint(round(saturate(ao) * 255)) << 24));
}
)";

static constexpr char AMBIENT_OCCLUSION_DENOISE_SOURCE[] = R"(
cbuffer SSBC : register(b0)
{
    float4 projection;
    float4 sizeAndInverse;
    float4 params0;
};
Texture2D<float> gathered : register(t0);
Texture2D<float4> ssbc : register(t1);
RWTexture2D<float4> original : register(u0);
RWTexture2D<float4> directional : register(u1);

// One 8x8 tile with a two-pixel apron. Decode each history texel once.
groupshared float depths[144];
groupshared float4 signals[144];

float3 unpackBent(uint code)
{
    if (code == 0 || code > 121) return 0;
    --code;
    float2 oct = float2(code % 11, code / 11) * 0.2 - 1;
    float3 n = float3(oct, 1 - abs(oct.x) - abs(oct.y));
    n.xy -= saturate(-n.z) * (n.xy >= 0 ? 1 : -1);
    return normalize(n);
}

// Use the shallower one-sided slope; a foreground silhouette must not
// predict a ramp down into the background.
float slope(int i, int stride)
{
    float a = depths[i] - depths[i - stride];
    float b = depths[i + stride] - depths[i];
    if (a * b <= 0) return 0; // A local extremum may be a thin branch.
    return abs(a) < abs(b) ? a : b;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    int2 size = int2(sizeAndInverse.xy);
    for (uint k = lane; k < 144; k += 64)
    {
        int2 p = int2(group.xy * 8) + int2(k % 12, k / 12) - 2;
        uint bits = asuint(gathered.Load(int3(clamp(p, 0, size - 1), 0)));
        depths[k] = f16tof32(bits & 65535);
        signals[k] = float4(unpackBent((bits >> 16) & 127), (bits >> 24) / 255.0);
    }
    GroupMemoryBarrierWithGroupSync();
    if (any(id.xy >= uint2(size))) return;
    int i = 26 + (lane / 8) * 12 + lane % 8;
    float z = depths[i];
    float2 gradient = float2(slope(i, 1), slope(i, 12));
    float tolerance = rcp(max(z * 0.006, 1e-8));
    float4 center = signals[i];
    float4 sum = 0;
    float total = 0;
    [unroll] for (int y = -2; y <= 2; ++y)
    [unroll] for (int x = -2; x <= 2; ++x)
    {
        int j = i + y * 12 + x;
        float4 sampleValue = signals[j];
        float residual = depths[j] - z - dot(gradient, float2(x, y));
        float depthWeight = saturate(1 - abs(residual) * tolerance);
        float alignment = any(center.xyz) ? saturate(2 * dot(center.xyz, sampleValue.xyz) - 1) : 1;
        float spatial = exp2(-0.5 * (x*x + y*y));
        float weight = spatial * depthWeight * alignment;
        sum += weight * sampleValue;
        total += weight;
    }
    // Only add contact contrast missing from the native result. Never
    // brighten SSBC or multiply two estimates of the same obstruction.
    float contact = pow(saturate(sum.w / total), params0.x);
    float base = ssbc.Load(int3(id.xy, 0)).a;
    float missing = max(0, base - contact);
    float ao = base - 0.55 * missing * smoothstep(0.02, 0.12, missing);
    original[id.xy] = float4(0, 0, 0, ao);
    directional[id.xy] = float4(any(center.xyz) ? normalize(sum.xyz) * 0.5 + 0.5 : 0, ao);
}
)";
