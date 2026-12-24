#include "vendor_fg.h"
#include "antilag.hpp"
#include "log.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>
#include <ffx_api/dx12/ffx_api_dx12.h>
#include <ffx_api/ffx_api_loader.h>
#include <ffx_api/ffx_framegeneration.h>
#include <xell/xell_d3d12.h>
#include <xess_fg/xefg_swapchain_d3d12.h>

namespace vendor_fg
{
namespace
{
    // Like the presenter, successful contexts live until process exit. All
    // calls are on the Present thread, including synchronous FSR dispatch.
    ffxFunctions amd {};
    ffxContext swap {}, effect {};
    IDXGISwapChain4* proxy {};
    DXGI_SWAP_CHAIN_DESC1 description {};
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC windowed {};
    ID3D12Device* device {};

    xell_context_handle_t latency {};
    xefg_swapchain_handle_t intel {};
    decltype(&xellD3D12CreateContext) create_latency;
    decltype(&xellDestroyContext) destroy_latency;
    decltype(&xellSetSleepMode) sleep_mode;
    decltype(&xellSleep) sleep_frame;
    decltype(&xellAddMarkerData) marker;
    decltype(&xefgSwapChainD3D12CreateContext) create_context;
    decltype(&xefgSwapChainD3D12InitFromSwapChainDesc) init;
    decltype(&xefgSwapChainD3D12GetSwapChainPtr) get_chain;
    decltype(&xefgSwapChainD3D12TagFrameResource) tag_resource;
    decltype(&xefgSwapChainTagFrameConstants) tag_constants;
    decltype(&xefgSwapChainSetLatencyReduction) set_latency;
    decltype(&xefgSwapChainSetEnabled) set_enabled;
    decltype(&xefgSwapChainSetPresentId) set_id;
    decltype(&xefgSwapChainGetLastPresentStatus) get_status;
    decltype(&xefgSwapChainDestroy) destroy_context;

    uint32_t id {};
    bool enabled {}, failed {}, reset {}, hudless {};
    double previous {};
    HWND game_window {};
    HMONITOR display_monitor {};
    float base_cap {};

    // Streamline doesn't see FSR's interpolated presents. Round the VRR
    // output limit first so odd limits (171 FPS) retain the half frame.
    auto base_rate(double hz) -> float {
        return static_cast<float>(std::round(hz - 0.00028 * hz * hz) * 0.5);
    }

