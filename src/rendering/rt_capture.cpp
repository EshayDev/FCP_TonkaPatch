#include "rt_capture.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>

namespace rt_scene {
    namespace {
        constexpr UINT capacity = 48 * 1024 * 1024;
        constexpr UINT terrainCapacity = 12 * 1024 * 1024;
        using Microsoft::WRL::ComPtr;

        struct Source {
            ComPtr<ID3D11Buffer> buffer;
            UINT offset{}, size{};
            bool immutable{};

            bool range(UINT64 first, UINT64 bytes, UINT stride = 0) {
                if (!buffer) return false;
                D3D11_BUFFER_DESC desc{};
                buffer->GetDesc(&desc);
                if (first >= desc.ByteWidth) return false;
                const UINT available = desc.ByteWidth - static_cast<UINT>(first);
                if (stride) bytes = (std::min)(bytes, UINT64(available / stride) * stride);
                if (!bytes || bytes > available) return false;
                offset = static_cast<UINT>(first);
                size = static_cast<UINT>(bytes);
                immutable = desc.Usage == D3D11_USAGE_IMMUTABLE;
                return true;
            }

            bool constants(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *extended, UINT slot, UINT bytes) {
                UINT first = 0, length = 4096;
                if (extended) {
                    if (slot) extended->VSGetConstantBuffers1(slot, 1, &buffer, &first, &length);
                    else extended->CSGetConstantBuffers1(slot, 1, &buffer, &first, &length);
                } else if (slot) ctx->VSGetConstantBuffers(slot, 1, &buffer);
                else ctx->CSGetConstantBuffers(slot, 1, &buffer);
                return UINT64(length) * 16 >= bytes && range(UINT64(first) * 16, bytes);
            }

            void copy(ID3D11DeviceContext *ctx, ID3D11Buffer *dst, UINT at) const {
                const D3D11_BOX box{offset, 0, 0, offset + size, 1, 1};
                ctx->CopySubresourceRegion(dst, 0, at, 0, 0, buffer.Get(), 0, &box);
            }
        };
    } // namespace

