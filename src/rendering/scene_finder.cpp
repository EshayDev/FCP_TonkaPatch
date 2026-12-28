#include "scene_finder.h"
#include "context_state.h"
#include "ground_detail.h"
#include "lighting.hpp"
#include "log.h"
#include "low_resolution.h"
#include "settings.h"
#include "texture_detail.h"
#include "upscaler.h"
#include <Xinput.h>

// What the game is about to draw into.
struct Target
{
    ComPtr<ID3D11Texture2D> texture;
    D3D11_TEXTURE2D_DESC info = {};
    UINT count = 0;          // it can draw into several textures at once
    bool has_depth = false;
};

struct FrameState
{
    ComPtr<ID3D11Texture2D> geometry_depth;
    bool captured_clean = false;
    // Steps 1 and 2
    ComPtr<ID3D11Texture2D> scene, scene_depth;
    Size scene_size;
    bool scene_is_finished = false;
    bool dlaa_ran = false;

    // Step 3: the picture before SMAA, and what SMAA makes of it
    ComPtr<ID3D11Texture2D> picture, smaa_result;
    bool smaa_found_edges = false;

    // Which of the game's own anti-aliasing we saw
    bool smaa_ran = false;
    bool txaa_ran = false;
    UINT msaa_samples = 1;

    // Step 4
    bool waiting_for_dlss = false;   // depth and motion were kept
    ComPtr<ID3D11Texture2D> small_picture, large_picture;
    Size first_color, last_color;
    unsigned color_passes = 0;
};
static FrameState& frame = *new FrameState;  // never deleted, see common.h

static Size window_size;
static bool upscaler_worked_last_frame = false;
static bool native_verified, scaling_active, scaling_failed;
static bool scaled_verified;
static bool suspended_for_ui;
static ULONGLONG pause_until;
static unsigned transition_frames;
static unsigned missed_scaled_frames;
static bool last_frame_used_txaa = false;
static bool last_frame_used_smaa = false;
static UINT last_frame_msaa_samples = 1;

static OwnTexture& clean_picture = *new OwnTexture;
static Size clean_picture_size;
static DXGI_FORMAT clean_picture_format;
static bool has_clean_picture = false;


Size scene_finder_window_size() { return window_size; }
bool scene_finder_resuming() { return suspended_for_ui; }

// The pause backdrop is frozen before we see the first UI-only Present.
// Sample the pause buttons after pacing, before Dunia starts its next frame.
// Never consume an input event or alter the game's button state.
static bool pause_button_down(ULONGLONG now)
{
    if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) return true;
    static const auto read_pad = []() -> decltype(&XInputGetState) {
        // Reuse the game's controller runtime rather than loading a second one.
        for (auto name : {L"xinput1_3.dll", L"xinput1_4.dll", L"xinput9_1_0.dll"})
        {
            HMODULE module = nullptr;
            if (GetModuleHandleExW(0, name, &module))
                return reinterpret_cast<decltype(&XInputGetState)>(GetProcAddress(module, "XInputGetState"));
        }
        return nullptr;
    }();
    if (!read_pad) return false;
    static ULONGLONG retry[XUSER_MAX_COUNT] {};
    for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i)
    {
        if (now < retry[i]) continue;
        XINPUT_STATE state {};
        if (read_pad(i, &state) != ERROR_SUCCESS) retry[i] = now + 3000;
        else if (state.Gamepad.wButtons & XINPUT_GAMEPAD_START) return true;
    }
    return false;
}

void scene_finder_before_input()
{
    if (settings.mode != Mode::Scaled || !scaled_verified || !scaling_active || !game_is_in_front()) return;
    const auto now = GetTickCount64();
    if (!pause_button_down(now)) return;
    log_line("Primal pause: button down, restoring native resolution before capture");
    low_resolution_set({}, window_size);
    scaling_active = false;
    suspended_for_ui = true;
    native_verified = false;
    camera_set_sizes(window_size, window_size);
    // Give the render queue time to drain even when the menu fades in over live gameplay.
    pause_until = now + 250;
    transition_frames = 5;
}
void scene_finder_note_txaa() { frame.txaa_ran = true; }
bool scene_finder_game_uses_msaa() { return last_frame_msaa_samples > 1; }

