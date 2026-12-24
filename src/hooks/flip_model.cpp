#include "flip_model.hpp"

#include <d3d11.h>
#include <dxgi1_5.h>
#include <intrin.h>
#include <mutex>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <windows.h>

#include <safetyhook/inline_hook.hpp>
#include <utility>

#include "logger.hpp"

namespace {
    using Microsoft::WRL::ComPtr;
    // Dunia creates a temporary blt chain before releasing the previous chain on
    // the same HWND. DXGI permits only one flip chain per window. Let DXGI own
    // the reservation so we neither extend the chain's lifetime nor hook Release.
    constexpr GUID ownerKey {
        0x521a4744, 0xbd61, 0x4124, {0x97, 0xa4, 0x88, 0x04, 0x20, 0x15, 0x27, 0x49}};
    class FlipWindow final : public Microsoft::WRL::RuntimeClass<
                                 Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                                 IUnknown> {
        inline static std::mutex  mutex;
        inline static FlipWindow *head   = nullptr;
        FlipWindow               *next   = nullptr;
        HWND                      window = nullptr;

      public:
        bool reserve(HWND hwnd) {
            const std::lock_guard guard(mutex);
            for (auto *it = head; it; it = it->next)
                if (it->window == hwnd)
                    return false;
            window = hwnd;
            next   = head;
            head   = this;
            return true;
        }

        ~FlipWindow() override {
            if (!window)
                return;
            const std::lock_guard guard(mutex);
            auto                **link = &head;
            while (*link != this)
                link = &(*link)->next;
            *link = next;
        }
    };
    bool allowTearing;
    using CreateChain = HRESULT(STDMETHODCALLTYPE *)(IDXGIFactory *,
                                                     IUnknown *,
                                                     DXGI_SWAP_CHAIN_DESC *,
                                                     IDXGISwapChain **);
    using Present     = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT);
    using GetDesc     = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, DXGI_SWAP_CHAIN_DESC *);
    GetDesc originalDesc;
    using Resize =
        HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT, UINT, DXGI_FORMAT, UINT);

    decltype(&CreateDXGIFactory1) originalFactory;
    CreateChain                  originalCreate;
    Present                      originalPresent;
    Resize                       originalResize;

    // Store state on the chain itself so recreation requires no Release hook or retained COM
    // references.
    constexpr GUID chainKey {
        0x59541f49, 0xbead, 0x4909, {0xa7, 0xf4, 0xd2, 0xfa, 0x22, 0x7a, 0x59, 0x38}};
    struct ChainState {
        UINT             tearing;
        UINT             buffers;
        DXGI_SWAP_EFFECT effect;
        UINT             lastInterval = UINT_MAX;
        UINT             lastFlags    = UINT_MAX;
        bool             rejected     = false;
        UINT             originalTearing = 0;
    };

    bool GetState(IDXGISwapChain *chain, ChainState &state) {
        UINT size = sizeof(state);
        return chain->GetPrivateData(chainKey, &size, &state) == S_OK && size == sizeof(state);
    }

    template<auto detour>
    bool Hook(void *target, decltype(detour) &original, const char *name) {
        static std::mutex             mutex;
        static safetyhook::InlineHook hook;
        static void                  *installed = nullptr;
        const std::lock_guard         guard(mutex);
        if (installed) {
            if (installed != target)
                log::get()->warn("Graphics: unexpected second {} target", name);
            return installed == target;
        }
        auto result = safetyhook::InlineHook::create(target,
                                                     reinterpret_cast<void *>(detour),
                                                     safetyhook::InlineHook::StartDisabled);
        if (!result) {
            log::get()->error("Graphics: failed to create {} hook", name);
            return false;
        }
        // Publish the trampoline before another thread can enter the detour.
        hook     = std::move(*result);
        original = hook.original<decltype(detour)>();
        if (!hook.enable()) {
            hook.reset();
            original = nullptr;
            log::get()->error("Graphics: failed to enable {} hook", name);
            return false;
        }
        installed = target;
        log::get()->debug("Graphics: hooked {} ({})", name, target);
        return true;
    }

    // Dunia reuses GetDesc when rebuilding presentation after the legal screens.
    // Keep its logical description separate from DXGI's actual flip buffers.
    HRESULT STDMETHODCALLTYPE DescHook(IDXGISwapChain *chain, DXGI_SWAP_CHAIN_DESC *desc) {
        const auto hr = originalDesc(chain, desc);
        ChainState state {};
        HMODULE    caller = nullptr;
        if (SUCCEEDED(hr) && desc && GetState(chain, state) &&
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(_ReturnAddress()),
                               &caller) &&
            caller == GetModuleHandleW(nullptr)) {
            desc->BufferCount = state.buffers;
            desc->SwapEffect  = state.effect;
            desc->Flags = (desc->Flags & ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) | state.originalTearing;
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE PresentHook(IDXGISwapChain *chain, UINT interval, UINT flags) {
        ChainState state {};
        if ((flags & DXGI_PRESENT_TEST) || !GetState(chain, state))
            return originalPresent(chain, interval, flags);

        const UINT requested = flags;
        flags &= ~DXGI_PRESENT_ALLOW_TEARING;
        if (state.tearing && !state.rejected && interval == 0) {
            BOOL fullscreen = FALSE;
            if (SUCCEEDED(chain->GetFullscreenState(&fullscreen, nullptr)) && !fullscreen)
                flags |= DXGI_PRESENT_ALLOW_TEARING;
        }

        // Flip presentation unbinds the back buffer. Restore the game's cached OM bindings.
        ComPtr<ID3D11Device> device;
        const auto           present = [&] {
            HRESULT hr = originalPresent(chain, interval, flags);
            const bool rejected = (flags & DXGI_PRESENT_ALLOW_TEARING) &&
                                  (hr == DXGI_ERROR_INVALID_CALL || hr == E_INVALIDARG);
            if (rejected) {
                log::get()->warn("FlipModel: Present rejected tearing (0x{:08X}), retrying without it",
                                 static_cast<DWORD>(hr));
                flags &= ~DXGI_PRESENT_ALLOW_TEARING;
                hr = originalPresent(chain, interval, flags);
            }
            if (rejected || (hr == S_OK &&
                             (state.lastInterval != interval || state.lastFlags != flags))) {
                static std::mutex     mutex;
                const std::lock_guard guard(mutex);
                if (GetState(chain, state)) {
                    state.rejected |= rejected;
                    if (hr == S_OK) {
                        state.lastInterval = interval;
                        state.lastFlags    = flags;
                        log::get()->info(
                            "FlipModel: Present chain={} interval={} flags=0x{:X} -> 0x{:X}",
                            static_cast<void *>(chain),
                            interval,
                            requested,
                            flags);
                    }
                    chain->SetPrivateData(chainKey, sizeof(state), &state);
                }
            }
            return hr;
        };
        if (FAILED(chain->GetDevice(IID_PPV_ARGS(&device))))
            return present();
        ComPtr<ID3D11DeviceContext> context;
        device->GetImmediateContext(&context);
        ID3D11RenderTargetView        *targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] {};
        ComPtr<ID3D11DepthStencilView> depth;
        context->OMGetRenderTargets(ARRAYSIZE(targets), targets, &depth);
        const HRESULT hr    = present();
        UINT          count = ARRAYSIZE(targets);
        while (count && !targets[count - 1])
            --count;
        if (count && SUCCEEDED(hr))
            context->OMSetRenderTargets(count, targets, depth.Get());
        for (auto *target : targets)
            if (target)
                target->Release();
        return hr;
    }

    HRESULT STDMETHODCALLTYPE ResizeHook(IDXGISwapChain *chain,
                                         UINT            count,
                                         UINT            width,
                                         UINT            height,
                                         DXGI_FORMAT     format,
                                         UINT            flags) {
        ChainState state {};
        if (!GetState(chain, state))
            return originalResize(chain, count, width, height, format, flags);
        const auto buffers     = count == 1 ? 2u : count; // Zero keeps the current count.
        const auto actualFlags = (flags & ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) | state.tearing;
        const auto hr          = originalResize(chain, buffers, width, height, format, actualFlags);
        log::get()->log(
            FAILED(hr) ? spdlog::level::warn : spdlog::level::info,
            "FlipModel: ResizeBuffers({}, {}x{}, format {}, flags 0x{:X}) -> ({}, flags 0x{:X}) = 0x{:08X}",
            count,
            width,
            height,
            static_cast<UINT>(format),
            flags,
            buffers,
            actualFlags,
            static_cast<DWORD>(hr));
        return hr;
    }

    void LogDesc(const char *label, const DXGI_SWAP_CHAIN_DESC &d) {
        const char *effect = "unknown";
        switch (d.SwapEffect) {
            case DXGI_SWAP_EFFECT_DISCARD:
                effect = "DISCARD (blt)";
                break;
            case DXGI_SWAP_EFFECT_SEQUENTIAL:
                effect = "SEQUENTIAL (blt)";
                break;
            case DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL:
                effect = "FLIP_SEQUENTIAL";
                break;
            case DXGI_SWAP_EFFECT_FLIP_DISCARD:
                effect = "FLIP_DISCARD";
                break;
        }
        log::get()->info(
            "FlipModel: {} {}, {} buffers, {}x{} format {}, MSAA {}, windowed {}, flags 0x{:X}",
            label,
            effect,
            d.BufferCount,
            d.BufferDesc.Width,
            d.BufferDesc.Height,
            static_cast<UINT>(d.BufferDesc.Format),
            d.SampleDesc.Count,
            d.Windowed,
            d.Flags);
    }

    HRESULT STDMETHODCALLTYPE CreateHook(IDXGIFactory         *factory,
                                         IUnknown             *device,
                                         DXGI_SWAP_CHAIN_DESC *desc,
                                         IDXGISwapChain      **out) {
        HMODULE              caller = nullptr;
        ComPtr<ID3D11Device> d3d;
        if (!desc || !device || !out || !desc->OutputWindow ||
            !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(_ReturnAddress()),
                                &caller) ||
            caller != GetModuleHandleW(nullptr) ||
            FAILED(device->QueryInterface(IID_PPV_ARGS(&d3d))))
            return originalCreate(factory, device, desc, out);

        LogDesc("game asked for", *desc);
        const auto createOriginal = [&] {
            const HRESULT        hr = originalCreate(factory, device, desc, out);
            DXGI_SWAP_CHAIN_DESC actual {};
            if (FAILED(hr) || !*out)
                log::get()->error("FlipModel: unmodified chain unavailable (0x{:08X})",
                                  static_cast<DWORD>(hr));
            else if (SUCCEEDED((*out)->GetDesc(&actual)))
                LogDesc("unmodified swap chain is", actual);
            return hr;
        };
        ComPtr<ID3D11DeviceContext> context;
        d3d->GetImmediateContext(&context);
        context->Flush();
        // Don't silently change MSAA or color space: incompatible requests use the original
        // description.
        const bool nativeFlip = desc->SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD ||
                                desc->SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        if (desc->Windowed && desc->SampleDesc.Count == 1 &&
            !(desc->Flags & DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE) &&
            (desc->SwapEffect == DXGI_SWAP_EFFECT_DISCARD ||
             desc->SwapEffect == DXGI_SWAP_EFFECT_SEQUENTIAL || (nativeFlip && allowTearing))) {
            auto owner = Microsoft::WRL::Make<FlipWindow>();
            if (!owner || !owner->reserve(desc->OutputWindow)) {
                if (owner)
                    log::get()->debug(
                        "FlipModel: window {} still owns a flip chain, keeping original request",
                        static_cast<void *>(desc->OutputWindow));
                else
                    log::get()->warn("FlipModel: could not allocate window tracking state");
                return createOriginal();
            }
            DXGI_SWAP_CHAIN_DESC flip = *desc;
            if (!nativeFlip)
                flip.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            if (flip.BufferCount < 2)
                flip.BufferCount = 2;
            ComPtr<IDXGIFactory5> factory5;
            BOOL                  tearing = FALSE;
            flip.Flags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
            if (allowTearing && SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&factory5))) &&
                SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING,
                                                        &tearing,
                                                        sizeof(tearing))) &&
                tearing)
                flip.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
            else if (allowTearing)
                log::get()->info("FlipModel: tearing unsupported, using flip without tearing");

            ComPtr<IDXGISwapChain> chain;
            HRESULT hr = originalCreate(factory, device, &flip, &chain);
            if (FAILED(hr) && (flip.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING)) {
                log::get()->warn("FlipModel: creation failed (0x{:08X}), retrying without tearing",
                                 static_cast<DWORD>(hr));
                flip.Flags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
                hr = originalCreate(factory, device, &flip, chain.ReleaseAndGetAddressOf());
            }
            if (SUCCEEDED(hr) && chain) {
                DXGI_SWAP_CHAIN_DESC actual {};
                auto               **table = *reinterpret_cast<void ***>(chain.Get());
                if (SUCCEEDED(chain->GetDesc(&actual)) &&
                    actual.SwapEffect == flip.SwapEffect &&
                    Hook<PresentHook>(table[8], originalPresent, "Present") &&
                    Hook<DescHook>(table[12], originalDesc, "GetDesc") &&
                    Hook<ResizeHook>(table[13], originalResize, "ResizeBuffers")) {
                    ChainState state {actual.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING,
                                      desc->BufferCount, desc->SwapEffect};
                    state.originalTearing = desc->Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
                    if (SUCCEEDED(chain->SetPrivateDataInterface(ownerKey, owner.Get())) &&
                        SUCCEEDED(chain->SetPrivateData(chainKey, sizeof(state), &state))) {
                        LogDesc("swap chain is now", actual);
                        *out = chain.Detach();
                        return hr;
                    }
                }
                chain.Reset();
                context->Flush();
                log::get()->warn("FlipModel: chain setup failed, retrying original");
            } else {
                log::get()->warn("FlipModel: flip creation failed (0x{:08X}), retrying original",
                                 static_cast<DWORD>(hr));
            }
        }
        return createOriginal();
    }

    HRESULT WINAPI FactoryHook(REFIID iid, void **out) {
        const HRESULT hr = originalFactory(iid, out);
        if (SUCCEEDED(hr) && out && *out) {
            ComPtr<IDXGIFactory> factory;
            if (SUCCEEDED(static_cast<IUnknown *>(*out)->QueryInterface(IID_PPV_ARGS(&factory)))) {
                auto **table = *reinterpret_cast<void ***>(factory.Get());
                Hook<CreateHook>(table[10], originalCreate, "CreateSwapChain");
            }
        }
        return hr;
    }
} // namespace

void hooks::install_flip_model(bool enableTearing) {
    allowTearing = enableTearing;
    // FCPrimal.exe imports CreateDXGIFactory1 and D3D11CreateDevice separately.
    const HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
    auto *target       = dxgi ? reinterpret_cast<void *>(GetProcAddress(dxgi, "CreateDXGIFactory1"))
                              : nullptr;
    if (!target || !Hook<FactoryHook>(target, originalFactory, "CreateDXGIFactory1"))
        log::get()->warn("FlipModel: unavailable, leaving game presentation unchanged");
}