    bool Capture::begin(ID3D11DeviceContext *ctx, Buffer* pool, Buffer* localPool) {
        *this = {};
        if (!ctx || ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return false;
        ComPtr<ID3D11Device> device;
        ctx->GetDevice(&device);
        CD3D11_BUFFER_DESC desc(capacity + terrainCapacity, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
        if (pool) staging = *pool;
        if (!staging) {
            status = device->CreateBuffer(&desc, nullptr, &staging);
            if (FAILED(status)) return false;
            if (pool) *pool = staging;
        }
        // Snapshot mutable draw inputs immediately, but keep the many small
        // copies GPU-local. Fall back to direct staging on low memory.
        if (localPool) {
            local = *localPool;
            if (!local) {
                desc.Usage = D3D11_USAGE_DEFAULT;
                desc.CPUAccessFlags = 0;
                if (SUCCEEDED(device->CreateBuffer(&desc, nullptr, &local))) *localPool = local;
            }
        }
        ctx->QueryInterface(IID_PPV_ARGS(&extended));
        used = sizeof(camera); // Reserve the first kilobyte for the following SSBC gather.
        status = S_FALSE;
        return true;
    }

    void Capture::draw(ID3D11DeviceContext *ctx, Kind kind, UINT count, UINT instances, UINT first, INT base, UINT start) {
        if (kind != Kind::Terrain) snapshot(ctx, kind, count, instances, first, base, start, {});
    }

    void Capture::terrain(ID3D11DeviceContext *ctx, UINT count, UINT instances, UINT first, INT base,
                          DXGI_FORMAT position, UINT positionOffset, DXGI_FORMAT psize, UINT psizeOffset) {
        if (instances != 1 || count % 3 || terrainStored >= 256 || count > 750000 - terrainIndices) return;
        snapshot(ctx, Kind::Terrain, count, instances, first, base, 0,
                 {0, position, positionOffset, psize, psizeOffset});
    }

    void Capture::snapshot(ID3D11DeviceContext *ctx, Kind kind, UINT count, UINT instances, UINT first, INT base,
                           UINT start, TerrainLayout layout) {
        const bool sector = kind == Kind::Terrain;
        if (status != S_FALSE || !ctx || count < 3 || !instances || kind == Kind::None ||
            (kind == Kind::Single && instances != 1) || (kind == Kind::Array && instances > 5) ||
            (!sector && records.size() - terrainStored >= 16384))
            return;

        Source vb, ib, stream, b2, b3;
        UINT stride, offset;
        ctx->IAGetVertexBuffers(0, 1, &vb.buffer, &stride, &offset);
        // R16 indices can reach at most 65536 records from the adjusted vertex origin.
        layout.stride = stride;
        if (sector ? !layout.valid() : stride != 32) return;
        const INT64 origin = INT64(offset) + INT64(base) * stride;
        if (origin < 0 || !vb.range(origin, 65536 * stride, stride)) return;
        DXGI_FORMAT format;
        ctx->IAGetIndexBuffer(&ib.buffer, &format, &offset);
        if (format != DXGI_FORMAT_R16_UINT || !ib.range(offset + UINT64(first) * 2, UINT64(count) * 2)) return;
        if (sector) {
            if (!b2.constants(ctx, extended.Get(), 2, 10 * 16)) return;
        } else if (kind == Kind::Stream) {
            ctx->IAGetVertexBuffers(1, 1, &stream.buffer, &stride, &offset);
            if (stride != 36 || !stream.range(offset + UINT64(start) * 36, UINT64(instances) * 36)) return;
        } else if (!b3.constants(ctx, extended.Get(), 3, kind == Kind::Array ? instances * 64 - 16 : 32))
            return;
        if (!sector && !b2.constants(ctx, extended.Get(), 2, kind == Kind::Stream ? 16 : kind == Kind::Array ? 32 : 48))
            return;

        // Preflight the whole draw. Never reuse mutable buffers: even identical bindings
        // may have been renamed between draws. Hold immutable sources until finish.
        UINT next = used;
        const auto reserve = [&](const Source &src) -> Slice {
            if (src.immutable) {
                auto it = meshes.find({src.buffer.Get(), src.offset, src.size});
                if (it != meshes.end()) return it->second;
            }
            const Slice slice{next, src.size};
            next += (src.size + 15u) & ~15u;
            return slice;
        };
        if (ib.size > capacity || stream.size > capacity) return;
        Record record{kind, instances, reserve(vb), reserve(ib), reserve(stream), reserve(b2), reserve(b3), layout};
        if (sector ? terrainBytes + (next - used) > terrainCapacity : next - terrainBytes > capacity) return;
        const auto store = [&](const Source &src, Slice slice) {
            if (!slice.size || slice.offset < used) return;
            if (src.immutable) {
                // Immutable bindings can outlive the draw. Retain the resource
                // and issue copies in destination order during readback.
                copies.push_back({src.buffer, src.offset, slice});
                meshes.emplace(Key{src.buffer.Get(), src.offset, src.size}, slice);
            } else {
                src.copy(ctx, local ? local.Get() : staging.Get(), slice.offset);
            }
        };
        try {
            records.push_back(record);
            store(vb, record.vb);
            store(ib, record.ib);
            store(stream, record.stream);
            store(b2, record.b2);
            store(b3, record.b3);
            if (sector) {
                ++terrainStored;
                terrainBytes += next - used;
                terrainIndices += count;
            }
            used = next;
        } catch (const std::bad_alloc &) {
            status = E_OUTOFMEMORY;
        }
    }

    void Capture::finish(ID3D11DeviceContext *ctx) {
        if (status != S_FALSE) return;
        Source cb;
        if (ctx && cb.constants(ctx, extended.Get(), 0, sizeof(camera))) {
            cb.copy(ctx, local ? local.Get() : staging.Get(), 0);
            status = S_OK;
        } else status = E_FAIL;
        meshes.clear();
        extended.Reset();
    }

    HRESULT Capture::map(ID3D11DeviceContext *ctx) {
        if (status != S_OK) return status;
        if (!ctx || !staging) return E_UNEXPECTED;
        if (data) return S_OK;
        // Spread mesh traffic alongside the HDR slices, keeping the
        // previous scene active until the final copy retires.
        if ((local && transferred < used) || nextCopy < copies.size()) {
            constexpr UINT budget = 8 * 1024 * 1024;
            const UINT end = local ? (std::min)(used, transferred + budget) : used;
            // Complete a mesh crossing the boundary once. Its tail stays
            // in the local buffer until the following staging transfer.
            while (nextCopy < copies.size() && copies[nextCopy].destination.offset < end) {
                auto& copy = copies[nextCopy++];
                const D3D11_BOX box{copy.first, 0, 0, copy.first + copy.destination.size, 1, 1};
                ctx->CopySubresourceRegion(local ? local.Get() : staging.Get(), 0,
                    copy.destination.offset, 0, 0, copy.source.Get(), 0, &box);
                copy.source.Reset();
            }
            if (local) {
                const D3D11_BOX range{transferred, 0, 0, end, 1, 1};
                ctx->CopySubresourceRegion(staging.Get(), 0, transferred, 0, 0, local.Get(), 0, &range);
            }
            transferred = end;
            return S_FALSE;
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT hr = ctx->Map(staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return S_FALSE;
        if (FAILED(hr)) return hr;
        data = static_cast<const BYTE *>(mapped.pData);
        return S_OK;
    }

    void Capture::unmap(ID3D11DeviceContext *ctx) {
        if (data) ctx->Unmap(staging.Get(), 0);
        data = nullptr;
        staging.Reset();
        local.Reset();
    }

    HRESULT Capture::decode(Vertex &origin, std::vector<Vertex> &vertices, std::vector<UINT> &indices) {
        if (!data) return E_UNEXPECTED;
        std::memcpy(camera, data, sizeof(camera));
        origin = {camera[42][0], camera[42][1], camera[42][2]};
        vertices.clear();
        indices.clear();
        try {
            if (std::isfinite(origin.x) && std::isfinite(origin.y) && std::isfinite(origin.z)) {
                // Preserve the rigid geometry budget even when terrain is submitted first.
                for (bool sector : {false, true}) {
                    if (sector && !terrainStored) break;
                    for (const auto &r : records) {
                        if ((r.kind == Kind::Terrain) != sector) continue;
                        append({r.kind, r.instances, r.vb.view(data), r.ib.view(data), r.stream.view(data),
                                r.b2.view(data), r.b3.view(data), r.terrain}, origin, vertices, indices);
                    }
                }
            }
            if (indices.empty()) status = E_FAIL;
        } catch (const std::bad_alloc &) {
            vertices.clear();
            indices.clear();
            status = E_OUTOFMEMORY;
        }
        records.clear();
        return status;
    }
} // namespace rt_scene
