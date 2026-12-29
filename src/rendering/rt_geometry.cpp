#include "rt_geometry.hpp"
#include "log.h"
#include "shader_code.h"
#include "rt_capture.hpp"
#include "rt_bridge.hpp"
#include "rt_receiver.h"
#include "rt_radiance.hpp"
#include "rt_opaque.hpp"
#include "rt_sun.hpp"
#include "rt_casters.hpp"
#include "diffuse_gi.hpp"
#include <type_traits>
#include <d3dcompiler.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <future>
#include <chrono>
#include <cmath>
#include <unordered_map>
#include <memory>
#include <mutex>
#include <safetyhook/inline_hook.hpp>

namespace fcp::rendering::rt_geometry {
namespace {
    // Keep identifiers on the actual objects: pointer reuse and concurrent
    // shader creation need no lifetime tracking. Resolve DXBC hashes against
    // shadersobj.dat rather than retaining copies of every game shader.
    constexpr GUID tagId{0xe4572006,0x9952,0x44ae,{0xbf,0x32,0x68,0x1b,0xf2,0x4f,0x86,0x60}};
    struct Element {
        char semantic[40];
        UINT index, slot, format, offset, perInstance, step;
    };
    struct Layout {
        UINT count;
        Element elements[D3D11_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT];
    };
    using CreateLayout = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_INPUT_ELEMENT_DESC*,
        UINT, const void*, SIZE_T, ID3D11InputLayout**);
    CreateLayout createLayout;

    HRESULT STDMETHODCALLTYPE layoutHook(ID3D11Device* device, const D3D11_INPUT_ELEMENT_DESC* desc,
                                         UINT count, const void* code, SIZE_T size, ID3D11InputLayout** out) {
        const HRESULT hr = createLayout(device, desc, count, code, size, out);
        Layout layout{};
        if (SUCCEEDED(hr) && out && *out && desc && count <= std::size(layout.elements)) {
            layout.count = count;
            for (UINT i = 0; i < count; ++i) {
                const auto& d = desc[i];
                auto& e = layout.elements[i];
                e = {{}, d.SemanticIndex, d.InputSlot, static_cast<UINT>(d.Format), d.AlignedByteOffset,
                     static_cast<UINT>(d.InputSlotClass), d.InstanceDataStepRate};
                if (d.SemanticName) strncpy_s(e.semantic, d.SemanticName, _TRUNCATE);
            }
            (*out)->SetPrivateData(tagId, sizeof layout, &layout);
        }
        return hr;
    }

    struct VertexTag {
        rt_scene::Kind kind;
        bool validated;
    };
    template<class Shader>
    HRESULT (STDMETHODCALLTYPE* createShader)(ID3D11Device*, const void*, SIZE_T,
                                              ID3D11ClassLinkage*, Shader**);
    template<class Shader>
    HRESULT STDMETHODCALLTYPE shaderHook(ID3D11Device* device, const void* data, SIZE_T size,
                                          ID3D11ClassLinkage* linkage, Shader** out) {
        const HRESULT hr = createShader<Shader>(device, data, size, linkage, out);
        if (SUCCEEDED(hr) && out && *out && data && size >= 20 && !std::memcmp(data, "DXBC", 4)) {
            if constexpr (std::is_same_v<Shader, ID3D11PixelShader>) {
                const bool opaque = rt_scene::opaqueShader(data,size);
                (*out)->SetPrivateData(tagId, sizeof opaque, &opaque);
            } else {
                const auto* bytes = static_cast<const BYTE*>(data) + 4;
                char text[33]{};
                constexpr char digits[] = "0123456789abcdef";
                for (UINT i = 0; i < 16; ++i) {
                    text[2*i] = digits[bytes[i] >> 4];
                    text[2*i+1] = digits[bytes[i] & 15];
                }
                const VertexTag tag{rt_scene::classify(text), rt_scene::validated(text)};
                (*out)->SetPrivateData(tagId, sizeof tag, &tag);
            }
        }
        return hr;
    }

