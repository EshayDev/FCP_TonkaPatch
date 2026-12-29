#include "rt_surface.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <d3dcompiler.h>

namespace rt_scene {
    namespace {
        constexpr UINT casterCells = 256 * 256;
        constexpr char shader[] = R"(
Texture2D<float4> worldPosition : register(t1);
Texture2D<float4> casters : register(t2);
RWStructuredBuffer<float3> vertices : register(u0);
cbuffer Grid : register(b0) {
    uint2 cells, extent;
    float3 sun;
    uint count;
};

void triangleAt(uint first, float3 a, float3 b, float3 c, bool valid) {
    // DXR inactive triangles have NaN X. Always overwrite stale slots.
    float3 empty = float3(asfloat(0x7fc00000u), 0, 0);
    vertices[first] = valid ? a : empty;
    vertices[first+1] = valid ? b : empty;
    vertices[first+2] = valid ? c : empty;
}

bool live(float4 p) {
    return all(isfinite(p)) && p.w > 0 && p.w <= 24;
}

void cameraTriangle(uint first, float4 a, float4 b, float4 c, bool continuous) {
    float nearZ = min(a.w, min(b.w, c.w));
    float farZ = max(a.w, max(b.w, c.w));
    bool valid = continuous && live(a) && live(b) && live(c) && farZ - nearZ <= 0.025 + 0.025 * nearZ;
    triangleAt(first, a.xyz, b.xyz, c.xyz, valid);
}

// The grid skips several receiver pixels. Two unrelated blades can have
// similar depths but open space between them. Test the intervening depth
// before allowing a triangle to cast a shadow across that gap.
bool edgeOK(uint2 a, uint2 b, float za, float zb) {
    uint2 p = (a+b)/2;
    if (all(p==a) || all(p==b)) return true;
    float2 span = float2(b)-float2(a);
    float f = dot(float2(p)-float2(a),span)/max(1,dot(span,span));
    float expected = lerp(za,zb,f);
    float actual = worldPosition[p].w;
    return actual>0 && abs(actual-expected)<0.012+0.004*expected;
}

float gap(float4 a, float4 b) {
    return live(a) && live(b) ? abs(a.w - b.w) : 1e6;
}

[numthreads(64,1,1)]
void main(uint i : SV_DispatchThreadID) {
    if (i >= count) return;
    uint first = 6 * i;
    uint cameraCells = cells.x * cells.y;
    uint lightCells = count - cameraCells;
    if (i < lightCells) {
        uint j = i;
        float4 p = casters[uint2(j % 256, j / 256)];
        float4 horizontal = casters[uint2(254,255)];
        float4 vertical = casters[uint2(255,255)];
        float3 u = horizontal.xyz, v = vertical.xyz;
        if (horizontal.w == -1 && vertical.w == -2) {
            float2 residual = casters[uint2(j % 256, j / 256 + 256)].zw;
            p.xyz += u*residual.x + v*residual.y;
            // Cover the remaining sub-millimetre axis and world-space
            // rounding at shared edges, without filling foliage cutouts.
            // The sun disc samples rays up to .00425 radians off-axis.
            // Close the projected step between solid neighbours only;
            // never expand a partially covered leaf into its cutout.
            float pad = p.w == 4 ? .0016 : 0;
            u *= 1.005 + pad * rsqrt(max(dot(u,u),1e-12));
            v *= 1.005 + pad * rsqrt(max(dot(v,v),1e-12));
        } else {
            float3 n = normalize(sun);
            float3 axis = abs(n.z) < 0.99 ? float3(0,0,1) : float3(0,1,0);
            u = normalize(cross(axis,n));
            v = cross(n,u) * p.w;
            u *= p.w;
        }
        bool valid = p.w > 0 && all(isfinite(p)) && all(isfinite(u)) && all(isfinite(v)) && dot(sun,sun) > 0;
        triangleAt(first, p.xyz-u-v, p.xyz+u-v, p.xyz-u+v, valid);
        triangleAt(first+3, p.xyz-u+v, p.xyz+u-v, p.xyz+u+v, valid);
        return;
    }
    uint2 cell = uint2((i-lightCells) % cells.x, (i-lightCells) / cells.x);
    uint2 lo = cell * extent / cells;
    uint2 hi = (cell+1) * extent / cells;
    float4 a = worldPosition[lo], b = worldPosition[uint2(hi.x,lo.y)];
    float4 c = worldPosition[uint2(lo.x,hi.y)], d = worldPosition[hi];
    uint2 tr=uint2(hi.x,lo.y), bl=uint2(lo.x,hi.y);
    bool top=edgeOK(lo,tr,a.w,b.w), bottom=edgeOK(bl,hi,c.w,d.w);
    bool left=edgeOK(lo,bl,a.w,c.w), right=edgeOK(tr,hi,b.w,d.w);
    // Prefer the continuous diagonal so one missing corner needn't discard both faces.
    if (gap(a,d) < gap(b,c)) {
        bool diag=edgeOK(lo,hi,a.w,d.w);
        cameraTriangle(first, a,b,d,top && right && diag);
        cameraTriangle(first+3, a,d,c,left && bottom && diag);
    } else {
        bool diag=edgeOK(tr,bl,b.w,c.w);
        cameraTriangle(first, a,b,c,top && left && diag);
        cameraTriangle(first+3, c,b,d,right && bottom && diag);
    }
}
)";