const char* scene_finder_game_anti_aliasing()
{
    switch (last_frame_msaa_samples)
    {
    case 1: return last_frame_used_smaa ? "SMAA" : "No AA";
    case 2: return last_frame_used_txaa ? "TXAA 2x" : "MSAA 2x";
    case 4: return last_frame_used_txaa ? "TXAA 4x" : "MSAA 4x";
    case 8: return "MSAA 8x";
    default: return "MSAA";
    }
}

static Size size_of(const D3D11_TEXTURE2D_DESC& info) { return { info.Width, info.Height }; }

static DXGI_FORMAT picture_format(const D3D11_TEXTURE2D_DESC& info)
{
    if (info.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS || info.Format == DXGI_FORMAT_R8G8B8A8_UNORM)
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    if (info.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS || info.Format == DXGI_FORMAT_B8G8R8A8_UNORM)
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    return DXGI_FORMAT_UNKNOWN;
}

static bool is_normal_picture(const D3D11_TEXTURE2D_DESC& info)
{
    return picture_format(info) != DXGI_FORMAT_UNKNOWN && info.ArraySize == 1 && info.MipLevels == 1 && info.SampleDesc.Count == 1;
}


// ---- A clean picture for frame generation ----

ID3D11Texture2D* scene_finder_take_clean_picture()
{
    const bool available = has_clean_picture;
    has_clean_picture = false;
    return available ? clean_picture.texture.Get() : nullptr;
}

static void copy_clean_picture(ID3D11DeviceContext* context)
{
    D3D11_TEXTURE2D_DESC info;
    frame.picture->GetDesc(&info);
    const Size size = size_of(info);
    if (size != window_size) return;

    const auto format = picture_format(info);
    if (!is_normal_picture(info)) return;
    if (clean_picture_size != size || clean_picture_format != format)
    {
        ComPtr<ID3D11Device> device;
        context->GetDevice(&device);
        clean_picture_size = {};
        if (!clean_picture.create(device.Get(), format, size)) return;
        clean_picture_format = format;
        clean_picture_size = size;
    }
    context->CopyResource(clean_picture.texture.Get(), frame.picture.Get());
    frame.captured_clean = true;
}


// ---- Step 1: the scene ----

static bool is_possible_scene_size(Size size)
{
    if (window_size.is_empty()) return false;
    return size == (scaling_active ? quality_render_size(settings.quality, window_size) : window_size);
}

// With MSAA the game draws the scene with several samples for every pixel.
static void look_for_msaa(const Target& target)
{
    const bool is_scene_with_samples = target.has_depth && target.info.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS &&
                                       target.info.SampleDesc.Count > 1 && is_possible_scene_size(size_of(target.info));
    if (is_scene_with_samples) frame.msaa_samples = target.info.SampleDesc.Count;
}

static bool is_scene(const D3D11_TEXTURE2D_DESC& info)
{
    return (info.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS || info.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
            is_normal_picture(info)) && info.SampleDesc.Count == 1 && info.ArraySize == 1 && info.MipLevels == 1 &&
           is_possible_scene_size(size_of(info)) && (info.BindFlags & D3D11_BIND_SHADER_RESOURCE);
}

