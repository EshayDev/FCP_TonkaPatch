#include "diffuse_gi.hpp"
#include "gi.h"
#include "rt_geometry.hpp"
#include "log.h"

#include <cstring>
#include <mutex>
#include <d3dcompiler.h>

namespace diffuse_gi {
    namespace rt = fcp::rendering::rt_geometry;
    // Both variants reconstruct world position from b2 and bind the same
    // G-buffer and sunlight slots. Never inject into the local-only pass.
    bool matches(const void *data, SIZE_T size) {
        constexpr BYTE a[] = {0xe8,0x0a,0x62,0x2a,0x36,0x4f,0xa8,0xe1,0x4d,0x65,0xf0,0x54,0xe4,0xd8,0xc6,0xff};
        constexpr BYTE b[] = {0x95,0x2a,0x5d,0xc8,0x52,0x78,0xcb,0x4d,0xf0,0xa9,0xb8,0x38,0x81,0x15,0x71,0x1b};
        if (!data || (size != 49612 && size != 26572)) return false;
        return !std::memcmp(static_cast<const BYTE *>(data) + 4, size == 49612 ? a : b, sizeof a);
    }

    namespace {
        constexpr auto hdr = DXGI_FORMAT_R16G16B16A16_FLOAT;
        struct Resources {
            ComPtr<ID3D11Device> device;
            ComPtr<ID3D11ComputeShader> gather, composite, trace;
            ComPtr<ID3D11Texture2D> snapshot;
            ComPtr<ID3D11ShaderResourceView> scene, bounce;
            ComPtr<ID3D11UnorderedAccessView> halfOutput;
            bool traceAttempted{};
            Size size{};

            bool compile(const char *entry, ID3D11ComputeShader **out) {
                ComPtr<ID3DBlob> code, errors;
                HRESULT hr = D3DCompile(giSource, std::strlen(giSource), "GI", nullptr, nullptr,
                                        entry, "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
                if (SUCCEEDED(hr))
                    hr = device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, out);
                if (FAILED(hr))
                    log_line("GI: %s unavailable (%08lx) %s", entry, hr,
                             errors ? static_cast<const char *>(errors->GetBufferPointer()) : "");
                return SUCCEEDED(hr);
            }

            bool prepare(ID3D11DeviceContext *ctx, Size extent) {
                ComPtr<ID3D11Device> owner;
                ctx->GetDevice(&owner);
                if (device != owner) {
                    *this = {};
                    device = owner;
                    if (compile("Gather", &gather)) compile("Composite", &composite);
                }
                if (!composite) return false;
                if (size == extent) return halfOutput != nullptr;
                size = extent;
                halfOutput.Reset();
                bounce.Reset();
                scene.Reset();
                snapshot.Reset();
                CD3D11_TEXTURE2D_DESC full(hdr, size.width, size.height, 1, 1, D3D11_BIND_SHADER_RESOURCE);
                CD3D11_TEXTURE2D_DESC half(hdr, (size.width+1)/2, (size.height+1)/2, 1, 1,
                                            D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
                ComPtr<ID3D11Texture2D> light;
                if (FAILED(device->CreateTexture2D(&full, nullptr, &snapshot)) ||
                    FAILED(device->CreateShaderResourceView(snapshot.Get(), nullptr, &scene)) ||
                    FAILED(device->CreateTexture2D(&half, nullptr, &light)) ||
                    FAILED(device->CreateShaderResourceView(light.Get(), nullptr, &bounce)) ||
                    FAILED(device->CreateUnorderedAccessView(light.Get(), nullptr, &halfOutput))) {
                    log_line("GI: scratch allocation failed, keeping native lighting");
                    return false;
                }
                return true;
            }
        };

        bool fullSize(ID3D11ShaderResourceView *srv, Size size) {
            D3D11_TEXTURE2D_DESC d{};
            if (!texture_behind(srv, d) || d.Width != size.width || d.Height != size.height) return false;
            D3D11_SHADER_RESOURCE_VIEW_DESC view{};
            srv->GetDesc(&view);
            return view.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D && !view.Texture2D.MostDetailedMip;
        }
    }