        auto bottomInputs(const D3D12_RAYTRACING_GEOMETRY_DESC &mesh) {
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
            inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
            inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
            inputs.NumDescs = 1;
            inputs.pGeometryDescs = &mesh;
            return inputs;
        }

        auto topInputs(D3D12_GPU_VIRTUAL_ADDRESS instances) {
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
            inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
            inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
            inputs.NumDescs = 4; // rigid, dynamic, up to two retained rigid views
            inputs.InstanceDescs = instances;
            return inputs;
        }
    }

#define SURFACE_CHECK(expr) do { const HRESULT hr_ = (expr); if (FAILED(hr_)) return hr_; } while (false)
    HRESULT Surface::initialize(ID3D12Device5 *device, ID3D12Resource *positions, ID3D12Resource *casters) {
        const auto desc = positions->GetDesc();
        if (desc.Width < 2 || desc.Height < 2) return E_INVALIDARG;
        constexpr UINT budget = 80000;
        const UINT x = static_cast<UINT>(desc.Width) - 1, y = desc.Height - 1;
        columns = (std::min)(x, static_cast<UINT>(std::sqrt(double(budget) * x / y)));
        rows = (std::min)(y, budget / columns);
        const auto dll = GetModuleHandleW(L"d3d12.dll");
        const auto serialize = dll ? std::bit_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(
            GetProcAddress(dll, "D3D12SerializeRootSignature")) : nullptr;
        if (!serialize) return E_NOINTERFACE;
        const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 1, 0, 0};
        D3D12_ROOT_PARAMETER p[3]{};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[0].Constants = {0, 0, 8};
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[1].DescriptorTable = {1, &range};
        p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        p[2].Descriptor = {0, 0};
        const D3D12_ROOT_SIGNATURE_DESC signature{3, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        Microsoft::WRL::ComPtr<ID3DBlob> blob, code;
        SURFACE_CHECK(serialize(&signature, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
        SURFACE_CHECK(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                 IID_PPV_ARGS(&root)));
        SURFACE_CHECK(D3DCompile(shader, sizeof(shader)-1, nullptr, nullptr, nullptr, "main", "cs_5_0",
                                 D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_IEEE_STRICTNESS, 0, &code, nullptr));
        D3D12_COMPUTE_PIPELINE_STATE_DESC cs{};
        cs.pRootSignature = root.Get();
        cs.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        SURFACE_CHECK(device->CreateComputePipelineState(&cs, IID_PPV_ARGS(&state)));
        const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
                                           D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        SURFACE_CHECK(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&views)));
        auto cpu = views->GetCPUDescriptorHandleForHeapStart();
        device->CreateShaderResourceView(positions, nullptr, cpu);
        cpu.ptr += device->GetDescriptorHandleIncrementSize(hd.Type);
        device->CreateShaderResourceView(casters ? casters : positions, nullptr, cpu);

        geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
        geometry.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
        auto &tri = geometry.Triangles;
        tri.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        tri.VertexCount = columns * rows * 6;
        tri.VertexBuffer.StrideInBytes = sizeof(Vertex);
        auto blas = bottomInputs(geometry);
        auto tlas = topInputs(0);
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO b{}, t{};
        device->GetRaytracingAccelerationStructurePrebuildInfo(&blas, &b);
        device->GetRaytracingAccelerationStructurePrebuildInfo(&tlas, &t);
        if (!b.ResultDataMaxSizeInBytes || !t.ResultDataMaxSizeInBytes) return E_FAIL;
        if (casters) {
            tri.VertexCount += casterCells * 6;
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO extra{};
            device->GetRaytracingAccelerationStructurePrebuildInfo(&blas, &extra);
            if (!extra.ResultDataMaxSizeInBytes) return E_FAIL;
            b.ResultDataMaxSizeInBytes = (std::max)(b.ResultDataMaxSizeInBytes, extra.ResultDataMaxSizeInBytes);
            b.ScratchDataSizeInBytes = (std::max)(b.ScratchDataSizeInBytes, extra.ScratchDataSizeInBytes);
        }
        constexpr auto as = D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
        SURFACE_CHECK(detail::buffer(device, b.ResultDataMaxSizeInBytes, as, combined.bottom));
        SURFACE_CHECK(detail::buffer(device, t.ResultDataMaxSizeInBytes, as, combined.top));
        SURFACE_CHECK(detail::buffer(device, (std::max)(b.ScratchDataSizeInBytes, t.ScratchDataSizeInBytes),
                                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS, combined.scratch));
        SURFACE_CHECK(detail::buffer(device, tri.VertexCount * sizeof(Vertex), D3D12_RESOURCE_STATE_COMMON, vertices));
        tri.VertexBuffer.StartAddress = vertices->GetGPUVirtualAddress();
        return S_OK;
    }

    HRESULT Surface::prepare(ID3D12Device5 *device, const Scene &rigid,
                             Microsoft::WRL::ComPtr<ID3D12Resource> &instances) const {
        if (!vertices) return S_FALSE;
        D3D12_RAYTRACING_INSTANCE_DESC pair[4]{};
        const Transform identity{};
        for (auto &instance : pair) std::memcpy(instance.Transform, identity.m, sizeof(identity.m));
        pair[0].InstanceMask = 1;
        const auto placement = rigid.placement();
        std::memcpy(pair[0].Transform,placement.m,sizeof(placement.m));
        pair[0].AccelerationStructure = rigid.bottom->GetGPUVirtualAddress();
        pair[1].InstanceMask = 2;
        pair[1].InstanceID = 0xffffff;
        pair[1].AccelerationStructure = combined.bottom->GetGPUVirtualAddress();
        // A zero acceleration structure denotes an inactive DXR instance.
        rigid.writeCasters(pair+2);
        Microsoft::WRL::ComPtr<ID3D12Resource> upload;
        SURFACE_CHECK(detail::buffer(device, sizeof(pair), D3D12_RESOURCE_STATE_GENERIC_READ, upload));
        void *data{};
        const D3D12_RANGE noReads{};
        SURFACE_CHECK(upload->Map(0, &noReads, &data));
        std::memcpy(data, pair, sizeof(pair));
        upload->Unmap(0, nullptr);
        instances = std::move(upload);
        return S_OK;
    }