// Remembers the target if it looks like the scene. The last one before step 2 counts.
static DXGI_FORMAT depth_format(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

static void remember_scene(const Target& target, ID3D11DepthStencilView* depth)
{
    D3D11_TEXTURE2D_DESC info;
    ComPtr<ID3D11Texture2D> depth_texture = texture_behind(depth, info);
    const bool depth_fits = depth_texture && size_of(info) == size_of(target.info) && info.SampleDesc.Count == 1 &&
                            info.ArraySize == 1 && depth_format(info.Format) != DXGI_FORMAT_UNKNOWN &&
                            depth_texture == frame.geometry_depth && (info.BindFlags & D3D11_BIND_SHADER_RESOURCE);
    if (!depth_fits) return;

    frame.scene = target.texture;
    frame.scene_depth = depth_texture;
    frame.scene_size = size_of(target.info);
}


// ---- Step 2: the scene is finished ----

static bool is_first_step_after_scene(const D3D11_TEXTURE2D_DESC& info)
{
    const bool is_depth_copy = size_of(info) == frame.scene_size && (info.Format == DXGI_FORMAT_R32_TYPELESS || info.Format == DXGI_FORMAT_R32_FLOAT);
    const bool is_quarter_size = info.Width == frame.scene_size.width / 4 && info.Height == frame.scene_size.height / 4;
    const bool half_post = info.Width == frame.scene_size.width / 2 && info.Height == frame.scene_size.height / 2 &&
                           (info.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS || info.Format == DXGI_FORMAT_R16G16B16A16_FLOAT);
    return is_depth_copy || is_quarter_size || half_post;
}

// Returns true if the mod did some drawing.
static bool use_finished_scene(ID3D11DeviceContext* context)
{
    CameraView camera;
    if (!camera_peek_main_view(camera)) return false;
    frame.scene_is_finished = true;
    texture_detail_set(context, NORMAL_DETAIL);

    // While the resolution is being switched, a few frames still have the old size. Skip them.
    const bool scene_is_small = frame.scene_size.width != window_size.width;
    if (settings.mode == Mode::Off || (scene_is_small && settings.mode != Mode::Scaled)) return false;

    // The first world frame after a menu is native. Leave it to Dunia rather
    // than destroying and recreating the scaled SDK context twice per pause.
    if (suspended_for_ui && !scene_is_small && !upscaler_has_failed())
    {
        if (GetTickCount64() < pause_until) return false;
        suspended_for_ui = false;
        native_verified = true;
        scaled_verified = false;
        missed_scaled_frames = 0;
        log_line("Primal SubResolution: world camera returned, resuming scaling");
        return false;
    }

    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);

    D3D11_TEXTURE2D_DESC scene_desc{};
    frame.scene->GetDesc(&scene_desc);
    const auto format = is_normal_picture(scene_desc) ? picture_format(scene_desc) : DXGI_FORMAT_R16G16B16A16_FLOAT;
    const CD3D11_RENDER_TARGET_VIEW_DESC as_target(D3D11_RTV_DIMENSION_TEXTURE2D, format);
    const CD3D11_SHADER_RESOURCE_VIEW_DESC as_color(D3D11_SRV_DIMENSION_TEXTURE2D, format, 0, 1);
    D3D11_TEXTURE2D_DESC depth_desc{};
    frame.scene_depth->GetDesc(&depth_desc);
    const CD3D11_SHADER_RESOURCE_VIEW_DESC as_depth(D3D11_SRV_DIMENSION_TEXTURE2D, depth_format(depth_desc.Format), 0, 1);
    ComPtr<ID3D11RenderTargetView> target;
    ComPtr<ID3D11ShaderResourceView> color, depth;
    if (FAILED(device->CreateRenderTargetView(frame.scene.Get(), &as_target, &target)) ||
        FAILED(device->CreateShaderResourceView(frame.scene.Get(), &as_color, &color)) ||
        FAILED(device->CreateShaderResourceView(frame.scene_depth.Get(), &as_depth, &depth)))
    {
        static bool logged = false;
        if (!logged) log_line("found the scene, but could not read it");
        logged = true;
        return false;
    }

    fcp::rendering::finish_lighting(context);
    if (scene_is_small) frame.waiting_for_dlss = upscaler_keep_scene(context, color.Get(), depth.Get(), frame.scene_size, window_size);
    else frame.dlaa_ran = upscaler_run_dlaa(context, target.Get(), color.Get(), depth.Get());
    if (frame.dlaa_ran)
    {
        upscaler_worked_last_frame = true;
        native_verified = true;
    }
    return true;
}


// ---- Step 3: SMAA ----

// The game runs SMAA after DLAA, which would only blur the picture a second time. So the
// picture from before SMAA is put back.
//
// SMAA is recognised by its steps: first the game draws the finished picture (together with
// a second texture), then the edges that SMAA found, then the smoothed picture.
static void undo_smaa(ID3D11DeviceContext* context, const Target& target)
{
    const bool same_size = !target.has_depth && size_of(target.info) == frame.scene_size && target.info.SampleDesc.Count == 1;
    const bool is_picture = is_normal_picture(target.info);
    const bool is_edges = target.info.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS;

    if (same_size && target.count == 2 && is_picture)
    {
        frame.picture = target.texture;
        frame.smaa_found_edges = false;
    }
    else if (same_size && target.count == 1 && is_edges && frame.picture)
    {
        frame.smaa_found_edges = true;
    }
    else if (same_size && target.count == 1 && is_picture && frame.smaa_found_edges)
    {
        frame.smaa_result = target.texture;
        frame.smaa_ran = true;
    }
    else if (frame.smaa_result)
    {
        // The game goes on to something else, so SMAA is finished.
        D3D11_TEXTURE2D_DESC src{}, dst{};
        frame.picture->GetDesc(&src);
        frame.smaa_result->GetDesc(&dst);
        if (settings.method && frame.dlaa_ran && frame.picture != frame.smaa_result &&
            picture_format(src) == DXGI_FORMAT_B8G8R8A8_UNORM && picture_format(src) == picture_format(dst))
            context->CopyResource(frame.smaa_result.Get(), frame.picture.Get());
        frame.smaa_result.Reset();
        frame.picture.Reset();
        frame.smaa_found_edges = false;
    }
}