    using namespace rt_scene;
    struct Sample {
        float r,g,b;
    };
    using History = std::unordered_map<UINT64, Sample>;
    // Key the previous snapshot's measured light by the three world-space
    // corners, not by draw order or primitive ID (both change with culling).
    UINT64 triangleKey(const Vertex& origin, const std::vector<Vertex>& vertices, const UINT* face) {
        UINT64 key = 14695981039346656037ull;
        for (UINT i=0; i<3; ++i) {
            const auto& p = vertices[face[i]];
            for (float x : {p.x+origin.x, p.y+origin.y, p.z+origin.z}) {
                if (!(std::abs(x) < 100000.f)) return 0;
                key = (key ^ static_cast<UINT>(static_cast<int>(std::round(x*256.f)))) * 1099511628211ull;
            }
        }
        return key;
    }
    struct Renderer;
    struct Snapshot {
        std::shared_ptr<Renderer> target;
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11Buffer> nextOrigin;
        bool replacing{};
        ComPtr<ID3D11DeviceContext> context;
        Capture geometry;
        Radiance radiance;
        Vertex origin{};
        std::vector<Vertex> vertices;
        std::vector<UINT> indices;
        std::vector<float> colors;
        std::shared_ptr<History> measured;
        std::future<HRESULT> worker;
        UINT polls{};
        Scene::View startView{};
        UINT part{}, parts{1};
        bool accepts(UINT count, UINT first, INT base) const {
            if (parts == 1) return true;
            // Mesh ranges, not draw order: culling a draw must not shift
            // the partition of every other mesh in the frame.
            UINT key = count * 0x9e3779b9u ^ first * 0x85ebca6bu ^ UINT(base) * 0xc2b2ae35u;
            return (key >> 31) == part;
        }
        bool depth{}, lit{}, decoded{};
        Scene::View view() const {
            const auto* f = geometry.camera[14];
            return {origin,{f[0],f[1],f[2]}};
        }
        ~Snapshot() {
            if (worker.valid()) worker.wait();
            geometry.unmap(context.Get());
            radiance.unmap();
        }

        // Only read mapped bytes on the worker. All immediate-context calls,
        // including both Map and Unmap, remain on the rendering thread.
        HRESULT decode(const std::shared_ptr<History>& previous) {
            const auto hr = geometry.decode(origin, vertices, indices);
            if (FAILED(hr) || indices.empty()) return E_FAIL;
            if (lit) lit = SUCCEEDED(radiance.decode(geometry.camera, vertices, indices, colors));
            if (!lit) colors.assign(indices.size()/3*4, 0);
            measured = std::make_shared<History>();
            UINT reused = 0;
            for (size_t i=0; i<indices.size()/3; ++i) {
                auto* c = colors.data()+4*i;
                if (!c[3] && !previous) continue;
                const auto key = triangleKey(origin, vertices, indices.data()+3*i);
                if (!key) continue;
                if (c[3] == 1) measured->emplace(key, Sample{c[0], c[1], c[2]});
                else if (previous) {
                    const auto it = previous->find(key);
                    if (it == previous->end()) continue;
                    const auto& s = it->second;
                    c[0]=s.r; c[1]=s.g; c[2]=s.b; c[3]=1;
                    ++reused;
                }
            }
            lit = lit || reused;
            return S_OK;
        }
    };
    bool closeViews(Scene::View a, Scene::View b) {
        const auto dot = [](Vertex x, Vertex y) { return x.x*y.x+x.y*y.y+x.z*y.z; };
        const Vertex d{a.origin.x-b.origin.x,a.origin.y-b.origin.y,a.origin.z-b.origin.z};
        const auto x=a.forward, y=b.forward;
        const float norm=dot(x,x)*dot(y,y);
        return dot(d,d)<1.f && norm>.01f && dot(x,y)>.99756f*std::sqrt(norm); // 4 degrees
    }
    struct Renderer {
        Bridge bridge;
        ComPtr<ID3D11ComputeShader> prepare;
        ComPtr<ID3D11UnorderedAccessView> inputs[2], casters;
        ComPtr<ID3D11ShaderResourceView> result, positions, sun;
        ComPtr<ID3D11Buffer> origin;
        UINT width{}, height{}, frame{};
        bool hasLight{};
        std::shared_ptr<History> history;
        ULONGLONG updated{};
        Vertex eye{};
        ComPtr<ID3D11Buffer> probe;
        bool queued{};
        UINT viewMask{1};
        Scene::View latestCamera{};
        bool steady{};
        ULONGLONG sampledAt{};

