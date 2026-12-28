#pragma once

inline constexpr char rtReceiver[] = R"(
cbuffer Viewport : register(b0)
{
    float4 invX : packoffset(c0);
    float4 invY : packoffset(c1);
    float4 viewX : packoffset(c12);
    float4 viewY : packoffset(c13);
    float4 viewZ : packoffset(c14);
    float4 clipDistances : packoffset(c31);
    float4 eye : packoffset(c42);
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
cbuffer Scene : register(b3)
{
    float4 origin;
};
Texture2D<float> depth : register(t0);
Texture2D<float4> normals : register(t2);
RWTexture2D<float4> worldPosition : register(u0);
RWTexture2D<float4> worldNormal : register(u1);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint2 pixel = id.xy * 2;
    if (any(pixel >= uint2(sizeAndInverse.xy))) return;

    float z = depth.Load(int3(pixel, 0)) * clipDistances.y;
    float3 camera = eye.xyz - origin.xyz;
    if (!(z > 0 && z <= 60 && dot(camera, camera) <= 12 * 12))
    {
        worldPosition[id.xy] = 0;
        worldNormal[id.xy] = 0;
        return;
    }

    float2 uv = (pixel + 0.5) * sizeAndInverse.zw;
    float2 ndc = uv * float2(2, -2) + float2(-1, 1);
    float2 ray = ndc * projection.xy + float2(invX.w, invY.w);
    // Rotate the negative-Z view ray back into the scene's world-space basis.
    float3 direction = ray.x * viewX.xyz + ray.y * viewY.xyz - viewZ.xyz;
    worldPosition[id.xy] = float4(camera + direction * z, z);
    worldNormal[id.xy] = float4(normals.Load(int3(pixel, 0)).xyz * 2 - 1, 0);
}
)";