// ---- Step 4: the small picture is enlarged ----

// Returns true if the game is about to enlarge its picture.
static bool watch_for_enlarging(const Target& target)
{
    if (!frame.waiting_for_dlss || frame.large_picture || !is_normal_picture(target.info)) return false;
    const Size size = size_of(target.info);

    if (!frame.small_picture && !target.has_depth && target.count == 2 && size == frame.scene_size)
    {
        frame.small_picture = target.texture;
        return false;
    }
    if (frame.small_picture && target.count == 1 && size == window_size && !target.has_depth)
    {
        frame.large_picture = target.texture;
        return true;
    }
    return false;
}

// The game has enlarged its picture and goes on to the next step. Now DLSS replaces it.
static bool run_dlss_if_enlarged()
{
    if (!frame.large_picture) return false;

    const bool can_run = frame.waiting_for_dlss && frame.small_picture && !upscaler_has_failed();
    if (can_run)
    {
        frame.waiting_for_dlss = false;
        upscaler_worked_last_frame = upscaler_run_dlss(frame.small_picture.Get(), frame.large_picture.Get());
        static bool logged;
        if (upscaler_worked_last_frame && !logged)
        {
            log_line("Primal SubResolution: evaluated %ux%u -> %ux%u before HUD", frame.scene_size.width,
                     frame.scene_size.height, window_size.width, window_size.height);
            logged = true;
        }
    }
    frame.large_picture.Reset();
    frame.small_picture.Reset();
    return can_run;
}


// ---- All steps together ----

bool scene_finder_target_changed(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView* const* targets,
                                 ID3D11DepthStencilView* depth)
{
    if (mod_is_drawing || upscaler_has_failed() || !targets || count == 0 || count > 8 || !targets[0]) return false;

    Target target;
    target.texture = texture_behind(targets[0], target.info);
    target.has_depth = depth != nullptr;
    for (UINT i = 0; i < count; ++i)
        if (targets[i]) ++target.count;  // the game may pass more places than it uses
    if (!target.texture) return false;
    if (settings.mode == Mode::Scaled && !depth && is_normal_picture(target.info))
    {
        if (!frame.color_passes++) frame.first_color = size_of(target.info);
        frame.last_color = size_of(target.info);
    }
    look_for_msaa(target);

    // Primal geometry writes five MRTs. Only use velocity from the same depth surface
    // as the lighting pass, not reflections or a later temporal history target.
    if (!frame.scene_is_finished && depth && target.count >= 4 && is_possible_scene_size(size_of(target.info)))
    {
        D3D11_TEXTURE2D_DESC info{};
        auto geometry = texture_behind(depth, info);
        D3D11_RENDER_TARGET_VIEW_DESC motion{};
        if (count >= 5 && targets[4]) targets[4]->GetDesc(&motion);
        const bool has_velocity = motion.Format == DXGI_FORMAT_R16G16_FLOAT;
        if (geometry && info.SampleDesc.Count == 1 && size_of(info) == size_of(target.info) &&
            depth_format(info.Format) != DXGI_FORMAT_UNKNOWN && (has_velocity || !frame.geometry_depth))
        {
            if (frame.geometry_depth != geometry) frame.scene.Reset();
            frame.geometry_depth = geometry;
            if (has_velocity) upscaler_remember_motion(targets[4]);
            ground_detail_keep(context);
        }
    }

    static unsigned logged;
    if (logged < 32 && !window_size.is_empty() && (target.count > 1 || is_possible_scene_size(size_of(target.info)) || frame.scene))
    {
        D3D11_DEPTH_STENCIL_VIEW_DESC ds{};
        D3D11_RENDER_TARGET_VIEW_DESC motion{};
        if (depth) depth->GetDesc(&ds);
        if (count >= 5 && targets[4]) targets[4]->GetDesc(&motion);
        static unsigned last;
        const unsigned key = target.info.Width ^ (target.count << 14) ^ (UINT(target.info.Format) << 18) ^ (UINT(ds.Format) << 25);
        if (last != key && (logged < 8 || frame.geometry_depth || target.count >= 5))
        {
            last = key;
            ++logged;
            log_line("Primal pass: %ux%u MRT %u color %u depth %u o4 %u, geometry %d scene %d",
                     target.info.Width, target.info.Height, target.count, target.info.Format, ds.Format, motion.Format,
                     frame.geometry_depth != nullptr, frame.scene != nullptr);
        }
    }

    bool mod_has_drawn = run_dlss_if_enlarged();

    if (!frame.scene_is_finished)
    {
        if (target.count == 1 && target.has_depth && frame.geometry_depth && is_scene(target.info)) remember_scene(target, depth);
        else if (frame.scene && !target.has_depth && target.texture && target.texture != frame.scene && is_first_step_after_scene(target.info))
            mod_has_drawn |= use_finished_scene(context);
        return mod_has_drawn;
    }

    const bool picture_is_complete = frame.dlaa_ran && frame.picture && frame.picture != target.texture;
    if (settings.generated_frames && picture_is_complete && !frame.captured_clean) copy_clean_picture(context);

    if (!watch_for_enlarging(target)) undo_smaa(context, target);
    return mod_has_drawn;
}