        bool selectView(ULONGLONG now) {
            const UINT match = bridge.viewMask(latestCamera,now);
            if (!match) return false;
            viewMask = match;
            return true;
        }

        bool refresh(ID3D11DeviceContext* ctx) {
            const auto now = GetTickCount64();
            bool needsCapture = now-updated > 15000;
            if (!probe) {
                ComPtr<ID3D11Device> device;
                ctx->GetDevice(&device);
                CD3D11_BUFFER_DESC desc(1024, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
                if (FAILED(device->CreateBuffer(&desc, nullptr, &probe))) return false;
            }
            if (queued) {
                D3D11_MAPPED_SUBRESOURCE m{};
                if (FAILED(ctx->Map(probe.Get(),0,D3D11_MAP_READ,D3D11_MAP_FLAG_DO_NOT_WAIT,&m))) return false;
                const auto* c = static_cast<const float*>(m.pData);
                const Scene::View cameraNow{{c[168],c[169],c[170]}, {c[56],c[57],c[58]}};
                steady = now-sampledAt < 50 && closeViews(latestCamera,cameraNow);
                latestCamera = cameraNow;
                sampledAt = now;
                ctx->Unmap(probe.Get(),0);
                queued = false;
                if (!selectView(now)) needsCapture = true;
            }
            ComPtr<ID3D11Buffer> camera;
            ctx->CSGetConstantBuffers(0,1,&camera);
            D3D11_BUFFER_DESC d{};
            if (camera) camera->GetDesc(&d);
            if (d.ByteWidth == 1024) {
                ctx->CopyResource(probe.Get(),camera.Get());
                queued = true;
            }
            return needsCapture;
        }

        HRESULT update(Snapshot& s) {
            const float eye[]{s.origin.x, s.origin.y, s.origin.z, 0};
            CD3D11_BUFFER_DESC desc(16, D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_IMMUTABLE);
            D3D11_SUBRESOURCE_DATA data{eye, 0, 0};
            auto hr = s.device->CreateBuffer(&desc, &data, &s.nextOrigin);
            if (FAILED(hr)) return hr;
            return bridge.prepareScene(s.vertices, s.indices, s.colors, s.view());
        }

        HRESULT create(ID3D11DeviceContext* ctx, Snapshot& s, const std::vector<float>& colors, UINT w, UINT h) {
            width = (w+1)/2;
            hasLight = s.lit;
            height = (h+1)/2;
            auto* device = s.device.Get();
            auto hr = bridge.initializeDevice(device, ctx, width, height, s.vertices, s.indices, colors, s.view());
            if (FAILED(hr)) return hr;
            rt_sun::prewarm(device);
            diffuse_gi::prewarm(device);
            if (bridge.casters() && SUCCEEDED(device->CreateUnorderedAccessView(bridge.casters(), nullptr, &casters)))
                rt_casters::prewarm(device);
            ComPtr<ID3DBlob> code, errors;
            hr = D3DCompile(rtReceiver, sizeof(rtReceiver)-1, "RT receiver", nullptr, nullptr,
                            "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
            if (FAILED(hr)) return hr;
            hr = device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &prepare);
            if (FAILED(hr)) return hr;
            const float eye[]{s.origin.x, s.origin.y, s.origin.z, 0};
            CD3D11_BUFFER_DESC desc(16, D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_IMMUTABLE);
            D3D11_SUBRESOURCE_DATA data{eye, 0, 0};
            if (FAILED(hr = device->CreateBuffer(&desc, &data, &origin)) ||
                FAILED(hr = device->CreateUnorderedAccessView(bridge.positions(), nullptr, &inputs[0])) ||
                FAILED(hr = device->CreateUnorderedAccessView(bridge.normals(), nullptr, &inputs[1])) ||
                FAILED(hr = device->CreateShaderResourceView(bridge.sun(), nullptr, &sun)) ||
                FAILED(hr = device->CreateShaderResourceView(bridge.positions(), nullptr, &positions))) return hr;
            return device->CreateShaderResourceView(bridge.lighting(), nullptr, &result);
        }

        HRESULT trace(ID3D11DeviceContext* ctx) {
            ComPtr<ID3D11ComputeShader> cs;
            ComPtr<ID3D11DeviceContext1> extended;
            if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&extended)))) return E_NOINTERFACE;
            ComPtr<ID3D11Buffer> cb;
            UINT first{}, length{};
            extended->CSGetConstantBuffers1(3, 1, &cb, &first, &length);
            ctx->CSGetShader(&cs, nullptr, nullptr);
            ID3D11UnorderedAccessView* saved[2]{};
            ctx->CSGetUnorderedAccessViews(0, 2, saved);
            ID3D11UnorderedAccessView* uavs[]{inputs[0].Get(),inputs[1].Get()};
            ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
            ctx->CSSetConstantBuffers(3, 1, origin.GetAddressOf());
            ctx->CSSetShader(prepare.Get(), nullptr, 0);
            ctx->Dispatch((width+7)/8, (height+7)/8, 1);
            ctx->CSSetShader(cs.Get(), nullptr, 0);
            extended->CSSetConstantBuffers1(3, 1, cb.GetAddressOf(), cb ? &first : nullptr, cb ? &length : nullptr);
            ctx->CSSetUnorderedAccessViews(0, 2, saved, nullptr);
            for (auto* u : saved) if (u) u->Release();
            Parameters params{width, height, frame++, 4, 1.5f, 6.f, 0.025f};
            params.viewMask = viewMask;
            rt_sun::configure(ctx, params);
            params.pad = params.sunRadius > 0 ? 1.f : 0.f;
            if (casters && params.sunRadius > 0 && rt_casters::emit(ctx, casters.Get(), origin.Get()))
                params.pad = 2;
            return bridge.submit(params);
        }
    };
    bool enabled, valid;
    ID3D11DeviceContext* owner{};
    Snapshot* pending{};
    // Exactly one capture in flight per immediate context. Reuse readback
    // allocations only after the worker has finished and we have unmapped.
    struct Readback {
        ComPtr<ID3D11Buffer> geometry, local;
        ComPtr<ID3D11Texture2D> depth, light, localLight;
    };
    auto& readback = *new Readback;
    // Process-lifetime storage: never wait for a GPU fence under the loader lock.
    auto& renderer = *new std::shared_ptr<Renderer>;
    std::atomic<ID3D11DeviceContext*> recording{};
    std::atomic<ID3D11DeviceContext*> casterContext{};
    constexpr GUID sunId{0xb9725562,0x7262,0x48cb,{0x8e,0xf6,0x38,0x94,0x66,0x21,0x3d,0xe9}};
    void captureSun(ID3D11DeviceContext* ctx, UINT count) {
        if (count > 12 || casterContext.load() != ctx) return;
        ComPtr<ID3D11PixelShader> ps;
        ctx->PSGetShader(&ps, nullptr, nullptr);
        UINT marker{}, bytes = sizeof marker;
        if (ps && SUCCEEDED(ps->GetPrivateData(sunId, &bytes, &marker)) && marker)
            rt_casters::capture(ctx);
    }

    void captureDraw(ID3D11DeviceContext* ctx, UINT count, UINT instances, UINT first, INT base, UINT start) {
        if (!pending->accepts(count,first,base)) return;
        ComPtr<ID3D11VertexShader> vs;
        ctx->VSGetShader(&vs, nullptr, nullptr);
        VertexTag tag{};
        UINT tagSize = sizeof tag;
        if (!vs || FAILED(vs->GetPrivateData(tagId,&tagSize,&tag)) || tagSize != sizeof tag) return;
        const auto kind = tag.kind;
        if (kind == Kind::None) return;
        D3D11_PRIMITIVE_TOPOLOGY topology{};
        ctx->IAGetPrimitiveTopology(&topology);
        if (topology != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST) return;
        ComPtr<ID3D11InputLayout> layout;
        ctx->IAGetInputLayout(&layout);
        Layout desc{};
        UINT size = sizeof desc;
        if (!layout || FAILED(layout->GetPrivateData(tagId,&size,&desc)) || !desc.count) return;
        const auto& e = desc.elements[0];
        ID3D11RenderTargetView* targets[4]{};
        ComPtr<ID3D11DepthStencilView> depth;
        ctx->OMGetRenderTargets(4, targets, &depth);
        const bool eligible = depth && targets[3];
        for (auto* t : targets) if (t) t->Release();
        if (!eligible) return;
        if (kind == Kind::Terrain) {
            if (!opaqueDraw(ctx)) return;
            const Element *position = nullptr, *psize = nullptr;
            for (UINT i=0; i<desc.count; ++i) {
                const auto& a = desc.elements[i];
                if (a.index || a.slot || a.perInstance) continue;
                if (!_stricmp(a.semantic,"POSITION")) position = &a;
                if (!_stricmp(a.semantic,"PSIZE")) psize = &a;
            }
            if (position && psize)
                pending->geometry.terrain(ctx,count,instances,first,base,
                    static_cast<DXGI_FORMAT>(position->format),position->offset,
                    static_cast<DXGI_FORMAT>(psize->format),psize->offset);
            return;
        }
        if (e.index || e.slot || e.offset || e.format != DXGI_FORMAT_R16G16B16A16_SINT ||
            _stricmp(e.semantic, "POSITION")) return;
        if (!tag.validated) {
            ComPtr<ID3D11PixelShader> ps;
            ctx->PSGetShader(&ps,nullptr,nullptr);
            bool opaque = false;
            UINT bytes = sizeof opaque;
            if (!ps || FAILED(ps->GetPrivateData(tagId,&bytes,&opaque)) || !opaque || !opaqueDraw(ctx)) {
                return;
            }
            if (kind == Kind::Stream) {
                UINT mask = 0;
                constexpr UINT formats[]{6,34,10,10}, offsets[]{0,12,16,24};
                for (UINT i=0;i<desc.count;++i) {
                    const auto& a = desc.elements[i];
                    const UINT k = a.index - 2;
                    if (k<4 && a.slot==1 && a.perInstance && a.step==1 && a.format==formats[k] &&
                        a.offset==offsets[k] && !_stricmp(a.semantic,"TEXCOORD")) mask |= 1u<<k;
                }
                if (mask != 15) return;
            }
        }
        pending->geometry.draw(ctx, kind, count, instances, first, base, start);
    }
    using Indexed = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
    using Instanced = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
    Indexed indexed;
    Instanced instanced;
    using DrawCall = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
    DrawCall drawCall;
    void STDMETHODCALLTYPE onDraw(ID3D11DeviceContext* ctx, UINT count, UINT first) {
        captureSun(ctx, count);
        drawCall(ctx, count, first);
    }

    void STDMETHODCALLTYPE onIndexed(ID3D11DeviceContext* ctx, UINT count, UINT first, INT base) {
        captureSun(ctx, count);
        if (recording.load() == ctx) captureDraw(ctx, count, 1, first, base, 0);
        indexed(ctx, count, first, base);
    }
    void STDMETHODCALLTYPE onInstanced(ID3D11DeviceContext* ctx, UINT count, UINT instances,
                                       UINT first, INT base, UINT start) {
        captureSun(ctx, count);
        if (recording.load() == ctx) captureDraw(ctx, count, instances, first, base, start);
        instanced(ctx, count, instances, first, base, start);
    }

    template<class F>
    bool attach(void* address, F detour, F& original) {
        static safetyhook::InlineHook hook;
        auto result = safetyhook::InlineHook::create(address, (void*)detour, safetyhook::InlineHook::StartDisabled);
        if (!result) return false;
        hook = std::move(*result);
        original = hook.template original<F>();
        return !!hook.enable();
    }

    HRESULT resolve(ID3D11DeviceContext* ctx, UINT w, UINT h) {
        auto& s = *pending;
        if (!s.decoded && !s.worker.valid()) {
            const auto hr = s.geometry.map(ctx);
            if (FAILED(hr)) return hr;
            // Advance both transfers on each gather, never serialize their
            // per-frame budgets or start decoding before both are ready.
            if (s.lit) {
                const auto light = s.radiance.map(ctx, hr == S_FALSE);
                if (light == S_FALSE) return light;
                if (FAILED(light)) s.lit = false;
            }
            if (hr != S_OK) return hr;
            ctx->GetDevice(&s.device);
            if (s.device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED) return E_NOTIMPL;
            s.replacing = renderer && renderer->width == (w+1)/2 && renderer->height == (h+1)/2;
            s.target = s.replacing ? renderer : std::make_shared<Renderer>();
            auto previous = renderer ? std::move(renderer->history) : nullptr;
            const bool reuse = renderer && GetTickCount64()-renderer->updated < 5000;
            s.worker = std::async(std::launch::async, [&s, previous=std::move(previous), reuse, w, h]() mutable {
                auto hr = s.decode(reuse ? previous : nullptr);
                previous.reset(); // Free the old per-triangle map off the render thread.
                if (FAILED(hr)) return hr;
                hr = s.replacing ? s.target->update(s) :
                    s.target->create(s.context.Get(), s, s.colors, w, h);
                // The bridge has copied these arrays. Release their pages
                // here rather than when gather destroys the snapshot.
                std::vector<Vertex>().swap(s.vertices);
                std::vector<UINT>().swap(s.indices);
                std::vector<float>().swap(s.colors);
                return hr == S_FALSE ? E_PENDING : hr;
            });
            return S_FALSE;
        }
        if (!s.decoded) {
            if (s.worker.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return S_FALSE;
            const auto hr = s.worker.get();
            s.geometry.unmap(ctx);
            s.radiance.unmap();
            if (FAILED(hr)) return hr;
            s.decoded = true;
        }
        if (s.replacing) {
            if (renderer != s.target) return E_ABORT;
            const auto& old = renderer->eye;
            const Vertex delta{s.origin.x-old.x,s.origin.y-old.y,s.origin.z-old.z};
            // Skip history on teleports and scene loads.
            const bool nearby = delta.x*delta.x+delta.y*delta.y+delta.z*delta.z < 36;
            const auto hr = renderer->bridge.activateScene(delta, nearby ? 55u : 0u);
            if (hr != S_OK) return hr;
            renderer->origin = std::move(s.nextOrigin);
            renderer->hasLight = s.lit;
        } else {
            renderer = std::move(s.target);
        }
        renderer->updated = GetTickCount64();
        renderer->eye = s.origin;
        renderer->viewMask = 1;
        // A rapid reversal can finish before the worker. Remap the latest
        // camera to the new TLAS rather than flashing the departed view.
        if (renderer->updated-renderer->sampledAt < 100)
            renderer->selectView(renderer->updated);
        renderer->history = std::move(s.measured);
        return S_OK;
    }
}