    auto display_cap(HMONITOR monitor) -> float {
        MONITORINFOEXW info {};
        info.cbSize = sizeof(info);
        if (!GetMonitorInfoW(monitor, &info))
            return 0.0F;

        // EnumDisplaySettings truncates fractional rates (e.g. 179.98 Hz).
        UINT32 count {}, modes {};
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &count, &modes) == ERROR_SUCCESS) {
            std::vector<DISPLAYCONFIG_PATH_INFO> paths(count);
            std::vector<DISPLAYCONFIG_MODE_INFO> config(modes);
            if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &count, paths.data(), &modes,
                                   config.data(), nullptr) == ERROR_SUCCESS) {
                paths.resize(count);
                for (const auto &path : paths) {
                    DISPLAYCONFIG_SOURCE_DEVICE_NAME name {};
                    name.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(name),
                                   path.sourceInfo.adapterId, path.sourceInfo.id};
                    const auto rate = path.targetInfo.refreshRate;
                    if (rate.Denominator && rate.Numerator &&
                        DisplayConfigGetDeviceInfo(&name.header) == ERROR_SUCCESS &&
                        wcscmp(name.viewGdiDeviceName, info.szDevice) == 0)
                        return base_rate(static_cast<double>(rate.Numerator) /
                                         rate.Denominator);
                }
            }
        }
        DEVMODEW mode {};
        mode.dmSize = sizeof(mode);
        return EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode)
                   ? base_rate(mode.dmDisplayFrequency)
                   : 0.0F;
    }

    // Holds the start of each real frame to an even rhythm. A late frame starts
    // a new rhythm instead of being caught up on: bunched frames would push
    // the doubled output into V-Sync.
    void hold_to(float fps) {
        static double next = 0.0;
        if (!(fps > 1.0F)) {
            next = 0.0;
            return;
        }
        const double t0     = time_in_ms();
        const double period = 1000.0 / static_cast<double>(fps);
        if (t0 >= next) {
            next = t0 + period;
            return;
        }
        static HANDLE timer = CreateWaitableTimerExW(nullptr,
                                                     nullptr,
                                                     CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                                     TIMER_ALL_ACCESS);
        const double  left  = std::min(next - t0, period);
        const double  end   = t0 + left;
        if (timer != nullptr && left > 1.5) {
            LARGE_INTEGER due {};
            due.QuadPart = -static_cast<LONGLONG>((left - 1.0) * 10000.0);
            if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) != FALSE) {
                WaitForSingleObject(timer, 100);
            }
        }
        while (time_in_ms() < end) {
            YieldProcessor();
        }
        next = end + period;
    }

    void update_cap(ID3D12Fence* finished = nullptr, UINT64 frame = 0)
    {
        const auto monitor = MonitorFromWindow(game_window, MONITOR_DEFAULTTONEAREST);
        if (monitor == display_monitor) return;
        const auto cap = display_cap(monitor);
        if (intel && cap != base_cap && cap > 1)
        {
            // XeLL may only change its limiter while the queue is idle.
            // This fence also covers the D3D11 work that the queue waited for.
            if (!finished || (finished->GetCompletedValue() < frame &&
                FAILED(finished->SetEventOnCompletion(frame, nullptr)))) return;
            xell_sleep_params_t sleep {};
            sleep.bLowLatencyMode = 1;
            sleep.minimumIntervalUs = static_cast<uint32_t>(std::lround(500000.0 / cap));
            if (sleep_mode(latency, &sleep) < 0)
            {
                display_monitor = monitor;
                log_line("XeSS FG: keeping previous XeLL limit after monitor change");
                return;
            }
        }
        display_monitor = monitor;
        if (cap <= 1) return;
        base_cap = cap;
        log_line("%s FG: automatic pacing %.1f base / %.0f output FPS",
                 settings.frame_method == 2 ? "FSR" : "XeSS", base_cap, base_cap * 2);
    }

    HMODULE open(const wchar_t* file)
    {
        const auto path = std::wstring(settings_folder()) + file;
        HMODULE module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!module)
        {
            log_line("FG: cannot load %ls (%lu)", file, GetLastError());
            frame_generation_set_status(FrameGenerationStatus::FilesMissing);
        }
        return module;
    }

    template<class T> bool resolve(HMODULE module, const char* name, T& fn)
    {
        fn = reinterpret_cast<T>(GetProcAddress(module, name));
        if (!fn) log_line("XeSS FG: missing %s", name);
        return fn != nullptr;
    }

    bool check(int result, const char* operation)
    {
        // Intel also returns positive warnings. FidelityFX errors are positive.
        if (settings.frame_method == 2 ? result == FFX_API_RETURN_OK : result >= 0) return true;
        if (!failed) log_line("FG: %s failed (%d)", operation, result);
        failed = true;
        frame_generation_set_status(FrameGenerationStatus::Failed);
        return false;
    }

    ffxReturnCode_t interpolate(ffxDispatchDescFrameGeneration* frame, void*)
    {
        frame->reset |= reset;
        const auto result = amd.Dispatch(&effect, &frame->header);
        static unsigned calls;
        if (check(result, "FSR interpolation") && ++calls % 600 == 1)
            log_line("FSR FG: dispatch %u, %u generated, reset %d", calls, frame->numGeneratedFrames, frame->reset);
        return result;
    }

    bool configure(bool on, ID3D12Resource* clean = nullptr)
    {
        ffxConfigureDescFrameGeneration config {};
        config.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        config.swapChain = proxy;
        config.frameID = id;
        config.frameGenerationEnabled = on;
        config.allowAsyncWorkloads = false;
        config.frameGenerationCallback = on ? interpolate : nullptr;
        config.generationRect = { 0, 0, int(description.Width), int(description.Height) };
        if (clean) config.HUDLessColor = ffxApiGetResourceDX12(clean, FFX_API_RESOURCE_STATE_COMMON);
        return check(amd.Configure(&effect, &config.header), "FSR configure");
    }

    void disable()
    {
        if (!enabled) return;
        if (intel ? check(set_enabled(intel, 0), "XeSS disable") : configure(false)) enabled = false;
    }

    bool start_effect()
    {
        ffxCreateBackendDX12Desc backend {};
        backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
        backend.device = device;
        ffxCreateContextDescFrameGeneration desc {};
        desc.header = { FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, &backend.header };
        desc.flags = FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED;
        desc.displaySize = { description.Width, description.Height };
        desc.maxRenderSize = desc.displaySize;
        desc.backBufferFormat = ffxApiGetSurfaceFormatDX12(description.Format);
        return check(amd.CreateContext(&effect, &desc.header, nullptr), "FSR create effect");
    }

    bool prepare_fsr(ID3D12GraphicsCommandList* commands, const GenerationInput& in, float elapsed)
    {
        if (!effect && !start_effect()) return false;
        const auto& p = in.camera.projection.at;
        const auto& vp = in.camera.view_projection.at;
        ffxDispatchDescFrameGenerationPrepareCameraInfo info {};
        info.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_CAMERAINFO;
        for (int i = 0; i < 3; ++i)
        {
            info.cameraPosition[i] = float(in.camera.position[i]);
            info.cameraRight[i] = float(vp[0][i] / p[0][0]);
            info.cameraUp[i] = float(vp[1][i] / p[1][1]);
            info.cameraForward[i] = float(vp[3][i]);
        }
        ffxDispatchDescFrameGenerationPrepare prep {};
        prep.header = { FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE, &info.header };
        prep.frameID = id;
        prep.commandList = commands;
        prep.renderSize = { in.frame.render_size.width, in.frame.render_size.height };
        prep.jitterOffset = { in.frame.jitter.x, in.frame.jitter.y };
        prep.motionVectorScale = { 1.f, 1.f };
        prep.frameTimeDelta = elapsed;
        prep.viewSpaceToMetersFactor = 1.f;
        // FidelityFX expects distances at device Z=0 and Z=1 for reversed depth.
        prep.cameraNear = p[2][2] > 0 ? float(p[2][3] / p[2][2]) : 100000.f;
        prep.cameraFar = float(p[2][3] / (1 + p[2][2]));
        prep.cameraFovAngleVertical = float(2 * std::atan(1 / p[1][1]));
        prep.depth = ffxApiGetResourceDX12(in.depth, FFX_API_RESOURCE_STATE_COMMON);
        prep.motionVectors = ffxApiGetResourceDX12(in.motion, FFX_API_RESOURCE_STATE_COMMON);
        enabled = true; // Undo even a partially applied configuration on failure.
        return configure(true, in.picture_without_interface) &&
               check(amd.Dispatch(&effect, &prep.header), "FSR prepare");
    }

    bool tag(xefg_swapchain_resource_type_t type, ID3D12Resource* texture, Size size)
    {
        xefg_swapchain_d3d12_resource_data_t data {};
        data.type = type;
        data.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
        data.incomingState = D3D12_RESOURCE_STATE_COMMON;
        data.resourceSize = { size.width, size.height };
        data.pResource = texture;
        return check(tag_resource(intel, nullptr, id, &data), "XeSS tag");
    }

    bool prepare_xess(const GenerationInput& in, float elapsed)
    {
        // The game supplies camera-relative matrices. Restore world translation
        // before transposing into XeSS's row-vector convention.
        Matrix inverse;
        if (!invert(in.camera.projection, inverse)) return false;
        Matrix view = multiply(inverse, in.camera.view_projection);
        xefg_swapchain_frame_constant_data_t data {};
        for (int row = 0; row < 4; ++row)
        {
            for (int axis = 0; axis < 3; ++axis)
                view.at[row][3] -= view.at[row][axis] * in.camera.position[axis];
            for (int col = 0; col < 4; ++col)
            {
                data.viewMatrix[col * 4 + row] = float(view.at[row][col]);
                data.projectionMatrix[col * 4 + row] = float(in.camera.projection.at[row][col]);
            }
        }
        data.jitterOffsetX = std::clamp(in.frame.jitter.x, -.5f, .5f);
        data.jitterOffsetY = std::clamp(in.frame.jitter.y, -.5f, .5f);
        data.motionVectorScaleX = data.motionVectorScaleY = 1.f;
        data.resetHistory = reset;
        data.frameRenderTime = elapsed;
        if (!enabled) enabled = check(set_enabled(intel, 1), "XeSS enable");
        return enabled && tag(XEFG_SWAPCHAIN_RES_DEPTH, in.depth, in.frame.render_size) &&
               tag(XEFG_SWAPCHAIN_RES_MOTION_VECTOR, in.motion, in.frame.render_size) &&
               (!hudless || tag(XEFG_SWAPCHAIN_RES_HUDLESS_COLOR, in.picture_without_interface, in.frame.output_size)) &&
               check(tag_constants(intel, id, &data), "XeSS constants");
    }
}

