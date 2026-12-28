#include "rt_scene.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace rt_scene {
    namespace detail {
        HRESULT buffer(ID3D12Device5 *device, UINT64 bytes, D3D12_RESOURCE_STATES state,
                       Microsoft::WRL::ComPtr<ID3D12Resource> &result) noexcept {
            const bool upload = state == D3D12_RESOURCE_STATE_GENERIC_READ;
            D3D12_HEAP_PROPERTIES heap {};
            heap.Type = upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_DEFAULT;
            heap.CreationNodeMask = heap.VisibleNodeMask = 1;
            D3D12_RESOURCE_DESC desc {};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = bytes;
            desc.Height = desc.SampleDesc.Count = 1;
            desc.DepthOrArraySize = desc.MipLevels = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (!upload)
                desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            return device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state,
                                                   nullptr, IID_PPV_ARGS(&result));
        }

        void record(ID3D12GraphicsCommandList4 *list,
                    const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS &inputs,
                    ID3D12Resource *result, ID3D12Resource *scratch, bool reuseScratch) noexcept {
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build {};
            build.Inputs = inputs;
            build.DestAccelerationStructureData = result->GetGPUVirtualAddress();
            build.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
            list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
            D3D12_RESOURCE_BARRIER barriers[2] {};
            barriers[0].Type = barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            barriers[0].UAV.pResource = result;
            barriers[1].UAV.pResource = scratch;
            list->ResourceBarrier(reuseScratch ? 2 : 1, barriers);
        }
    } // namespace detail

    void Scene::retain(const Scene &previous, View view, std::span<const Vertex> vertices,
                       std::span<const std::uint32_t> indices) {
        current.view = view;
        current.created = GetTickCount64();
        const auto dot = [](Vertex a, Vertex b) { return a.x*b.x+a.y*b.y+a.z*b.z; };
        if (dot(view.forward,view.forward)<.9f) return;
        // Maximize separation between the saved views, not distance from
        // the current heading. On a return pan the latter evicts the very
        // casters about to enter the frame. Prefer newer views on ties.
        const Caster* choices[3]{};
        UINT count = 0;
        auto consider = [&](const Caster &candidate) {
            const auto &p = candidate.view.origin;
            Vertex d{p.x-view.origin.x,p.y-view.origin.y,p.z-view.origin.z};
            if (!candidate.mesh || dot(d,d)>16 ||
                dot(candidate.view.forward,candidate.view.forward)<.9f) return;
            // The same view can contain different geometry after streaming
            // or motion. Verify every ordered index and rebased position;
            // allow only rounding error in the camera-relative subtraction.
            const auto &data=candidate.data;
            if (data && data->indices.size()==indices.size() && data->vertices.size()==vertices.size() &&
                !indices.empty() && !std::memcmp(indices.data(),data->indices.data(),indices.size_bytes())) {
                const auto &o=data->origin;
                const Vertex shift{o.x-view.origin.x,o.y-view.origin.y,o.z-view.origin.z};
                if (dot(shift,shift)<=16 && std::equal(vertices.begin(),vertices.end(),data->vertices.begin(),
                    [&](const Vertex &x,const Vertex &y) {
                        return std::abs(x.x-(y.x+shift.x))<.00002f && std::abs(x.y-(y.y+shift.y))<.00002f &&
                               std::abs(x.z-(y.z+shift.z))<.00002f;
                    })) {
                    current.data=data;
                    current.mesh=candidate.mesh;
                    return;
                }
            }
            // Expire unconfirmed casters, not immutable geometry that was
            // just verified against every vertex and index of this capture.
            if (current.created-candidate.created>5000) return;
            // A replacement capture from the same pose supersedes the old
            // one. Do not leave a moved object casting a second shadow.
            if (dot(d,d)<.0025f && dot(view.forward,candidate.view.forward)>.99985f) return;
            choices[count++] = &candidate;
        };
        consider(previous.current);
        for (UINT i=0;i<previous.retained;++i) consider(previous.cached[i]);
        if (!current.data && vertices.size_bytes()+indices.size_bytes()<=24*1024*1024) {
            try {
                auto data=std::make_shared<MeshData>();
                data->origin=view.origin;
                data->vertices.assign(vertices.begin(),vertices.end());
                data->indices.assign(indices.begin(),indices.end());
                current.data=std::move(data);
            } catch (const std::bad_alloc &) {} // optional reuse only
        }
        if (!count) return;
        UINT first=0, second=0;
        float best=.995f, farthestSq=0;
        for (UINT i=0;i<count;++i) {
            for (UINT j=i+1;j<count;++j) {
                const auto &a=choices[i]->view, &b=choices[j]->view;
                const float similarity=dot(a.forward,b.forward);
                if (similarity<best) {
                    best=similarity;
                    first=i;
                    second=j;
                } else if (best==.995f) {
                    // Until headings diverge, keep the endpoints of a walk.
                    const Vertex delta{a.origin.x-b.origin.x,a.origin.y-b.origin.y,a.origin.z-b.origin.z};
                    const float distanceSq=dot(delta,delta);
                    if (distanceSq>farthestSq) {
                        farthestSq=distanceSq;
                        first=i;
                        second=j;
                    }
                }
            }
        }
        cached[retained++] = *choices[first];
        if (first!=second) cached[retained++] = *choices[second];
    }

    UINT Scene::viewMask(View camera, ULONGLONG now) const noexcept {
        const auto dot = [](Vertex a, Vertex b) { return a.x*b.x+a.y*b.y+a.z*b.z; };
        auto withinView = [&](const Caster& c, float distanceSq, float cosine) {
            const auto& p = c.view.origin;
            Vertex d{p.x-camera.origin.x,p.y-camera.origin.y,p.z-camera.origin.z};
            const auto a = c.view.forward, b = camera.forward;
            const float norm = dot(a,a)*dot(b,b);
            return dot(d,d) <= distanceSq && norm > 0.01f && dot(a,b) >= cosine*std::sqrt(norm);
        };
        // Only reuse views still present in this TLAS with their own lighting.
        // Prefer the latest capture when overlapping view cones both qualify.
        if (withinView(current,6.25f,.978148f)) return 1; // 12 degrees
        for (UINT i=0;i<retained;++i)
            if (cached[i].colors && now-cached[i].created<=5000 && withinView(cached[i],1.f,.978148f))
                return 4u << i;
        return 0;
    }

    bool Scene::sameSunGeometry(const Scene &other) const noexcept {
        if (!reused || retained!=other.retained) return false;
        // Reuse preserves the BLAS's original world origin. The order and
        // current/history role of the instances don't matter to sun rays.
        auto contains = [&](const Caster &caster) {
            if (caster.mesh==other.current.mesh) return true;
            for (UINT i=0;i<other.retained;++i)
                if (caster.mesh==other.cached[i].mesh) return true;
            return false;
        };
        if (!contains(current)) return false;
        for (UINT i=0;i<retained;++i)
            if (!contains(cached[i])) return false;
        return true;
    }

    Transform Scene::placement() const noexcept {
        Transform t;
        if (current.data) {
            const auto &p=current.data->origin, &q=current.view.origin;
            t.m[0][3]=p.x-q.x; t.m[1][3]=p.y-q.y; t.m[2][3]=p.z-q.z;
        }
        return t;
    }

    void Scene::writeCasters(void *dest) const noexcept {
        for (UINT i=0;i<retained;++i) {
            const auto &p = cached[i].data ? cached[i].data->origin : cached[i].view.origin;
            const auto &q = current.view.origin;
            Transform t;
            t.m[0][3]=p.x-q.x; t.m[1][3]=p.y-q.y; t.m[2][3]=p.z-q.z;
            D3D12_RAYTRACING_INSTANCE_DESC instance{};
            std::memcpy(instance.Transform,t.m,sizeof(t.m));
            instance.InstanceMask = 4u << i;
            instance.AccelerationStructure = cached[i].mesh->GetGPUVirtualAddress();
            std::memcpy(static_cast<std::byte*>(dest)+i*sizeof(instance),&instance,sizeof(instance));
        }
    }

    HRESULT Scene::build(ID3D12Device5 *device, ID3D12GraphicsCommandList4 *list,
                         std::span<const Vertex> vertices, std::span<const std::uint32_t> indices,
                         std::span<const Transform> transforms) noexcept {
        using detail::buffer;
        using detail::record;
        if (top)
            return E_UNEXPECTED;
        if (!device || !list || vertices.empty() || vertices.size() > UINT32_MAX ||
            indices.empty() || indices.size() % 3 ||
            indices.size() / 3 > D3D12_RAYTRACING_MAX_PRIMITIVES_PER_BOTTOM_LEVEL_ACCELERATION_STRUCTURE ||
            transforms.size() > D3D12_RAYTRACING_MAX_INSTANCES_PER_TOP_LEVEL_ACCELERATION_STRUCTURE)
            return E_INVALIDARG;
        if (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT && list->GetType() != D3D12_COMMAND_LIST_TYPE_COMPUTE)
            return E_INVALIDARG;
        Microsoft::WRL::ComPtr<IUnknown> owner, identityDevice;
        HRESULT hr = list->GetDevice(IID_PPV_ARGS(&owner));
        if (FAILED(hr))
            return hr;
        hr = device->QueryInterface(IID_PPV_ARGS(&identityDevice));
        if (FAILED(hr))
            return hr;
        if (owner.Get() != identityDevice.Get())
            return E_INVALIDARG;
        for (const auto &v : vertices)
            if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z))
                return E_INVALIDARG;
        for (auto index : indices)
            if (index >= vertices.size())
                return E_INVALIDARG;
        for (const auto &transform : transforms)
            for (const auto &row : transform.m)
                for (float value : row)
                    if (!std::isfinite(value))
                        return E_INVALIDARG;

        D3D12_FEATURE_DATA_D3D12_OPTIONS5 options {};
        hr = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options));
        if (FAILED(hr))
            return hr;
        if (options.RaytracingTier == D3D12_RAYTRACING_TIER_NOT_SUPPORTED)
            return DXGI_ERROR_UNSUPPORTED;

        // Instance records first for 16-byte alignment. The above count limits bound the
        // combined upload to less than 56 GiB, including 12 bytes per vertex.
        static_assert(sizeof(size_t) == 8 && sizeof(Vertex) == 12);
        const UINT count = transforms.empty() ? 1 : static_cast<UINT>(transforms.size());
        // DXR exposes 24 bits for the first triangle's radiance index.
        const auto triangles = indices.size() / 3;
        if (count - 1 > 0xffffffu / triangles) return E_INVALIDARG;
        if (count > D3D12_RAYTRACING_MAX_INSTANCES_PER_TOP_LEVEL_ACCELERATION_STRUCTURE-retained)
            return E_INVALIDARG;
        const size_t vertexOffset = (count+retained) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
        const size_t indexOffset = vertexOffset + vertices.size_bytes();
        Scene pending;
        pending.reused = current.mesh != nullptr;
        hr = buffer(device, pending.reused ? vertexOffset : indexOffset + indices.size_bytes(),
                    D3D12_RESOURCE_STATE_GENERIC_READ, pending.upload);
        if (FAILED(hr))
            return hr;
        const auto base = pending.upload->GetGPUVirtualAddress();
        D3D12_RAYTRACING_GEOMETRY_DESC geometry {};
        geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
        geometry.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
        geometry.Triangles.VertexBuffer = {base + vertexOffset, sizeof(Vertex)};
        geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        geometry.Triangles.VertexCount = static_cast<UINT>(vertices.size());
        geometry.Triangles.IndexBuffer = base + indexOffset;
        geometry.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
        geometry.Triangles.IndexCount = static_cast<UINT>(indices.size());

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS blas {}, tlas {};
        blas.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
        tlas.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        blas.DescsLayout = tlas.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        blas.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        blas.NumDescs = 1;
        blas.pGeometryDescs = &geometry;
        tlas.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        tlas.NumDescs = count+retained;
        tlas.InstanceDescs = base;

        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO bottomSize {}, topSize {};
        if (!pending.reused) device->GetRaytracingAccelerationStructurePrebuildInfo(&blas, &bottomSize);
        device->GetRaytracingAccelerationStructurePrebuildInfo(&tlas, &topSize);
        const auto scratchSize = (std::max)(bottomSize.ScratchDataSizeInBytes, topSize.ScratchDataSizeInBytes);
        if ((!pending.reused && !bottomSize.ResultDataMaxSizeInBytes) || !topSize.ResultDataMaxSizeInBytes || !scratchSize)
            return E_FAIL;
        constexpr auto state = D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
        if (pending.reused) pending.bottom=current.mesh;
        else hr = buffer(device, bottomSize.ResultDataMaxSizeInBytes, state, pending.bottom);
        if (FAILED(hr))
            return hr;
        hr = buffer(device, topSize.ResultDataMaxSizeInBytes, state, pending.top);
        if (FAILED(hr))
            return hr;
        hr = buffer(device, scratchSize, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, pending.scratch);
        if (FAILED(hr))
            return hr;

        void *data = nullptr;
        const D3D12_RANGE noReads {};
        hr = pending.upload->Map(0, &noReads, &data);
        if (FAILED(hr))
            return hr;
        auto *bytes = static_cast<std::byte *>(data);
        D3D12_RAYTRACING_INSTANCE_DESC instance {};
        instance.AccelerationStructure = pending.bottom->GetGPUVirtualAddress();
        instance.InstanceMask = 1;
        const Transform identity = placement();
        for (UINT i = 0; i < count; ++i) {
            instance.InstanceID = static_cast<UINT>(i * triangles);
            const auto &transform = transforms.empty() ? identity : transforms[i];
            std::memcpy(instance.Transform, transform.m, sizeof(instance.Transform));
            std::memcpy(bytes + i * sizeof(instance), &instance, sizeof(instance));
        }
        writeCasters(bytes+count*sizeof(instance));
        if (!pending.reused) {
            std::memcpy(bytes + vertexOffset, vertices.data(), vertices.size_bytes());
            std::memcpy(bytes + indexOffset, indices.data(), indices.size_bytes());
        }
        pending.upload->Unmap(0, nullptr);

        // No fallible operations after recording starts: the list never references discarded resources.
        if (!pending.reused) record(list, blas, pending.bottom.Get(), pending.scratch.Get(), true);
        record(list, tlas, pending.top.Get(), pending.scratch.Get(), false);
        pending.current = std::move(current);
        pending.current.mesh = pending.bottom;
        pending.cached = std::move(cached);
        pending.retained = retained;
        *this = std::move(pending);
        return S_OK;
    }
} // namespace rt_scene