void tagSun(ID3D11PixelShader* shader) {
    const UINT marker = 1;
    if (shader) shader->SetPrivateData(sunId, sizeof marker, &marker);
}

void hookDraws(ID3D11DeviceContext* ctx) {
    static std::once_flag once;
    std::call_once(once, [ctx] {
        auto table = *reinterpret_cast<void***>(ctx);
        const bool a = attach(table[12], &onIndexed, indexed);
        const bool b = attach(table[20], &onInstanced, instanced);
        const bool c = attach(table[13], &onDraw, drawCall);
        log_line("DXR: indexed=%d instanced=%d draw=%d", a,b,c);
    });
}

void install() {
    if (enabled) return;
    enabled = true;
    const bool layout = device_hook_creation(11, (void*)&layoutHook, (void**)&createLayout);
    const bool vs = device_hook_creation(12, (void*)&shaderHook<ID3D11VertexShader>, (void**)&createShader<ID3D11VertexShader>);
    const bool ps = device_hook_creation(15, (void*)&shaderHook<ID3D11PixelShader>, (void**)&createShader<ID3D11PixelShader>);
    log_line("DXR: enabled, layout=%d VS=%d PS=%d", layout, vs, ps);
}

void light(ID3D11DeviceContext* ctx, ID3D11Texture2D* target) {
    if (pending && ctx == owner && !pending->polls && pending->depth && !pending->lit)
        pending->lit = pending->radiance.light(ctx, target, std::addressof(readback.light),
                                               std::addressof(readback.localLight));
}

