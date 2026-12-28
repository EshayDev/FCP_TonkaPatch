#include "lighting.hpp"
#include "diffuse_gi.hpp"
#include "rt_geometry.hpp"
#include "rt_sun.hpp"
#include "directional_occlusion.h"
#include "ambient_occlusion.h"
#include "log.h"
#include "shader_code.h"
#include "sun_shadow_shader.hpp"

#include <d3dcompiler.h>
#include <cstring>
#include <mutex>
#include <type_traits>
#include <safetyhook/inline_hook.hpp>

namespace {
    namespace rt_geometry = fcp::rendering::rt_geometry;
    template<class Shader>
    using Create = HRESULT(STDMETHODCALLTYPE *)(ID3D11Device *, const void *, SIZE_T,
                                                ID3D11ClassLinkage *, Shader **);
    Create<ID3D11ComputeShader> createCompute;
    Create<ID3D11PixelShader> createPixel;
    bool useAO, useShadows, useGI, useRT;
    constexpr GUID replacementId{0x16bbd912,0x1304,0x49cc,{0xb0,0xd6,0x60,0x1f,0xbd,0x93,0xbe,0x15}};
    constexpr UINT directionalSlot = 120;
    constexpr GUID passId{0x702cbdd2,0x1cf4,0x45d0,{0x91,0xe3,0xd8,0x3c,0x50,0xc2,0xb0,0x14}};
    enum class Pass { Other, Gather, Resolve, Tiled };

    Pass passOf(ID3D11DeviceChild* shader) {
        UINT size = sizeof(Pass);
        Pass pass{};
        if (shader) shader->GetPrivateData(passId, &size, &pass);
        return pass;
    }

    void tag(ID3D11DeviceChild* shader, Pass pass) {
        shader->SetPrivateData(passId, sizeof pass, &pass);
    }

    struct AOTarget {
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11ShaderResourceView> srv;
        ComPtr<ID3D11UnorderedAccessView> uav;
        DXGI_FORMAT viewFormat{};
        UINT width{}, height{};