bool load()
{
    if (settings.frame_method == 2)
    {
        HMODULE module = open(L"amd_fidelityfx_dx12.dll");
        if (!module) return false;
        ffxLoadFunctions(&amd, module);
        if (amd.CreateContext && amd.DestroyContext && amd.Configure && amd.Dispatch) return true;
        log_line("FSR FG: missing FidelityFX exports");
        return false;
    }
    HMODULE ll = open(L"libxell.dll");
    HMODULE fg = ll ? open(L"libxess_fg.dll") : nullptr;
    return fg && resolve(ll, "xellD3D12CreateContext", create_latency) &&
           resolve(ll, "xellDestroyContext", destroy_latency) &&
           resolve(ll, "xellSetSleepMode", sleep_mode) &&
           resolve(ll, "xellSleep", sleep_frame) &&
           resolve(ll, "xellAddMarkerData", marker) &&
           resolve(fg, "xefgSwapChainD3D12CreateContext", create_context) &&
           resolve(fg, "xefgSwapChainD3D12InitFromSwapChainDesc", init) &&
           resolve(fg, "xefgSwapChainD3D12GetSwapChainPtr", get_chain) &&
           resolve(fg, "xefgSwapChainD3D12TagFrameResource", tag_resource) &&
           resolve(fg, "xefgSwapChainTagFrameConstants", tag_constants) &&
           resolve(fg, "xefgSwapChainSetLatencyReduction", set_latency) &&
           resolve(fg, "xefgSwapChainSetEnabled", set_enabled) &&
           resolve(fg, "xefgSwapChainSetPresentId", set_id) &&
           resolve(fg, "xefgSwapChainGetLastPresentStatus", get_status) &&
           resolve(fg, "xefgSwapChainDestroy", destroy_context);
}