ID3D11ShaderResourceView* lighting() { return valid ? renderer->result.Get() : nullptr; }
void finish() { valid = false; }
ID3D11ShaderResourceView* positions() { return valid ? renderer->positions.Get() : nullptr; }
ID3D11ShaderResourceView* sun() { return valid ? renderer->sun.Get() : nullptr; }
bool hasRadiance() { return valid && renderer->hasLight; }

void gather(ID3D11DeviceContext* ctx) {
    valid = false;
    if (!enabled || !ctx || ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return;
    static ULONGLONG nextCaptureAt;
    static bool unsupported;
    if (owner != ctx) {
        recording = nullptr;
        delete pending;
        pending = nullptr;
        readback = {};
        renderer = nullptr;
        owner = ctx;
        nextCaptureAt = 0;
        unsupported = false;
    }
    casterContext = nullptr;
    if (unsupported) return;
    constexpr ULONGLONG captureIntervalMs = 200, failureBackoffMs = 1000;
    ComPtr<ID3D11ShaderResourceView> depth;
    ctx->CSGetShaderResources(0, 1, &depth);
    D3D11_TEXTURE2D_DESC d{};
    if (!texture_behind(depth.Get(), d)) return;
    // Keep view selection live during both capture preparation and cooldown.
    const bool refresh = !renderer || renderer->width != (d.Width+1)/2 ||
        renderer->height != (d.Height+1)/2 || renderer->refresh(ctx);
    if (recording.exchange(nullptr)) {
        if (pending->parts > 1 && (!renderer || !renderer->steady ||
            !closeViews(pending->startView, renderer->latestCamera) ||
            renderer->width != (d.Width+1)/2 || renderer->height != (d.Height+1)/2)) {
            // Never publish a partial capture across a turn or teleport.
            pending->parts = 1;
            pending->part = 0;
            if (pending->geometry.begin(ctx, std::addressof(readback.geometry), std::addressof(readback.local)))
                recording = ctx;
            else {
                delete pending;
                pending = nullptr;
                nextCaptureAt = GetTickCount64()+failureBackoffMs;
            }
        } else if (++pending->part < pending->parts) {
            recording = ctx;
        } else {
            // Rigid transforms are world-space. Use a single camera,
            // depth and HDR snapshot from the last part for all of them.
            pending->geometry.finish(ctx);
            pending->depth = pending->radiance.depth(ctx, std::addressof(readback.depth));
        }
    } else if (pending) {
        ++pending->polls;
        HRESULT hr;
        try { hr = resolve(ctx, d.Width, d.Height); }
        catch (const std::exception&) { hr = E_FAIL; }
        if (hr != S_FALSE || (!pending->decoded && !pending->worker.valid() && pending->polls >= 120)) {
            if (hr != S_OK) {
                unsupported = hr == DXGI_ERROR_UNSUPPORTED || hr == E_NOTIMPL || hr == E_NOINTERFACE;
                nextCaptureAt = GetTickCount64()+failureBackoffMs;
                if (unsupported) log_line("DXR: unavailable (%08lx), using raster lighting", hr);
            } else if (renderer && renderer->frame == 0) {
                log_line("DXR: scene ready, %ux%u", renderer->width, renderer->height);
            }
            delete pending;
            pending = nullptr;
        }
    } else if (refresh && GetTickCount64() >= nextCaptureAt) {
        auto next = std::make_unique<Snapshot>();
        next->context = ctx;
        if (renderer && renderer->steady && GetTickCount64()-renderer->sampledAt < 50 &&
            renderer->width == (d.Width+1)/2 && renderer->height == (d.Height+1)/2) {
            next->startView = renderer->latestCamera;
            next->parts = 2;
        }
        if (next->geometry.begin(ctx, std::addressof(readback.geometry), std::addressof(readback.local))) {
            // Limit capture starts, not activation: preparation counts toward the interval.
            nextCaptureAt = GetTickCount64()+captureIntervalMs;
            pending = next.release();
            recording = ctx;
        } else {
            nextCaptureAt = GetTickCount64()+failureBackoffMs;
            log_line("DXR: staging unavailable");
        }
    }
    if (!renderer || renderer->width != (d.Width+1)/2 || renderer->height != (d.Height+1)/2 ||
        GetTickCount64() - renderer->updated > 20000) {
        rt_casters::emit(ctx, nullptr, nullptr);
        return;
    }
    if (renderer->casters) casterContext = ctx;
    const auto hr = renderer->trace(ctx);
    valid = hr == S_OK;
    if (FAILED(hr)) {
        log_line("DXR: trace failed %08lx", hr);
        renderer = nullptr;
        nextCaptureAt = GetTickCount64()+failureBackoffMs;
    }
}
}
