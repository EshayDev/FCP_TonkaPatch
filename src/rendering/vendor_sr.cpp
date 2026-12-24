#include "vendor_sr.h"

#include <cmath>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <d3d11_4.h>
#include <d3d12.h>
#include <ffx_api/dx12/ffx_api_dx12.h>
#include <ffx_api/ffx_api_loader.h>
#include <ffx_api/ffx_upscale.h>
#include <mutex>
#include <string>
#include <type_traits>
#include <wrl/client.h>
#include <xess/xess_d3d12.h>

#include "log.h"
#include "matrix.h"

namespace vendor_sr {
    namespace {
        using Microsoft::WRL::ComPtr;
        using Clock = std::chrono::steady_clock;

        struct Api {
            decltype(&xessD3D12CreateContext) create;
            decltype(&xessD3D12Init)          init;
            decltype(&xessD3D12Execute)       execute;
            decltype(&xessDestroyContext)     destroy;
        };

        struct Config {
            unsigned width, height, output_width, output_height;
            bool     hdr, xess;
            int      quality;

            bool operator==(const Config &) const = default;
        };

        struct Texture {
            ComPtr<ID3D11Texture2D> dx11;
            ComPtr<ID3D12Resource>  dx12;
        };

        struct State {
            ComPtr<ID3D11DeviceContext4>                  context;
            ComPtr<ID3D11Device5>                         device11;
            ComPtr<ID3D12Device>                          device;
            ComPtr<ID3D12CommandQueue>                    queue;
            std::array<ComPtr<ID3D12CommandAllocator>, 3> allocators;
            std::array<UINT64, 3>                         busy {};
            size_t                                        next      = 0;
            UINT64                                        submitted = 0;
            ComPtr<ID3D12GraphicsCommandList>             list;
            ComPtr<ID3D11Fence>                           fence11;
            ComPtr<ID3D12Fence>                           fence;
            UINT64                                        serial = 0;
            std::array<Texture, 4>                        textures;

            Config                config {};
            Api                   intel {};
            xess_context_handle_t xess {};
            ffxFunctions          api {};
            ffxContext            effect {};
            Clock::time_point     previous {};
        };

        // Release explicitly on the render thread, never under the loader lock.
        State &s = *new State;
        std::mutex state_lock;
        bool stopped = false;

        auto check(HRESULT hr, const char *operation) -> bool {
            if (SUCCEEDED(hr))
                return true;
            log_line("DX12 SR: %s failed (0x%08lx)", operation, hr);
            return false;
        }

        template<class T>
        auto share(ID3D12DeviceChild *object, ComPtr<T> &out) -> bool {
            HANDLE handle = nullptr;
            if (!check(s.device->CreateSharedHandle(object, nullptr, GENERIC_ALL, nullptr, &handle),
                       "CreateSharedHandle"))
                return false;
            HRESULT hr;
            if constexpr (std::is_same_v<T, ID3D11Fence>)
                hr = s.device11->OpenSharedFence(handle, IID_PPV_ARGS(&out));
            else
                hr = s.device11->OpenSharedResource1(handle, IID_PPV_ARGS(&out));
            CloseHandle(handle);
            return check(hr, "open shared handle");
        }

