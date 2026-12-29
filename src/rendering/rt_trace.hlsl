RaytracingAccelerationStructure scene : register(t0);
Texture2D<float4> worldPosition : register(t1);
Texture2D<float4> worldNormal : register(t2);
StructuredBuffer<float4> triangleRadiance : register(t3);
Texture2D<float4> casterGrid : register(t4);
RaytracingAccelerationStructure previousScene : register(t5);
StructuredBuffer<float4> cachedLight0 : register(t6);
StructuredBuffer<float4> cachedLight1 : register(t7);
RWTexture2D<float4> indirectLighting : register(u0);
RWTexture2D<float4> sunVisibility : register(u1);

cbuffer TraceConstants : register(b0)
{
    uint width, height, frame, samples;
    float aoRadius, giRadius, bias, pad;
    float3 towardSun;
    float sunRadius;
    float3 previousOffset;
    float previousWeight;
    uint sunSources;
    uint cachedAO;
    uint viewMask;
};

static const float pi = 3.14159265359;

// Reconstruct the opacity at the ray hit, not just at the nearest cell.
// Keep clear holes clear and never borrow a distant background's opacity.
float subcellCoverage(int2 texel, float4 center, float3 shadowAxis)
{
    float4 p = casterGrid.Load(int3(texel>>2,0));
    float gap = abs(dot(p.xyz-center.xyz,shadowAxis));
    if (p.w>=3 && center.w>=3) return 1-smoothstep(.7,1.0,gap);
    uint bit = (texel.x&3)+4*(texel.y&3);
    uint2 bytes = uint2(casterGrid.Load(int3((texel>>2)+int2(0,256),0)).xy);
    return (((bytes.x|(bytes.y<<8))>>bit)&1)*(1-smoothstep(0.2,0.6,gap));
}

float gridCoverage(uint primitive, float2 bary, float3 shadowAxis)
{
    uint index = primitive/2;
    int2 cell = int2(index%256,index/256);
    float4 p = casterGrid[cell];
    if (p.w<=1) return 1; // direct geometry without coverage metadata
    // The two triangles have UV corners (00,10,01) and (01,10,11).
    float2 uv = (primitive&1) ? float2(bary.x+bary.y,1-bary.x) : bary;
    float2 pos = 4*(cell+uv)-0.5;
    int2 t = int2(floor(pos));
    float2 f = frac(pos);
    // Inside one 4x4 cell all four depth gaps are zero. Decode the
    // bilinear footprint from one packed mask instead of eight loads.
    int2 local = t - 4*cell;
    [branch] if (all(local >= 0) && all(local < 3))
    {
        if (p.w>=3) return 1;
        uint2 bytes = uint2(casterGrid.Load(int3(cell+int2(0,256),0)).xy);
        uint bits = (bytes.x | (bytes.y<<8)) >> (local.x + 4*local.y);
        float4 taps = float4(bits&1, (bits>>1)&1, (bits>>4)&1, (bits>>5)&1);
        return lerp(lerp(taps.x,taps.y,f.x),lerp(taps.z,taps.w,f.x),f.y);
    }
    float a = subcellCoverage(t,p,shadowAxis);
    float b = subcellCoverage(t+int2(1,0),p,shadowAxis);
    float c = subcellCoverage(t+int2(0,1),p,shadowAxis);
    float d = subcellCoverage(t+1,p,shadowAxis);
    return lerp(lerp(a,b,f.x),lerp(c,d,f.x),f.y);
}

uint hash(uint value)
{
    value ^= value >> 16;
    value *= 0x7feb352du;
    value ^= value >> 15;
    value *= 0x846ca68bu;
    return value ^ (value >> 16);
}