bool create(ID3D12Device* source, IDXGIFactory5* factory, ID3D12CommandQueue* queue,
            HWND window, const DXGI_SWAP_CHAIN_DESC1& desc, IDXGISwapChain3** chain)
{
    device = source;
    description = desc;
    game_window = window;
    update_cap();
    if (settings.frame_method == 2)
    {
        windowed.Windowed = TRUE;
        ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 create_swap {};
        create_swap.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
        create_swap.swapchain = &proxy;
        create_swap.hwnd = window;
        create_swap.desc = &description;
        create_swap.fullscreenDesc = &windowed;
        create_swap.dxgiFactory = factory;
        create_swap.gameQueue = queue;
        const auto result = amd.CreateContext(&swap, &create_swap.header, nullptr);
        *chain = proxy;
        if (!check(result, "FSR swapchain") || !proxy) return false;
        log_line("FSR FG: created DX12 swapchain");
        return true;
    }
    xell_sleep_params_t sleep {};
    sleep.bLowLatencyMode = 1;
    // XeLL limits presented frames, not the real frames submitted to FSR.
    if (base_cap > 1) sleep.minimumIntervalUs = static_cast<uint32_t>(std::lround(500000.0 / base_cap));
    xefg_swapchain_d3d12_init_params_t params {};
    params.initFlags = XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH;
    params.maxInterpolatedFrames = 1;
    params.uiMode = XEFG_SWAPCHAIN_UI_MODE_AUTO;
    if (!check(create_latency(device, &latency), "XeLL create") || !latency ||
        !check(sleep_mode(latency, &sleep), "XeLL sleep mode") ||
        !check(create_context(device, &intel), "XeSS create") || !intel ||
        !check(set_latency(intel, latency), "XeSS connect XeLL") ||
        !check(init(intel, window, &desc, nullptr, queue, factory, &params), "XeSS swapchain") ||
        !check(get_chain(intel, IID_PPV_ARGS(chain)), "XeSS get swapchain") || !*chain) return false;
    log_line("XeSS FG: created DX12 swapchain with XeLL");
    return true;
}