        auto initialize(ID3D11DeviceContext *ctx) -> bool {
            static HMODULE       module = LoadLibraryW(L"d3d12.dll");
            static auto          create = module ? std::bit_cast<PFN_D3D12_CREATE_DEVICE>(
                                                       GetProcAddress(module, "D3D12CreateDevice"))
                                                 : nullptr;
            ComPtr<ID3D11Device> device;
            ctx->GetDevice(&device);
            ComPtr<IDXGIDevice>                dxgi;
            ComPtr<IDXGIAdapter>               adapter;
            constexpr D3D12_COMMAND_QUEUE_DESC desc {};
            return create &&
                   check(ctx->QueryInterface(IID_PPV_ARGS(&s.context)), "immediate context") &&
                   check(device.As(&s.device11), "D3D11 device") &&
                   check(device.As(&dxgi), "DXGI device") &&
                   check(dxgi->GetAdapter(&adapter), "adapter") &&
                   check(create(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&s.device)),
                         "D3D12CreateDevice") &&
                   check(s.device->CreateCommandQueue(&desc, IID_PPV_ARGS(&s.queue)), "queue") &&
                   check(s.device->CreateCommandAllocator(desc.Type,
                                                          IID_PPV_ARGS(&s.allocators[0])),
                         "allocator") &&
                   check(s.device->CreateCommandList(0,
                                                     desc.Type,
                                                     s.allocators[0].Get(),
                                                     nullptr,
                                                     IID_PPV_ARGS(&s.list)),
                         "command list") &&
                   check(s.list->Close(), "close") &&
                   check(s.device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&s.fence)),
                         "fence") &&
                   share(s.fence.Get(), s.fence11);
        }

        // Keep the cross-API dependency on the GPU. Only block the CPU to
        // recycle a busy allocator or to retire resources on a context change.
        auto retire(UINT64 value) -> bool {
            if (!value)
                return true;
            if (s.fence->GetCompletedValue() < value &&
                !check(s.fence->SetEventOnCompletion(value, nullptr), "retire command list"))
                return false;
            return s.fence->GetCompletedValue() != UINT64_MAX;
        }

        void release_effects() {
            if (s.effect)
                s.api.DestroyContext(&s.effect, nullptr);
            if (s.xess)
                s.intel.destroy(s.xess);
            s.effect = nullptr;
            s.xess   = nullptr;
        }

        bool prepare(const std::array<ID3D11Texture2D *, 4> &sources,
                     const Inputs                           &in,
                     bool                                   &reset) {
            constexpr DXGI_FORMAT               formats[] = {DXGI_FORMAT_R16G16B16A16_FLOAT,
                                                             DXGI_FORMAT_R32_FLOAT,
                                                             DXGI_FORMAT_R16G16_FLOAT,
                                                             DXGI_FORMAT_R16G16B16A16_FLOAT};
            std::array<D3D11_TEXTURE2D_DESC, 4> desc {};
            for (size_t i = 0; i < sources.size(); ++i) {
                if (!sources[i])
                    return false;
                auto &d = desc[i];
                sources[i]->GetDesc(&d);
                if (d.Format != formats[i] || d.SampleDesc.Count != 1 || d.ArraySize != 1 ||
                    d.MipLevels != 1 ||
                    (i < 3 && (d.Width != desc[0].Width || d.Height != desc[0].Height)))
                    return false;
            }
            const Config config {desc[0].Width,
                                 desc[0].Height,
                                 desc[3].Width,
                                 desc[3].Height,
                                 in.hdr,
                                 in.xess,
                                 in.quality};
            if (config == s.config)
                return true;
            if (!retire(s.submitted))
                return false;
            release_effects();
            s.config = config;
            reset    = true;
            for (size_t i = 0; i < sources.size(); ++i) {
                const auto &d   = desc[i];
                auto       &tex = s.textures[i];
                tex             = {};
                D3D12_HEAP_PROPERTIES heap {};
                heap.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC resource {};
                resource.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                resource.Width            = d.Width;
                resource.Height           = d.Height;
                resource.DepthOrArraySize = resource.MipLevels = 1;
                resource.Format                                = d.Format;
                resource.SampleDesc.Count                      = 1;
                // D3D11 shared textures must be render-target capable even for copy-only use.
                resource.Flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS |
                                 D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                if (i == 3)
                    resource.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                if (!check(s.device->CreateCommittedResource(&heap,
                                                             D3D12_HEAP_FLAG_SHARED,
                                                             &resource,
                                                             D3D12_RESOURCE_STATE_COMMON,
                                                             nullptr,
                                                             IID_PPV_ARGS(&tex.dx12)),
                           "shared texture") ||
                    !share(tex.dx12.Get(), tex.dx11))
                    return false;
            }

            return true;
        }

        auto load(const wchar_t *name) -> HMODULE {
            HMODULE self = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    reinterpret_cast<LPCWSTR>(&load),
                                    &self))
                return nullptr;
            std::wstring path(32768, L'\0');
            const auto   length =
                GetModuleFileNameW(self, path.data(), static_cast<DWORD>(path.size()));
            if (!length || length >= path.size())
                return nullptr;
            path.resize(length);
            path.resize(path.find_last_of(L"\\/") + 1);
            return LoadLibraryW((path + name).c_str());
        }

        bool create_fsr(const Config &f) {
            static HMODULE module = load(L"amd_fidelityfx_dx12.dll");
            if (module)
                ffxLoadFunctions(&s.api, module);
            if (!s.api.CreateContext || !s.api.DestroyContext || !s.api.Dispatch) {
                log_line("FSR SR: missing FidelityFX runtime or exports");
                return false;
            }
            ffxCreateBackendDX12Desc backend {};
            backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
            backend.device      = s.device.Get();
            ffxCreateContextDescUpscale desc {};
            desc.header         = {FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, &backend.header};
            desc.maxRenderSize  = {f.width, f.height};
            desc.maxUpscaleSize = {f.output_width, f.output_height};
            desc.flags          = FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
            if (f.hdr)
                desc.flags |= FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;

            desc.flags |= FFX_UPSCALE_ENABLE_DEPTH_INVERTED;
            const auto result = s.api.CreateContext(&s.effect, &desc.header, nullptr);
            if (result != FFX_API_RETURN_OK) {
                log_line("FSR SR: context creation failed (%u)", static_cast<unsigned>(result));
                return false;
            }

            log_line("FSR SR: %ux%u -> %ux%u, HDR %d",
                     f.width,
                     f.height,
                     f.output_width,
                     f.output_height,
                     f.hdr);
            return true;
        }

        void camera(ffxDispatchDescUpscale &d, const Matrix *projection) {
            // Reversed Z: FidelityFX expects the far distance in cameraNear.
            d.cameraNear             = 100000.f;
            d.cameraFar              = 0.1f;
            d.cameraFovAngleVertical = 1.f;
            if (!projection)
                return;
            const auto &m = projection->at;
            if (m[1][1] > 0)
                d.cameraFovAngleVertical = static_cast<float>(2. * std::atan(1. / m[1][1]));
            if (m[2][3] > 0 && m[2][2] >= 0) {
                d.cameraFar = static_cast<float>(m[2][3] / (1. + m[2][2]));
                if (m[2][2] > 0)
                    d.cameraNear = static_cast<float>(m[2][3] / m[2][2]);
            }
        }

        bool dispatch_fsr(const Inputs &in, bool reset) {
            const auto &f = s.config;
            if (!s.effect && !create_fsr(f))
                return false;
            ffxDispatchDescUpscale d {};
            d.header.type       = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
            d.commandList       = s.list.Get();
            d.color             = ffxApiGetResourceDX12(s.textures[0].dx12.Get(),
                                                        FFX_API_RESOURCE_STATE_COMPUTE_READ);
            d.depth             = ffxApiGetResourceDX12(s.textures[1].dx12.Get(),
                                                        FFX_API_RESOURCE_STATE_COMPUTE_READ);
            d.motionVectors     = ffxApiGetResourceDX12(s.textures[2].dx12.Get(),
                                                        FFX_API_RESOURCE_STATE_COMPUTE_READ);
            d.output            = ffxApiGetResourceDX12(s.textures[3].dx12.Get(),
                                                        FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
            d.renderSize        = {f.width, f.height};
            d.upscaleSize       = {f.output_width, f.output_height};
            d.jitterOffset      = {in.jitter_x, in.jitter_y};
            d.motionVectorScale = {1.F, 1.F};
            d.reset             = reset;
            d.preExposure = d.viewSpaceToMetersFactor = 1.F;
            const auto now                            = Clock::now();
            d.frameTimeDelta =
                reset
                    ? 16.67F
                    : std::clamp(std::chrono::duration<float, std::milli>(now - s.previous).count(),
                                 0.1F,
                                 1000.F);
            s.previous = now;
            camera(d, in.projection);
            const auto result = s.api.Dispatch(&s.effect, &d.header);
            if (result == FFX_API_RETURN_OK)
                return true;
            log_line("FSR SR: dispatch failed (%u)", static_cast<unsigned>(result));
            return false;
        }

        Api load_intel() {
            const auto dll = load(L"libxess.dll");
            if (!dll)
                return {};

            return {
                std::bit_cast<decltype(Api::create)>(GetProcAddress(dll, "xessD3D12CreateContext")),
                std::bit_cast<decltype(Api::init)>(GetProcAddress(dll, "xessD3D12Init")),
                std::bit_cast<decltype(Api::execute)>(GetProcAddress(dll, "xessD3D12Execute")),
                std::bit_cast<decltype(Api::destroy)>(GetProcAddress(dll, "xessDestroyContext"))};
        }

        constexpr xess_quality_settings_t preset(const Config &f) {
            if (f.width == f.output_width && f.height == f.output_height)
                return XESS_QUALITY_SETTING_AA;
            switch (f.quality) {
                case 1:
                    return XESS_QUALITY_SETTING_BALANCED;
                case 2:
                    return XESS_QUALITY_SETTING_PERFORMANCE;
                case 3:
                    return XESS_QUALITY_SETTING_ULTRA_PERFORMANCE;
                case 4:
                    return XESS_QUALITY_SETTING_ULTRA_QUALITY;
                case 5:
                    return XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS;
                default:
                    return XESS_QUALITY_SETTING_QUALITY;
            }
        }

        bool check_intel(xess_result_t result, const char *operation) {
            if (result >= XESS_RESULT_SUCCESS)
                return true;
            log_line("XeSS SR: %s failed (%d)", operation, static_cast<int>(result));
            return false;
        }

        bool dispatch_xess(const Inputs &in, bool reset) {
            const auto &f = s.config;
            if (!s.xess) {
                static const Api sdk = load_intel();
                if (!sdk.create || !sdk.init || !sdk.execute || !sdk.destroy) {
                    log_line("XeSS SR: libxess.dll unavailable or missing exports");
                    return false;
                }
                s.intel = sdk;
                if (!check_intel(sdk.create(s.device.Get(), &s.xess), "context creation"))
                    return false;
                xess_d3d12_init_params_t init {};
                init.outputResolution = {f.output_width, f.output_height};
                init.qualitySetting   = preset(f);
                init.initFlags =
                    XESS_INIT_FLAG_INVERTED_DEPTH |
                    (f.hdr ? XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE : XESS_INIT_FLAG_LDR_INPUT_COLOR);
                if (!check_intel(sdk.init(s.xess, &init), "initialization"))
                    return false;
                log_line("XeSS SR: %ux%u -> %ux%u, preset %d, HDR %d",
                         f.width,
                         f.height,
                         f.output_width,
                         f.output_height,
                         static_cast<int>(init.qualitySetting),
                         f.hdr);
            }
            xess_d3d12_execute_params_t params {};
            params.pColorTexture    = s.textures[0].dx12.Get();
            params.pDepthTexture    = s.textures[1].dx12.Get();
            params.pVelocityTexture = s.textures[2].dx12.Get();
            params.pOutputTexture   = s.textures[3].dx12.Get();
            params.inputWidth       = f.width;
            params.inputHeight      = f.height;
            params.jitterOffsetX    = in.jitter_x;
            params.jitterOffsetY    = in.jitter_y;
            params.exposureScale    = 1.f;
            params.resetHistory     = reset;
            return check_intel(s.intel.execute(s.xess, s.list.Get(), &params), "execution");
        }

        void transition(bool enter) {
            D3D12_RESOURCE_BARRIER barriers[4] {};
            for (UINT i = 0; i < 4; ++i) {
                auto &b       = barriers[i].Transition;
                b.pResource   = s.textures[i].dx12.Get();
                b.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                b.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                b.StateAfter  = i == 3 ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                                       : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                if (!enter)
                    std::swap(b.StateBefore, b.StateAfter);
            }
            s.list->ResourceBarrier(4, barriers);
        }
    } // namespace

    static void release_state() {
        retire(s.submitted);

        release_effects();
        s = {};
    }

    void shutdown() {
        std::lock_guard lock(state_lock);
        stopped = true;
        release_state();
    }

    auto evaluate(ID3D11DeviceContext *ctx, const Inputs &in) -> bool {
        std::lock_guard lock(state_lock);
        if (stopped || !ctx || ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
            return false;
        const auto fail = [] {
            release_state();
            return false;
        };
        if (s.context.Get() != ctx) {
            release_state();
            if (!initialize(ctx))
                return fail();
        }
        const std::array sources {in.color, in.depth, in.motion, in.output};
        bool             reset     = in.reset;
        auto            &allocator = s.allocators[s.next];
        if (!allocator && !check(s.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                                  IID_PPV_ARGS(&allocator)),
                                 "allocator"))
            return fail();
        if (!prepare(sources, in, reset) || !retire(s.busy[s.next]) ||
            !check(allocator->Reset(), "allocator reset") ||
            !check(s.list->Reset(allocator.Get(), nullptr), "list reset"))
            return fail();
        transition(true);
        if (!(in.xess ? dispatch_xess(in, reset) : dispatch_fsr(in, reset)))
            return fail();
        transition(false);
        if (!check(s.list->Close(), "list close"))
            return fail();

        // One ordered timeline: D3D11 copies -> D3D12 dispatch -> D3D11 copy back.
        for (size_t i = 0; i < 3; ++i)
            ctx->CopyResource(s.textures[i].dx11.Get(), sources[i]);
        if (!check(s.context->Signal(s.fence11.Get(), ++s.serial), "input signal"))
            return fail();
        ctx->Flush();
        if (!check(s.queue->Wait(s.fence.Get(), s.serial), "input wait"))
            return fail();
        ID3D12CommandList *lists[] = {s.list.Get()};
        s.queue->ExecuteCommandLists(1, lists);
        if (!check(s.queue->Signal(s.fence.Get(), ++s.serial), "output signal"))
            return fail();
        s.submitted = s.busy[s.next] = s.serial;
        s.next                       = (s.next + 1) % s.allocators.size();
        if (!check(s.context->Wait(s.fence11.Get(), s.serial), "output wait"))
            return fail();
        ctx->CopyResource(in.output, s.textures[3].dx11.Get());
        return true;
    }
} // namespace vendor_sr