[numthreads(8, 8, 1)]
void main(uint3 dispatchID : SV_DispatchThreadID)
{
    uint2 pixel = dispatchID.xy;
    if (pixel.x >= width || pixel.y >= height)
        return;

    float4 position = worldPosition[pixel];
    float3 normal = worldNormal[pixel].xyz;
    float normalLengthSq = dot(normal, normal);
    float radius = max(aoRadius, giRadius);
    if (!(position.w > 0 && normalLengthSq > 1e-10 && radius > 0) ||
        !all(isfinite(position.xyz)) || !isfinite(normalLengthSq) || samples == 0)
    {
        indirectLighting[pixel] = float4(0, 0, 0, 1);
        sunVisibility[pixel] = float4(1, 0, 0, 0);
        return;
    }

    normal *= rsqrt(normalLengthSq);
    float3 axis = abs(normal.z) < 0.999 ? float3(0, 0, 1) : float3(1, 0, 0);
    float3 tangent = normalize(cross(axis, normal));
    float3 bitangent = cross(normal, tangent);

    // Randomly shift a Hammersley set per pixel and frame.
    uint seed = pixel.y * width + pixel.x + frame * 0x9e3779b9u;
    float2 shift = float2(hash(seed), hash(seed ^ 0x9e3779b9u)) * exp2(-32.0);
    float invSamples = rcp(float(samples));
    uint count, stride;
    if (viewMask == 4) cachedLight0.GetDimensions(count, stride);
    else if (viewMask == 8) cachedLight1.GetDimensions(count, stride);
    else triangleRadiance.GetDimensions(count, stride);
    float3 radianceSum = 0;
    uint blocked = 0;

    RayDesc ray;
    ray.Origin = position.xyz + normal * max(bias, 0.0);
    ray.TMin = 0;
    ray.TMax = radius;
    for (uint i = 0; i < samples; ++i)
    {
        float2 uv = frac(shift + float2(i * invSamples, reversebits(i) * exp2(-32.0)));
        float s, c;
        sincos(2.0 * pi * uv.y, s, c);
        ray.Direction = sqrt(uv.x) * (c * tangent + s * bitangent) + sqrt(1.0 - uv.x) * normal;

        // Both estimators need the closest triangle, even when their radii differ.
        RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
        // Select a single mesh and the corresponding per-triangle HDR buffer.
        query.TraceRayInline(scene, RAY_FLAG_NONE, viewMask, ray);
        while (query.Proceed()) {}
        bool hit = query.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
        float distance = hit ? query.CommittedRayT() : radius + 1;
        // Finish reading the closest hit before starting a second traversal.
        if (hit && giRadius > 0 && distance <= giRadius)
        {
            uint base = query.CommittedInstanceID();
            uint index = base + query.CommittedPrimitiveIndex();
            if (index >= base && index < count)
            {
                float3 outgoing;
                if (viewMask == 4) outgoing = cachedLight0[index].rgb;
                else if (viewMask == 8) outgoing = cachedLight1[index].rgb;
                else outgoing = triangleRadiance[index].rgb;
                if (all(isfinite(outgoing)))
                    radianceSum += max(outgoing, 0.0);
            }
        }
        if (aoRadius > 0 && distance <= aoRadius)
            ++blocked;
        else if (cachedAO && aoRadius > 0)
        {
            // Only fill missing contacts. Never index the current radiance
            // buffer with a primitive from another capture.
            RayDesc contact = ray;
            contact.TMax = min(aoRadius, 1.5);
            RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> prior;
            prior.TraceRayInline(scene, RAY_FLAG_NONE, 13 ^ viewMask, contact);
            while (prior.Proceed()) {}
            if (prior.CommittedStatus() == COMMITTED_TRIANGLE_HIT) ++blocked;
        }
    }

    // Cosine-weighted sampling cancels cos(theta) / PDF to pi. Misses contribute zero.
    indirectLighting[pixel] = float4(radianceSum * (pi * invSamples), (samples - blocked) * invSamples);

    // A light-locked disc avoids screen-space sample rotation crawling
    // across a moving silhouette. No temporal shadow history to trail it.
    // A cascade stores only the front surface. Tracing its depth steps
    // from another angle stretches the silhouette and exposes gaps.
    // Use its projection for shadows, but keep the tiled light ID below.
    float3 shadowAxis = towardSun;
    if (pad == 2 && (sunSources & 2)) {
        float4 horizontal = casterGrid[uint2(254,255)];
        float4 vertical = casterGrid[uint2(255,255)];
        float3 axis = cross(horizontal.xyz,vertical.xyz);
        if (horizontal.w == -1 && vertical.w == -2 && dot(axis,axis)>1e-16) {
            axis = normalize(axis);
            float alignment = dot(axis,towardSun);
            if (abs(alignment) > .5) shadowAxis = alignment < 0 ? -axis : axis;
        }
    }
    float facing = dot(normal, shadowAxis);
    float visibility = 1;
    // A skipped ray is not evidence of an unshadowed receiver. Distance
    // blending happens once, against CHSS, at full resolution.
    if (!(sunRadius > 0 && facing > 0.08 && position.w < 24))
    {
        sunVisibility[pixel] = float4(1, 0, 0, 0);
        return;
    }
    {
        float3 up = abs(shadowAxis.z) < .99 ? float3(0,0,1) : float3(1,0,0);
        float3 u = normalize(cross(up,shadowAxis));
        float3 v = cross(shadowAxis,u);
        // Offset along the ray rather than translating thin shadows sideways.
        ray.Origin = position.xyz;
        ray.TMin = 0.015 + max(bias, 0.015) / facing;
        ray.TMax = 12;
        [unroll] for (int j=0; j<4; ++j)
        {
            float3 delta = (j < 2 ? u : v) * (0.707107 * sunRadius);
            ray.Direction = normalize(shadowAxis + ((j & 1) ? delta : -delta));
            RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> shadow;
            // Keep live cutouts separate during a rigid-scene transition:
            // a new opaque hit must not clip traversal of a moving caster.
            bool rigid = (sunSources&1)!=0;
            uint mask = (sunSources&6) ? 2 : 0;
            if (rigid && previousWeight<=0) mask |= 13;
            shadow.TraceRayInline(scene, RAY_FLAG_NONE, mask, ray);
            float occlusion = 0;
            while (shadow.Proceed()) {
                // A cutout or fading proxy must not hide a solid blocker.
                // Use max, not additive opacity: both proxies can represent
                // the very same caster as the rigid mesh.
                float t = shadow.CandidateTriangleRayT();
                if (t*facing <= 0.04) continue;
                float a = 1-smoothstep(8,12,t);
                if (shadow.CandidateInstanceID()==0xffffff) {
                    a *= smoothstep(0.04,0.15,t*facing);
                    uint prim = shadow.CandidatePrimitiveIndex();
                    if (pad==2 && prim<131072) {
                        if (!(sunSources&2)) continue;
                        // Coverage can only attenuate this candidate.
                        if (a <= occlusion) continue;
                        a *= gridCoverage(prim,shadow.CandidateTriangleBarycentrics(),shadowAxis);
                    } else {
                        if (!(sunSources&4)) continue;
                        // Camera depth cannot certify a distant blocker: it can
                        // disappear at a silhouette or a screen edge. Only use
                        // it for contact. Longer rays rely on world/light data.
                        a *= 1-smoothstep(0.20,0.65,t);
                    }
                }
                occlusion = max(occlusion,a);
                if (occlusion>=1) { shadow.Abort(); break; }
            }
            if (rigid && previousWeight>0 && occlusion<1)
            {
                RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> current, old;
                current.TraceRayInline(scene,RAY_FLAG_NONE,13,ray);
                while (current.Proceed()) {}
                float a = current.CommittedStatus()==COMMITTED_TRIANGLE_HIT ?
                    1-smoothstep(8,12,current.CommittedRayT()) : 0;
                RayDesc prior = ray;
                prior.Origin += previousOffset;
                old.TraceRayInline(previousScene,RAY_FLAG_NONE,13,prior);
                while (old.Proceed()) {}
                float b = old.CommittedStatus()==COMMITTED_TRIANGLE_HIT ?
                    1-smoothstep(8,12,old.CommittedRayT()) : 0;
                occlusion = lerp(max(occlusion,a),max(occlusion,b),previousWeight);
            }
            else if (shadow.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
            {
                float t = shadow.CommittedRayT();
                occlusion = max(occlusion,1-smoothstep(8,12,t));
            }
            visibility -= 0.25 * occlusion;
        }
    }
    // Store the ray direction for validation against the live tiled light.
    float2 oct = towardSun.xy / max(dot(abs(towardSun), 1.0.xxx), 1e-6);
    if (towardSun.z < 0)
        oct = (1 - abs(oct.yx)) * float2(oct.x >= 0 ? 1 : -1, oct.y >= 0 ? 1 : -1);
    sunVisibility[pixel] = float4(visibility, position.w, oct);
}