void release_fsr()
{
    if (swap) amd.DestroyContext(&swap, nullptr);
    swap = nullptr;
    proxy = nullptr;
}

void abandon()
{
    if (frame_generation_status() != FrameGenerationStatus::FilesMissing)
        frame_generation_set_status(FrameGenerationStatus::Failed);
    release_fsr();
    if (intel && destroy_context(intel) < 0) { intel = nullptr; return; }
    intel = nullptr;
    if (latency) destroy_latency(latency);
    latency = nullptr;
}

void refresh_cap(ID3D12Fence* finished, UINT64 frame)
{
    update_cap(finished, frame);
}

void begin_frame()
{
    if (swap)
    {
        hold_to(enabled ? base_cap : 0.f);
        antilag::before_input();
    }
    if (!intel) return;
    if (++id == 0) ++id;
    check(sleep_frame(latency, id), "XeLL sleep");
    marker(latency, id, XELL_SIMULATION_START);
    marker(latency, id, XELL_SIMULATION_END);
    marker(latency, id, XELL_RENDERSUBMIT_START);
}

bool prepare(ID3D12GraphicsCommandList* commands, const GenerationInput* input)
{
    if (intel)
    {
        if (!id) begin_frame();
    }
    else ++id;
    const Size display { description.Width, description.Height };
    bool use = !failed && input && input->depth && input->motion && input->frame.output_size == display &&
               !input->frame.render_size.is_empty() && input->frame.render_size.width <= display.width &&
               input->frame.render_size.height <= display.height &&
               input->camera.projection.at[0][0] > 0 && input->camera.projection.at[1][1] > 0;
    if (use)
    {
        const double now = time_in_ms();
        const float elapsed = float(now - previous);
        previous = now;
        reset = !enabled || input->frame.history_is_broken || elapsed > 250 ||
                hudless != (input->picture_without_interface != nullptr);
        hudless = input->picture_without_interface != nullptr;
        const float delta = reset ? 16.67f : std::clamp(elapsed, 1.f, 250.f);
        use = intel ? prepare_xess(*input, delta) : prepare_fsr(commands, *input, delta);
    }
    if (intel && !check(set_id(intel, id), "XeSS present ID")) use = false;
    if (!use) disable();
    return use;
}

void before_present()
{
    if (swap) antilag::mark_end_of_frame_rendering(proxy);
    if (!intel) return;
    marker(latency, id, XELL_RENDERSUBMIT_END);
    marker(latency, id, XELL_PRESENT_START);
}

void after_present()
{
    if (!intel) return;
    marker(latency, id, XELL_PRESENT_END);
    xefg_swapchain_present_status_t status {};
    if (!enabled || !check(get_status(intel, &status), "XeSS present status")) return;
    // A single missed interpolation need not disable subsequent frames.
    static int reported;
    if (status.frameGenResult < 0 && status.frameGenResult != reported)
    {
        reported = status.frameGenResult;
        log_line("XeSS FG: interpolation failed (%d)", reported);
    }
    static unsigned frames, generated;
    if (status.framesPresented > 1) generated += status.framesPresented - 1;
    if (++frames == 10 || frames % 600 == 0)
        log_line("XeSS FG: %u real frames, %u generated, result %d", frames, generated, int(status.frameGenResult));
}

void pause(Size next)
{
    if (swap) ++id;
    disable();
    description.Width = next.width;
    description.Height = next.height;
    if (!swap) return;
    ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 wait {};
    wait.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
    check(amd.Dispatch(&swap, &wait.header), "FSR drain");
    if (effect) check(amd.DestroyContext(&effect, nullptr), "FSR destroy effect");
    effect = nullptr;
}
}