void scene_finder_begin_frame()
{
    if (transition_frames || (scaling_active && scaled_verified && !frame.geometry_depth))
    {
        log_line("Primal pause: world %d, scene %ux%u, %u color passes %ux%u -> %ux%u",
                 frame.geometry_depth != nullptr, frame.scene_size.width, frame.scene_size.height,
                 frame.color_passes, frame.first_color.width, frame.first_color.height,
                 frame.last_color.width, frame.last_color.height);
        if (transition_frames) --transition_frames;
    }
    // No later target change means the HUD may already be on this surface.
    // Never overwrite the backbuffer from Present.
    if (scaling_active)
    {
        if (upscaler_worked_last_frame && !frame.dlaa_ran)
        {
            scaled_verified = true;
            missed_scaled_frames = 0;
        }
        // A UI-only frame still uses Dunia's global resolution for the pause
        // background. Leaving it scaled clamps the last row and column.
        else if (scaled_verified && !frame.geometry_depth && !frame.scene_is_finished)
        {
            suspended_for_ui = true;
            native_verified = false;
            transition_frames = 3;
            log_line("Primal SubResolution: no world pass, restoring full-size menu targets");
        }
        else if (++missed_scaled_frames >= 16)
        {
            scaling_failed = true;
            log_line("Primal SubResolution: no complete scaled pass in 16 frames, reverting to native AA");
        }
    }
    if (frame.waiting_for_dlss)
    {
        static int times_logged = 0;
        if (times_logged++ < 3) log_line("DLSS: the game did not enlarge this frame");
    }
    has_clean_picture = frame.captured_clean;
    upscaler_end_frame();
    last_frame_used_smaa = frame.smaa_ran;
    last_frame_used_txaa = frame.txaa_ran;
    last_frame_msaa_samples = frame.msaa_samples;
    frame = FrameState();
}

void scene_finder_end_frame(ID3D11DeviceContext* context, Size new_window_size)
{
    if (window_size != new_window_size)
    {
        native_verified = false;
        scaled_verified = false;
        suspended_for_ui = false;
        scaling_failed = false;
        missed_scaled_frames = 0;
    }
    window_size = new_window_size;
    const bool request = settings.mode == Mode::Scaled && native_verified && !scaling_failed &&
                         !upscaler_has_failed() && !scene_finder_game_uses_msaa();
    const Size render_size = request ? quality_render_size(settings.quality, window_size) : Size{};
    if (request || scaling_active) scaling_active = low_resolution_set(render_size, window_size);
    camera_set_sizes(scaling_active ? render_size : window_size, window_size);

    // Sharper textures only help if DLSS or DLAA really works.
    const bool sharper = upscaler_worked_last_frame && scaling_active && settings.sharper_textures;
    if (sharper) texture_detail_set(context, settings.quality);
    else texture_detail_set(context, settings.method && upscaler_worked_last_frame ? FULL_RESOLUTION : NORMAL_DETAIL);
    ground_detail_set(context, sharper ? quality_scale(settings.quality) : 1.0f);
    upscaler_worked_last_frame = false;
}