        bool prepare(ID3D11DeviceContext* context, DXGI_FORMAT format) {
            ComPtr<ID3D11UnorderedAccessView> output;
            context->CSGetUnorderedAccessViews(0, 1, &output);
            D3D11_TEXTURE2D_DESC d{};
            if (!texture_behind(output.Get(), d)) return false;
            if (format == DXGI_FORMAT_UNKNOWN) {
                // The game can use typeless RGBA16 storage. Match the typed
                // UAV, not the backing resource or the bent normal texture.
                D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
                output->GetDesc(&view);
                format = view.Format;
            }
            ComPtr<ID3D11Device> owner;
            context->GetDevice(&owner);
            if (owner == device && width == d.Width && height == d.Height && viewFormat == format)
                return uav != nullptr;
            *this = {};
            viewFormat = format;
            device = owner;
            width = d.Width;
            height = d.Height;
            CD3D11_TEXTURE2D_DESC desc(format, width, height, 1, 1,
                                       D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
            ComPtr<ID3D11Texture2D> texture;
            if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture)) ||
                FAILED(device->CreateShaderResourceView(texture.Get(), nullptr, &srv)) ||
                FAILED(device->CreateUnorderedAccessView(texture.Get(), nullptr, &uav))) {
                log_line("Ambient Occlusion: scratch allocation failed, keeping native SSBC");
                return false;
            }
            return true;
        }
    };

    void bindDirectional(ID3D11DeviceContext* context, ID3D11ShaderResourceView* view) {
        context->CSSetShaderResources(directionalSlot, 1, &view);
        context->PSSetShaderResources(directionalSlot, 1, &view);
    }

    using Dispatch = void (STDMETHODCALLTYPE *)(ID3D11DeviceContext*, UINT, UINT, UINT);
    using SetCompute = void (STDMETHODCALLTYPE *)(ID3D11DeviceContext*, ID3D11ComputeShader*,
                                                  ID3D11ClassInstance* const*, UINT);

    template<class Shader> ComPtr<Shader> replacementFor(Shader* shader);

    struct HybridAO {
        AOTarget current, previous, native, directional;
        bool history{}, gathered{};
    };

    HybridAO& hybrid() {
        static auto* state = new HybridAO;
        return *state;
    }

    void onDispatch(Dispatch dispatch, ID3D11DeviceContext* context, UINT x, UINT y, UINT z) {
        if (context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return dispatch(context,x,y,z);
        ComPtr<ID3D11ComputeShader> shader;
        context->CSGetShader(&shader, nullptr, nullptr);
        const auto pass = passOf(shader.Get());
        if (pass == Pass::Tiled) {
            ComPtr<ID3D11ShaderResourceView> native;
            if (useRT && z == 1 && rt_geometry::sun())
                native = rt_sun::bind(context, shader.Get(), rt_geometry::sun(), x, y);
            dispatch(context,x,y,z);
            if (native) context->CSSetShaderResources(5, 1, native.GetAddressOf());
            if (useGI) diffuse_gi::apply(context, shader.Get(), x, y, z);
            return;
        } else if (pass == Pass::Gather) {
            if (useRT) rt_geometry::gather(context);
            if (!useAO) return dispatch(context,x,y,z);
            auto& ao = hybrid();
            bindDirectional(context, nullptr);
            // SSBC owns the game's temporal history.
            context->Dispatch(x,y,z);
            ao.gathered = false;
            auto detail = replacementFor(shader.Get());
            if (!detail || !ao.current.prepare(context, DXGI_FORMAT_R32_FLOAT)) {
                ao.history = false;
                return;
            }
            ComPtr<ID3D11UnorderedAccessView> output;
            ComPtr<ID3D11ShaderResourceView> history;
            context->CSGetUnorderedAccessViews(0, 1, &output);
            context->CSGetShaderResources(5, 1, &history);
            const bool valid = ao.history && history && ao.previous.device == ao.current.device &&
                ao.previous.width == ao.current.width && ao.previous.height == ao.current.height;
            auto* prior = valid ? ao.previous.srv.Get() : nullptr;
            context->CSSetShaderResources(5, 1, &prior);
            context->CSSetUnorderedAccessViews(0, 1, ao.current.uav.GetAddressOf(), nullptr);
            ID3D11ShaderResourceView* savedRT[2]{};
            context->CSGetShaderResources(6, 2, savedRT);
            ID3D11ShaderResourceView* rt[]{rt_geometry::lighting(), rt_geometry::positions()};
            context->CSSetShaderResources(6, 2, rt);
            context->CSSetShader(detail.Get(), nullptr, 0);
            context->Dispatch(x,y,z);
            context->CSSetShaderResources(6, 2, savedRT);
            for (auto* view : savedRT) if (view) view->Release();
            context->CSSetShader(shader.Get(), nullptr, 0);
            context->CSSetUnorderedAccessViews(0, 1, output.GetAddressOf(), nullptr);
            context->CSSetShaderResources(5, 1, history.GetAddressOf());
            std::swap(ao.current, ao.previous);
            ao.history = ao.gathered = true;
            return;
        } else if (pass == Pass::Resolve) {
            auto& ao = hybrid();
            auto combine = replacementFor(shader.Get());
            if (!ao.gathered || !combine ||
                !ao.native.prepare(context, DXGI_FORMAT_UNKNOWN) ||
                ao.native.device != ao.previous.device || ao.native.width != ao.previous.width ||
                ao.native.height != ao.previous.height ||
                !ao.directional.prepare(context, DXGI_FORMAT_R8G8B8A8_UNORM))
                return dispatch(context,x,y,z);
            bindDirectional(context, nullptr);
            ComPtr<ID3D11UnorderedAccessView> output, saved;
            ComPtr<ID3D11ShaderResourceView> inputs[2];
            context->CSGetUnorderedAccessViews(0, 1, &output);
            context->CSGetUnorderedAccessViews(1, 1, &saved);
            context->CSGetShaderResources(0, 1, &inputs[0]);
            context->CSGetShaderResources(1, 1, &inputs[1]);
            // Run the actual selected game filter and power curve before merging.
            context->CSSetUnorderedAccessViews(0, 1, ao.native.uav.GetAddressOf(), nullptr);
            context->Dispatch(x,y,z);
            ID3D11UnorderedAccessView* outputs[] = {output.Get(), ao.directional.uav.Get()};
            context->CSSetUnorderedAccessViews(0, 2, outputs, nullptr);
            ID3D11ShaderResourceView* sources[] = {ao.previous.srv.Get(), ao.native.srv.Get()};
            context->CSSetShaderResources(0, 2, sources);
            context->CSSetShader(combine.Get(), nullptr, 0);
            context->Dispatch(x,y,z);
            context->CSSetShader(shader.Get(), nullptr, 0);
            context->CSSetShaderResources(0, 1, inputs[0].GetAddressOf());
            context->CSSetShaderResources(1, 1, inputs[1].GetAddressOf());
            context->CSSetUnorderedAccessViews(1, 1, saved.GetAddressOf(), nullptr);
            bindDirectional(context, ao.directional.srv.Get());
            static std::once_flag first;
            std::call_once(first, [&]{ log_line("Ambient Occlusion: native SSBC + GTAO contacts %ux%u", x,y); });
            return;
        }
        dispatch(context,x,y,z);
    }

    // D3D11 rewrites Dispatch slots as state changes. Hook each distinct
    // implementation once, not the transient table entries. A wrapper may call
    // another hooked implementation, so observe only the outermost call.
    template<auto observe, class F> struct RuntimeHooks;
    template<auto observe, class... Args>
    struct RuntimeHooks<observe, void (STDMETHODCALLTYPE *)(Args...)> {
        using Function = void (STDMETHODCALLTYPE *)(Args...);
        struct Entry {
            void* address{};
            safetyhook::InlineHook hook;
            Function original{};
        };
        static inline Entry entries[4];
        static inline thread_local bool active;

        template<unsigned Index>
        static void STDMETHODCALLTYPE intercept(Args... args) {
            auto original = entries[Index].original;
            if (active) return original(args...);
            active = true;
            observe(original, args...);
            active = false;
        }

        static void attach(void* target, const char* name) {
            static std::mutex mutex;
            const std::lock_guard guard(mutex);
            constexpr Function detours[] = {intercept<0>, intercept<1>, intercept<2>, intercept<3>};
            for (unsigned i = 0; i < std::size(entries); ++i) {
                auto& entry = entries[i];
                if (entry.address == target) return;
                if (entry.address) continue;
                entry.address = target;
                auto hook = safetyhook::InlineHook::create(target, (void*)detours[i],
                                                           safetyhook::InlineHook::StartDisabled);
                if (hook) {
                    entry.hook = std::move(*hook);
                    entry.original = entry.hook.template original<Function>();
                    if (entry.hook.enable()) return;
                }
                log_line("Lighting: unable to hook %s implementation %u", name, i);
                return;
            }
        }
    };

    using DispatchHooks = RuntimeHooks<onDispatch, Dispatch>;

    // Run the native SSBC pass first, then its paired contact pass.
    template<class Shader>
    HRESULT pairShader(Create<Shader> create, ID3D11Device* device, const void* data, SIZE_T size,
                       Shader** out, Pass pass) {
        ComPtr<Shader> replacement;
        replacement.Attach(*out);
        *out = nullptr;
        HRESULT hr = create(device, data, size, nullptr, out);
        if (SUCCEEDED(hr)) {
            if (FAILED((*out)->SetPrivateDataInterface(replacementId, replacement.Get())))
                log_line("Lighting: could not pair shaders, keeping original");
            else
                tag(*out, pass);
        }
        return hr;
    }

    template<class Shader>
    ComPtr<Shader> replacementFor(Shader* shader) {
        ComPtr<Shader> replacement;
        UINT size = sizeof(Shader*);
        if (shader) shader->GetPrivateData(replacementId, &size, replacement.GetAddressOf());
        return replacement;
    }

    void onSetCompute(SetCompute set, ID3D11DeviceContext* context, ID3D11ComputeShader* shader,
                      ID3D11ClassInstance* const* classes, UINT count) {
        set(context, shader, classes, count);
        if (DispatchHooks::active || !shader || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE ||
            passOf(shader) == Pass::Other) return;
        DispatchHooks::attach((*reinterpret_cast<void***>(context))[41], "Dispatch");
    }

    void hookContext(ID3D11Device* device) {
        ComPtr<ID3D11DeviceContext> context;
        device->GetImmediateContext(&context);
        fcp::rendering::refresh_lighting_hooks(context.Get());
    }

    // Cache bytecode, not device objects. Compiling on first match avoids compiling
    // unused weather/terrain permutations and works across device recreation.
    struct Program {
        std::once_flag once;
        ComPtr<ID3DBlob> code;

        template<class Shader>
        HRESULT replace(Create<Shader> create, ID3D11Device *device, Shader **out,
                        const char *name, const char *source, const char *profile,
                        const D3D_SHADER_MACRO *defines = nullptr, int variant = 0,
                        const void* nativeSun = nullptr, SIZE_T nativeSize = 0) {
            std::call_once(once, [&] {
                ComPtr<ID3DBlob> errors;
                HRESULT hr = D3DCompile(source, std::strlen(source), name, defines, nullptr,
                                        "main", profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                                        &code, &errors);
                if (FAILED(hr))
                    log_line("%s [%d]: compile failed (%08lx), keeping original: %s", name,
                             variant, hr, errors ? static_cast<const char *>(errors->GetBufferPointer()) : "");
            });
            if (!code) return E_FAIL;
            Numbers sun;
            if (nativeSun) {
                sun = sun_shadow::spliceNative(nativeSun, nativeSize, code.Get(), (variant & 8) != 0);
                if (sun.empty()) {
                    log_line("Soft Shadows [%d]: unexpected shader layout, keeping original", variant);
                    return E_FAIL;
                }
            }
            HRESULT hr = nativeSun ? create(device, sun.data(), sun.size()*sizeof(UINT), nullptr, out)
                                   : create(device, code->GetBufferPointer(), code->GetBufferSize(), nullptr, out);
            if (FAILED(hr))
                log_line("%s [%d]: creation failed (%08lx), keeping original", name, variant, hr);
            return hr;
        }
    };

    template<class Shader>
    bool replaceLighting(Create<Shader> create, ID3D11Device* device, const void* data, SIZE_T size, Shader** out) {
        constexpr bool ps = std::is_same_v<Shader, ID3D11PixelShader>;
        auto patched = directional_occlusion::patch(data, size, ps, !ps);
        if (patched.empty()) return false;
        HRESULT hr = create(device, patched.data(), patched.size() * sizeof(UINT32), nullptr, out);
        if (FAILED(hr)) {
            log_line("Directional lighting: %s creation failed (%08lx), keeping original", ps ? "PS" : "CS", hr);
            return false;
        }
        return true;
    }

    HRESULT STDMETHODCALLTYPE compute(ID3D11Device *device, const void *data, SIZE_T size,
                                      ID3D11ClassLinkage *linkage, ID3D11ComputeShader **out) {
        constexpr UINT32 gather[] = {0x43425844, 0xbf02ace4, 0xb1f1a1f2, 0xc9c6b753, 0x6b9de491};
        constexpr UINT32 filterA[] = {0x43425844, 0xc40a4f01, 0x5e89b468, 0xed01e92a, 0x43e51d4b};
        constexpr UINT32 filterB[] = {0x43425844, 0xf1a18642, 0x3ee36780, 0x3d1c7924, 0xd156b521};
        const bool isGather = out && !linkage && data && size == 8184 && !std::memcmp(data, gather, sizeof gather);
        if (useAO && isGather) {
            static Program ao;
            HRESULT hr = ao.replace(createCompute, device, out, "Ambient Occlusion",
                                    AMBIENT_OCCLUSION_SOURCE, "cs_5_0");
            if (SUCCEEDED(hr)) {
                hookContext(device);
                return pairShader(createCompute, device, data, size, out, Pass::Gather);
            }
        } else if (useAO && out && !linkage && data &&
                   ((size == 2200 && !std::memcmp(data, filterA, sizeof filterA)) ||
                    (size == 4148 && !std::memcmp(data, filterB, sizeof filterB)))) {
            static Program denoise;
            HRESULT hr = denoise.replace(createCompute, device, out, "GTAO denoiser",
                                         AMBIENT_OCCLUSION_DENOISE_SOURCE, "cs_5_0");
            if (SUCCEEDED(hr)) {
                hookContext(device);
                return pairShader(createCompute, device, data, size, out, Pass::Resolve);
            }
        }
        const bool patched = useAO && out && !linkage && replaceLighting(createCompute, device, data, size, out);
        const HRESULT hr = patched ? S_OK : createCompute(device, data, size, linkage, out);
        if (useGI && SUCCEEDED(hr) && out && *out && !linkage && diffuse_gi::matches(data, size)) {
            tag(*out, Pass::Tiled);
            hookContext(device);
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE pixel(ID3D11Device *device, const void *data, SIZE_T size,
                                    ID3D11ClassLinkage *linkage, ID3D11PixelShader **out) {
        const int v = useShadows && out && !linkage && data ? sun_shadow::variant(data, size) : -1;
        if (useShadows && v >= 0 && v < 16) {
            static Program shadows[16];
            const D3D_SHADER_MACRO defines[] = {
                {"ATLAS", v & 1 ? "1" : "0"},
                {"CLOUD", v & 4 ? "1" : "0"}, {"CLASSIFIED", v & 8 ? "1" : "0"},
                {nullptr, nullptr}};
            HRESULT hr = shadows[v].replace(createPixel, device, out, "Soft Shadows",
                                            sun_shadow::source, "ps_5_0", defines, v, data, size);
            if (SUCCEEDED(hr)) {
                if (useRT) rt_geometry::tagSun(*out);
                return hr;
            }
        } else if (useAO && out && !linkage && replaceLighting(createPixel, device, data, size, out)) {
            return S_OK;
        }
        const auto hr = createPixel(device, data, size, linkage, out);
        if (useRT && v >= 0 && SUCCEEDED(hr)) rt_geometry::tagSun(*out);
        return hr;
    }
}

void fcp::rendering::refresh_lighting_hooks(ID3D11DeviceContext* context) {
    if (!context || !(useAO || useGI)) return;
    void** table = *reinterpret_cast<void***>(context);
    if (useRT) rt_geometry::hookDraws(context);
    DispatchHooks::attach(table[41], "Dispatch");
    RuntimeHooks<onSetCompute, SetCompute>::attach(table[69], "CSSetShader");
}

void fcp::rendering::install_lighting(bool ambientOcclusion, bool softShadows, bool diffuseGI, bool rayTracing) {
    useRT = rayTracing;
    // RT reuses the same passes for reconstruction and missing geometry.
    useGI = diffuseGI || useRT;
    useAO = ambientOcclusion || useRT;
    useShadows = softShadows || useRT;
    // Install independently of the presenter. The scaled-resolution terrain
    // hook chains through this CreatePixelShader entry when enabled.
    if (useAO || useGI)
        log_line("Lighting: AO %d, GI %d, %s", useAO, useGI,
                 device_hook_creation(18, (void *)&compute, (void **)&createCompute)
                     ? "watching compute shaders" : "compute hook unavailable");
    if (useShadows || useAO)
        log_line("Lighting: %s", device_hook_creation(15, (void *)&pixel, (void **)&createPixel)
                     ? "watching pixel shaders" : "pixel hook unavailable");
    if (useRT) rt_geometry::install();
}

void fcp::rendering::finish_lighting(ID3D11DeviceContext* context) {
    if (useRT) rt_geometry::finish();
    if (useAO) bindDirectional(context, nullptr);
}