#undef SURFACE_CHECK

    const Scene &Surface::record(ID3D12GraphicsCommandList4 *list, ID3D12Resource *instances,
                                 const Parameters &params) const {
        const UINT count = columns * rows + (params.pad == 2 ? casterCells : 0);
        const struct {
            UINT x, y, width, height;
            float sx, sy, sz;
            UINT total;
        } grid{columns, rows, params.width-1, params.height-1, params.sunX, params.sunY, params.sunZ, count};
        // Each submit waits for the preceding D3D11/12 fence round trip. The vertex
        // buffer decays to COMMON between ExecuteCommandLists and promotes to UAV.
        auto *heap = views.Get();
        list->SetDescriptorHeaps(1, &heap);
        list->SetComputeRootSignature(root.Get());
        list->SetPipelineState(state.Get());
        list->SetComputeRoot32BitConstants(0, 8, &grid, 0);
        list->SetComputeRootDescriptorTable(1, views->GetGPUDescriptorHandleForHeapStart());
        list->SetComputeRootUnorderedAccessView(2, vertices->GetGPUVirtualAddress());
        list->Dispatch((count + 63) / 64, 1, 1);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {vertices.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                              D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        list->ResourceBarrier(1, &barrier);
        auto mesh = geometry;
        mesh.Triangles.VertexCount = count * 6;
        detail::record(list, bottomInputs(mesh), combined.bottom.Get(), combined.scratch.Get(), true);
        detail::record(list, topInputs(instances->GetGPUVirtualAddress()), combined.top.Get(), combined.scratch.Get(), false);
        return combined;
    }
}