    namespace {
        struct TraceCache {
            std::mutex mutex;
            Resources prepared;
        };
        TraceCache& shaders() { static auto* cache = new TraceCache; return *cache; }
    }

    void prewarm(ID3D11Device* device) {
        auto& cache = shaders();
        {
            std::lock_guard guard(cache.mutex);
            if (cache.prepared.device.Get() == device) return;
        }
        Resources next;
        next.device = device;
        next.compile("TraceGather", &next.trace);
        std::lock_guard guard(cache.mutex);
        cache.prepared = std::move(next);
    }

    void apply(ID3D11DeviceContext *ctx, ID3D11ComputeShader *original, UINT x, UINT y, UINT z) {
        static auto *r = new Resources;
        if (z != 1) return;

        ComPtr<ID3D11UnorderedAccessView> output;
        ctx->CSGetUnorderedAccessViews(0, 1, &output);
        D3D11_TEXTURE2D_DESC d{};
        auto target = texture_behind(output.Get(), d);
        if (!target) return;
        D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
        output->GetDesc(&view);
        Size size{d.Width, d.Height};
        ComPtr<ID3D11ShaderResourceView> shadow, albedo, depth;
        ComPtr<ID3D11Buffer> camera;
        ctx->CSGetShaderResources(5, 1, &shadow);
        ctx->CSGetShaderResources(7, 1, &albedo);
        ctx->CSGetShaderResources(11, 1, &depth);
        ctx->CSGetConstantBuffers(2, 1, &camera);
        if (view.Format != hdr || view.ViewDimension != D3D11_UAV_DIMENSION_TEXTURE2D ||
            d.MipLevels != 1 || d.ArraySize != 1 || d.SampleDesc.Count != 1 ||
            x != (d.Width+7)/8 || y != (d.Height+7)/8 || !shadow || !camera ||
            !fullSize(albedo.Get(), size) || !fullSize(depth.Get(), size)) {
            static bool reported = false;
            if (!reported) log_line("GI: unsupported bindings, UAV %u %ux%u, sun %d camera %d albedo %d depth %d",
                                    view.Format, d.Width, d.Height, !!shadow, !!camera,
                                    fullSize(albedo.Get(), size), fullSize(depth.Get(), size));
            reported = true;
            return;
        }
        rt::light(ctx, target.Get());
        if (!r->prepare(ctx, size)) return;
        if (rt::lighting() && !r->traceAttempted) {
            auto& cache = shaders();
            std::lock_guard guard(cache.mutex);
            const auto& ready = cache.prepared;
            if (ready.device == r->device) {
                r->traceAttempted = true;
                r->trace = ready.trace;
            }
        }
        const bool tracing = rt::hasRadiance() && r->trace;

        // Keep the original b2 binding (including any D3D11.1 range). Only
        // t0..5, u0 and the CS change. No read/write aliases during either pass.
        ID3D11ShaderResourceView *saved[6]{};
        ctx->CSGetShaderResources(0, 6, saved);
        ctx->CSSetUnorderedAccessViews(0, 1, r->halfOutput.GetAddressOf(), nullptr);
        ctx->CopyResource(r->snapshot.Get(), target.Get());
        ID3D11ShaderResourceView *inputs[]{r->scene.Get(), depth.Get(), albedo.Get(), nullptr,
                                          rt::lighting(), rt::positions()};
        ctx->CSSetShaderResources(0, 6, inputs);
        ctx->CSSetShader(tracing ? r->trace.Get() : r->gather.Get(), nullptr, 0);
        ctx->Dispatch((size.width+15)/16, (size.height+15)/16, 1);
        ctx->CSSetUnorderedAccessViews(0, 1, output.GetAddressOf(), nullptr);
        ctx->CSSetShaderResources(3, 1, r->bounce.GetAddressOf());
        ctx->CSSetShader(r->composite.Get(), nullptr, 0);
        ctx->Dispatch(x, y, 1);
        ctx->CSSetShaderResources(0, 6, saved);
        ctx->CSSetShader(original, nullptr, 0);
        for (auto *srv : saved) if (srv) srv->Release();
    }
}
