#include "hooks/ultrawide.hpp"

#include <Windows.h>
#include <cmath>
#include <cstring>
#include <safetyhook/mid_hook.hpp>
#include <utility>

#include "game/addresses.hpp"
#include "logger.hpp"

namespace {
    safetyhook::MidHook projection;
    safetyhook::MidHook nearFov;

    const BYTE *const *profileSlot;
    constexpr float radians = 0.01745329252f;

    // Preserve optical magnification, not a ratio of angles. At 110 degrees
    // simply multiplying a 75 -> 45 degree zoom by 110/75 zooms too far.
    float zoom_angle(float base, float aimed, float slider) {
        return 2.0f * std::atan(std::tan(slider * 0.5f) *
                                (std::tan(aimed * 0.5f) / std::tan(base * 0.5f)));
    }

    float camera_float(uintptr_t address) {
        return *reinterpret_cast<const float *>(address);
    }

    // Ironsight slots 1/4 and alternate zoom slots 2/5 map to paired
    // world/near tracks. Each uses its +14 blend weight, including release.
    bool weapon_zoom(uintptr_t pawnFov) {
        return camera_float(pawnFov + 0x34) == 0.0f &&
               ((camera_float(pawnFov + 0x94) > 0.0f && camera_float(pawnFov + 0xc4) > 0.0f) ||
                (camera_float(pawnFov + 0xf4) > 0.0f && camera_float(pawnFov + 0x124) > 0.0f));
    }

    // The slider stores degrees at +94 and degrees / 75 at +90. Only the
    // world angle (+234) is scaled; near (+238) goes straight to projection.
    void match_world_fov(safetyhook::Context &ctx) {
        if (static_cast<unsigned>(ctx.r8) != 1)
            return;
        const auto *profile = *profileSlot;
        if (!profile)
            return;
        const float degrees = *reinterpret_cast<const float *>(profile + 0x94);
        if (!(degrees > 0.0f && degrees < 180.0f))
            return;
        const float slider = degrees * radians;
        const float world = camera_float(ctx.rsi + 0x144);
        const float base = camera_float(ctx.rsi + 0x64);
        const float scale = *reinterpret_cast<const float *>(profile + 0x90);
        auto &nearAngle = ctx.xmm1.f32[0];
        const float nativeNear = nearAngle;
        nearAngle = slider;

        // R12 is the pawn passed to the FOV getter just before both blends.
        if (!ctx.r12) return;
        const auto pawnData = *reinterpret_cast<const uintptr_t *>(ctx.r12 + 0x78);
        if (!pawnData) return;
        const auto pawnFov = pawnData + 0x1e0;
        const bool zoom = weapon_zoom(pawnFov) && world > 0.0f && world < base &&
                          base < 180.0f * radians && scale > 0.0f && scale * base < 180.0f * radians;
        float applied = world * scale;
        if (zoom) {
            // Mode 0 just wrote both copies. Leave the blend history alone
            // and compensate for the later world-angle multiply.
            auto &current = *reinterpret_cast<float *>(ctx.rcx + 0x0c);
            auto &target = *reinterpret_cast<float *>(ctx.rcx + 0x10);
            if (current == world && target == world) {
                applied = zoom_angle(base, world, base * scale);
                current = target = applied / scale;
            }
            // The game selects the equipped weapon's hip angle before
            // blending. Preserve its own zoom, not the world's zoom.
            const float hip = *reinterpret_cast<const BYTE *>(pawnFov + 0x140)
                                  ? camera_float(pawnFov + 0x144) : camera_float(ctx.rsi + 0x68);
            if (!*reinterpret_cast<const BYTE *>(ctx.rsi + 0x100))
                nearAngle = zoom_angle(base, world, slider);
            else if (nativeNear > 0.0f && nativeNear < 180.0f * radians && hip > 0.0f && hip < 180.0f * radians)
                nearAngle = zoom_angle(hip, nativeNear, slider);
        }
        static thread_local float lastDegrees = 0.0f;
        static thread_local bool lastZoom = false;
        static thread_local float lastWorld = 0.0f;
        static thread_local int remaining = 90;
        if (remaining && (degrees != lastDegrees || zoom != lastZoom ||
                          (zoom && std::abs(world - lastWorld) >= 5.0f * radians))) {
            log::get()->info("Viewmodel FOV: slider {:.1f}, weapon zoom {}, world {:.1f} -> {:.1f} (scale {:.4f}), near {:.1f} -> {:.1f}",
                             degrees, zoom, world / radians, applied / radians, scale, nativeNear / radians, nearAngle / radians);
            lastDegrees = degrees;
            lastZoom = zoom;
            lastWorld = world;
            --remaining;
        }
    }

    DWORD WINAPI wait_for_viewmodel(LPVOID) {
        auto *site = game::wait(game::world);
        auto *slot = game::settings_slot(game::wait(game::profile));
        auto *getter = game::wait(game::pawn);
        if (site && slot && getter) {
            profileSlot = reinterpret_cast<const BYTE *const *>(slot);
            auto hook = safetyhook::MidHook::create(site, match_world_fov);
            if (hook) {
                nearFov = std::move(*hook);
                log::get()->info("Viewmodel FOV: following the live slider and preserving weapon aim magnification");
                return 0;
            }
        }
        log::get()->warn("Viewmodel FOV: camera hook unavailable (blend={}, profile={}, pawn={})",
                         site != nullptr, slot != nullptr, getter != nullptr);
        return 0;
    }

    // Rose's FarCryPrimalUltrawideRose correction. Only the >16:9 branch
    // multiplies tan(half FOV) by (16/9)/aspect before converting it back
    // to an angle. Keep the reference framing and let Dunia expand X.
    void preserve_vertical_fov(safetyhook::Context &ctx) {
        ctx.xmm9.f32[0] = 1.0f;
    }

    DWORD WINAPI wait_for_projection(LPVOID) {
        constexpr BYTE multiply[] = {0xf3, 0x41, 0x0f, 0x59, 0xc1};
        constexpr BYTE nops[] = {0x90, 0x90, 0x90, 0x90, 0x90};
        if (auto *site = game::wait(game::projection)) {
            if (!std::memcmp(site, nops, sizeof(nops))) {
                log::get()->info("Ultrawide: external FOV correction already applied");
                return 0;
            }
            if (!std::memcmp(site, multiply, sizeof(multiply))) {
                auto hook = safetyhook::MidHook::create(site, preserve_vertical_fov);
                if (hook) {
                    projection = std::move(*hook);
                    log::get()->info("Ultrawide: enabled FOV correction above 16:9");
                    return 0;
                }
            }
        }
        log::get()->warn("Ultrawide: projection hook unavailable, keeping original FOV");
        return 0;
    }
}

void hooks::install_viewmodel_fov() {
    if (const auto thread = CreateThread(nullptr, 0, wait_for_viewmodel, nullptr, 0, nullptr))
        CloseHandle(thread);
    else
        log::get()->warn("Viewmodel FOV: could not start camera worker");
}

void hooks::install_ultrawide() {
    if (const auto thread = CreateThread(nullptr, 0, wait_for_projection, nullptr, 0, nullptr))
        CloseHandle(thread);
    else
        log::get()->warn("Ultrawide: could not start projection worker");
}
