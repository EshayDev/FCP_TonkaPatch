#include "rt_radiance.hpp"
#include "log.h"

#include <DirectXPackedVector.h>
#include <algorithm>
#include <climits>
#include <cmath>
#include <memory>
#include <new>

namespace rt_scene {
    namespace {
        using Microsoft::WRL::ComPtr;
        using DirectX::PackedVector::HALF;
        using DirectX::PackedVector::XMConvertHalfToFloat;

        bool acquire(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& desc,
                     Radiance::Texture& texture, Radiance::Texture* pool) {
            if (pool && *pool) {
                D3D11_TEXTURE2D_DESC old{};
                (*pool)->GetDesc(&old);
                ComPtr<ID3D11Device> oldDevice;
                (*pool)->GetDevice(&oldDevice);
                if (oldDevice.Get() == device && old.Width == desc.Width && old.Height == desc.Height &&
                    old.Format == desc.Format && old.Usage == desc.Usage) {
                    texture = *pool;
                    return true;
                }
            }
            if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture))) return false;
            if (pool) *pool = texture;
            return true;
        }

        bool capture(ID3D11DeviceContext* ctx, ID3D11Texture2D* source, D3D11_TEXTURE2D_DESC desc,
                     Radiance::Texture& staging, Radiance::Texture* pool,
                     Radiance::Texture* snapshot = nullptr, Radiance::Texture* localPool = nullptr) {
            if (desc.ArraySize != 1 || desc.SampleDesc.Count != 1) return false;
            ComPtr<ID3D11Device> device, sourceDevice;
            ctx->GetDevice(&device);
            source->GetDevice(&sourceDevice);
            if (sourceDevice.Get() != device.Get()) return false;
            desc.MipLevels = 1;
            desc.Usage = D3D11_USAGE_STAGING;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            desc.BindFlags = desc.MiscFlags = 0;
            if (!acquire(device.Get(), desc, staging, pool)) return false;
            if (snapshot && localPool && localPool != pool && localPool->Get() != source) {
                desc.Usage = D3D11_USAGE_DEFAULT;
                desc.CPUAccessFlags = 0;
                if (acquire(device.Get(), desc, *snapshot, localPool)) {
                    ctx->CopySubresourceRegion(snapshot->Get(), 0, 0, 0, 0, source, 0, nullptr);
                    return true;
                }
            }
            ctx->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, source, 0, nullptr);
            return true;
        }

        Vertex delta(Vertex a, Vertex b) {
            return {a.x - b.x, a.y - b.y, a.z - b.z};
        }

        float dot(Vertex a, Vertex b) {
            return a.x * b.x + a.y * b.y + a.z * b.z;
        }

        Vertex cross(Vertex a, Vertex b) {
            return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
        }

        float confidence(Vertex a, Vertex b, Vertex c, Vertex opposite) {
            // The shared edge cancels when subtracting the two centroids.
            const Vertex span = delta(c, opposite);
            const float distanceSq = dot(span, span) / 9.0f;
            constexpr float radiusSq = 2.0f * 2.0f;
            if (!(distanceSq < radiusSq)) return 0;

            const Vertex edge = delta(b, a);
            const Vertex n = cross(edge, delta(c, a));
            const Vertex m = cross(edge, delta(a, opposite));
            const double product = double(dot(n, n)) * dot(m, m);
            if (!(product > 0 && std::isfinite(product))) return 0;
            const float cosine = float(dot(n, m) / std::sqrt(product));
            if (!(cosine >= 0.9f && std::isfinite(cosine))) return 0;
            return cosine * cosine * (1.0f - distanceSq / radiusSq);
        }

        size_t fillAdjacent(const std::vector<Vertex>& vertices, const std::vector<UINT>& indices,
                            std::vector<float>& rgba) {
            // Capture remaps indices per draw and instance. Require an entire reversed
            // edge, never weld coincident positions across material seams or meshes.
            std::vector<UINT> head(vertices.size(), UINT_MAX), next(indices.size());
            for (UINT i = 0; i < indices.size(); i += 3) {
                if (rgba[4ull * (i / 3) + 3] != 1) continue;
                for (UINT j = i; j < i + 3; ++j) {
                    next[j] = head[indices[j]];
                    head[indices[j]] = j;
                }
            }

            // Only original measurements are linked. Cap work even on high-valence fans.
            size_t filled = 0;
            for (size_t i = 0; i < indices.size(); i += 3) {
                float* dst = rgba.data() + 4 * (i / 3);
                if (dst[3]) continue;
                float sum[3]{}, weight = 0;
                for (UINT k = 0; k < 3; ++k) {
                    const UINT a = indices[i + k], b = indices[i + (k + 1) % 3], c = indices[i + (k + 2) % 3];
                    UINT budget = 16;
                    for (UINT j = head[b]; j != UINT_MAX && budget; j = next[j], --budget) {
                        const UINT corner = j % 3;
                        const UINT* face = indices.data() + (j - corner);
                        if (face[(corner + 1) % 3] != a) continue;
                        const UINT other = face[(corner + 2) % 3];
                        const float w = confidence(vertices[a], vertices[b], vertices[c], vertices[other]);
                        if (w < 0.1f) continue;
                        const float* src = rgba.data() + 4ull * (j / 3);
                        for (UINT channel = 0; channel < 3; ++channel) sum[channel] += src[channel] * w;
                        weight += w;
                        break;
                    }
                }
                if (!weight) continue;
                for (UINT channel = 0; channel < 3; ++channel) dst[channel] = sum[channel] / weight;
                dst[3] = 0.5f;
                ++filled;
            }
            return filled;
        }

    }

    void Radiance::unmap() {
        if (color.pData) owner->Unmap(lighting.Get(), 0);
        if (zBuffer.pData) owner->Unmap(linearDepth.Get(), 0);
        color = {};
        zBuffer = {};
        lighting.Reset();
        snapshot.Reset();
        nextRow = 0;
        linearDepth.Reset();
    }

    HRESULT Radiance::map(ID3D11DeviceContext* ctx, bool meshBusy) {
        if (!lighting || ctx != owner.Get()) return E_UNEXPECTED;
        if (snapshot) {
            // Don't stretch a small scene across six frames. Reclaim bandwidth
            // when the concurrent mesh transfer has already completed.
            constexpr UINT bytesPerPixel = 8;
            const UINT budget = (meshBusy ? 6u : 10u) * 1024 * 1024;
            const UINT rows = (std::max)(1u, budget / (width * bytesPerPixel));
            const UINT top = nextRow;
            const UINT bottom = (std::min)(height, top + rows);
            const D3D11_BOX box{0, top, 0, width, bottom, 1};
            ctx->CopySubresourceRegion(lighting.Get(), 0, 0, top, 0, snapshot.Get(), 0, &box);
            nextRow = bottom;
            if (nextRow == height) snapshot.Reset();
            return S_FALSE;
        }
        auto read = [&](ID3D11Texture2D* source, D3D11_MAPPED_SUBRESOURCE& dst) {
            if (dst.pData) return S_OK;
            D3D11_MAPPED_SUBRESOURCE m{};
            const auto hr = ctx->Map(source, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
            if (hr == S_OK) dst = m;
            return hr == DXGI_ERROR_WAS_STILL_DRAWING ? S_FALSE : hr;
        };
        const auto hr = read(lighting.Get(), color);
        return hr == S_OK ? read(linearDepth.Get(), zBuffer) : hr;
    }

    bool Radiance::depth(ID3D11DeviceContext* ctx, Texture* pool) {
        if (!ctx || linearDepth || ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return false;
        ComPtr<ID3D11ShaderResourceView> view;
        ctx->CSGetShaderResources(0, 1, &view);
        if (!view) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
        view->GetDesc(&srv);
        if (srv.Format != DXGI_FORMAT_R16_FLOAT || srv.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D ||
            srv.Texture2D.MostDetailedMip != 0) return false;
        ComPtr<ID3D11Resource> resource;
        view->GetResource(&resource);
        ComPtr<ID3D11Texture2D> texture;
        if (FAILED(resource.As(&texture))) return false;
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        if (!capture(ctx, texture.Get(), desc, linearDepth, pool)) return false;
        owner = ctx;
        width = desc.Width;
        height = desc.Height;
        return true;
    }

    bool Radiance::light(ID3D11DeviceContext* ctx, ID3D11Texture2D* hdr, Texture* pool, Texture* localPool) {
        if (!hdr || !linearDepth || lighting || ctx != owner.Get()) return false;
        D3D11_TEXTURE2D_DESC desc{};
        hdr->GetDesc(&desc);
        return desc.Width == width && desc.Height == height &&
               (desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || desc.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS) &&
               capture(ctx, hdr, desc, lighting, pool, std::addressof(snapshot), localPool);
    }

    HRESULT Radiance::decode(const float camera[64][4], const std::vector<Vertex>& vertices,
                           const std::vector<UINT>& indices, std::vector<float>& rgba) {
        if (!color.pData || !zBuffer.pData || !camera || indices.size() % 3 != 0) return E_INVALIDARG;
        const float farPlane = camera[31][1];
        if (!(farPlane > 0 && std::isfinite(farPlane))) return E_INVALIDARG;
        auto row = [](const D3D11_MAPPED_SUBRESOURCE& map, UINT y) {
            return reinterpret_cast<const HALF*>(static_cast<const BYTE*>(map.pData) + y * map.RowPitch);
        };

        const size_t triangles = indices.size() / 3;
        if (triangles > rgba.max_size() / 4 || indices.size() > UINT_MAX) return E_OUTOFMEMORY;
        try {
            rgba.assign(triangles * 4, 0.0f);
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }

        auto sample = [&](Vertex p, float* out) {
            // Vertices already have c42 (capture eye) subtracted, so omit VP translation.
            auto clip = [&](UINT i) {
                return p.x * camera[i][0] + p.y * camera[i][1] + p.z * camera[i][2];
            };
            const float z = clip(19);
            if (!(z > 0 && z < farPlane)) return false;
            const float u = (0.5f + 0.5f * clip(16) / z) * width;
            const float v = (0.5f - 0.5f * clip(17) / z) * height;
            if (!(u >= 0 && u < width && v >= 0 && v < height)) return false;
            const UINT x = UINT(u), y = UINT(v);
            const float d = XMConvertHalfToFloat(row(zBuffer, y)[x]);
            if (!(d > 0 && d < 1 && std::abs(d * farPlane - z) <= z * 0.003f)) return false;
            const HALF* pixel = row(color, y) + 4 * x;
            const float r = XMConvertHalfToFloat(pixel[0]);
            const float g = XMConvertHalfToFloat(pixel[1]);
            const float b = XMConvertHalfToFloat(pixel[2]);
            if (!(r >= 0 && g >= 0 && b >= 0 && std::isfinite(r + g + b))) return false;
            out[0] = r;
            out[1] = g;
            out[2] = b;
            out[3] = 1;
            return true;
        };

        size_t matched = 0;
        for (size_t i = 0; i < triangles; ++i) {
            const UINT* tri = indices.data() + 3 * i;
            if (tri[0] >= vertices.size() || tri[1] >= vertices.size() || tri[2] >= vertices.size()) return E_INVALIDARG;
            const Vertex a = vertices[tri[0]], b = vertices[tri[1]], c = vertices[tri[2]];
            const Vertex center{(a.x + b.x + c.x) / 3, (a.y + b.y + c.y) / 3, (a.z + b.z + c.z) / 3};
            float* out = rgba.data() + 4 * i;
            // Try interior points toward each corner if the centroid is hidden or off-screen.
            auto toward = [&](Vertex p) {
                return sample({(p.x + center.x) * 0.5f, (p.y + center.y) * 0.5f, (p.z + center.z) * 0.5f}, out);
            };
            if (sample(center, out) || toward(a) || toward(b) || toward(c)) ++matched;
        }
        if (matched && matched < triangles) {
            try {
                fillAdjacent(vertices, indices, rgba);
            } catch (const std::bad_alloc&) {
                log_line("RT radiance: insufficient memory for adjacency, keeping measurements only");
            }
        }
        return matched ? S_OK : E_FAIL;
    }
}
