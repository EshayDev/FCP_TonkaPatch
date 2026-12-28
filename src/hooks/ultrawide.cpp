#include "hooks/ultrawide.hpp"

#include <Windows.h>
#include <cmath>
#include <cstring>
#include <safetyhook/mid_hook.hpp>
#include <utility>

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

    // 4BA0C65/95 set ironsight slots 1/4, 4B73D55/79 set 2/5 for
    // alternate zoom. 4A27D60 maps these to paired world/near tracks.
    // 45D40A0 blends each track with its +14 weight, including release.
    bool weapon_zoom(uintptr_t pawnFov) {
        return camera_float(pawnFov + 0x34) == 0.0f &&
               ((camera_float(pawnFov + 0x94) > 0.0f && camera_float(pawnFov + 0xc4) > 0.0f) ||
                (camera_float(pawnFov + 0xf4) > 0.0f && camera_float(pawnFov + 0x124) > 0.0f));
    }

    // The slider setter (3B9A740) stores degrees at +94 and degrees / 75 at +90.
    // 3CBD56E scales only the world angle (+234); near (+238) goes straight
    // to projection at 3DAA934. Use the slider once, not the zoomed world angle.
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

        // R12 is the pawn passed to 49B4AC0 just before both blends.
        if (!ctx.r12) return;
        const auto pawnData = *reinterpret_cast<const uintptr_t *>(ctx.r12 + 0x78);
        if (!pawnData) return;
        const auto pawnFov = pawnData + 0x1e0;
        const bool zoom = weapon_zoom(pawnFov) && world > 0.0f && world < base &&
                          base < 180.0f * radians && scale > 0.0f && scale * base < 180.0f * radians;
        float applied = world * scale;
        if (zoom) {
            // Mode 0 at 45E3172 just wrote both copies. Leave the blend
            // history alone and compensate for 3BA1F60's later multiply.
            auto &current = *reinterpret_cast<float *>(ctx.rcx + 0x0c);
            auto &target = *reinterpret_cast<float *>(ctx.rcx + 0x10);
            if (current == world && target == world) {
                applied = zoom_angle(base, world, base * scale);
                current = target = applied / scale;
            }
            // 45E30C9 selects the equipped weapon's hip angle before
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
        auto *module = reinterpret_cast<BYTE *>(GetModuleHandleW(nullptr));
        auto *site = module + 0x45e319a;
        // Profile pointer loaded by the FOV slider getter at 54F15D4.
        constexpr BYTE profileLoad[] = {0x48, 0x8b, 0x0d, 0x0d, 0x6e, 0xd1, 0xfd};
        constexpr BYTE worldCall[] = {0xf3, 0x41, 0x0f, 0x10, 0x0f, 0x45, 0x31, 0xc0, 0xe8, 0x59, 0xed, 0x5b, 0xff};
        constexpr BYTE pawnGetter[] = {0x48, 0x8b, 0x41, 0x78, 0x48, 0x05, 0xe0, 0x01, 0, 0, 0xc3};
        constexpr BYTE separate[] = {0x74, 0x12, 0xf3, 0x0f, 0x10, 0x8e, 0x48, 0x01, 0, 0, 0xeb, 0x0d};
        constexpr BYTE shared[] = {0xf3, 0x41, 0x0f, 0x10, 0x0f, 0xe8, 0x18, 0xed, 0x5b, 0xff};
        for (int attempt = 0; attempt < 2000; ++attempt) {
            BYTE bytes[0x14 + sizeof(shared)];
            BYTE load[sizeof(profileLoad)];
            BYTE world[sizeof(worldCall)];
            BYTE getter[sizeof(pawnGetter)];
            if (ReadProcessMemory(GetCurrentProcess(), site, bytes, sizeof(bytes), nullptr) &&
                !std::memcmp(bytes, separate, sizeof(separate)) &&
                !std::memcmp(bytes + 0x14, shared, sizeof(shared)) &&
                ReadProcessMemory(GetCurrentProcess(), site - 0x30, world, sizeof(world), nullptr) &&
                !std::memcmp(world, worldCall, sizeof(world)) &&
                ReadProcessMemory(GetCurrentProcess(), module + 0x49b4ac0, getter, sizeof(getter), nullptr) &&
                !std::memcmp(getter, pawnGetter, sizeof(getter)) &&
                ReadProcessMemory(GetCurrentProcess(), module + 0x54f15d4, load, sizeof(load), nullptr) &&
                !std::memcmp(load, profileLoad, sizeof(load))) {
                profileSlot = reinterpret_cast<const BYTE *const *>(module + 0x32083e8);
                auto hook = safetyhook::MidHook::create(site + 0x19, match_world_fov);
                if (hook) {
                    nearFov = std::move(*hook);
                    log::get()->info("Viewmodel FOV: following the live slider and preserving weapon aim magnification");
                    return 0;
                }
                break;
            }
            Sleep(5);
        }
        log::get()->warn("Viewmodel FOV: camera hook unavailable, keeping original FOV");
        return 0;
    }

    // Rose's FarCryPrimalUltrawideRose correction. Only the >16:9 branch
    // multiplies tan(half FOV) by (16/9)/aspect before converting it back
    // to an angle. Keep the reference framing and let Dunia expand X.
    void preserve_vertical_fov(safetyhook::Context &ctx) {
        ctx.xmm9.f32[0] = 1.0f;
    }

    DWORD WINAPI wait_for_projection(LPVOID) {
        // init::install checks the executable identity. Wait for this code
        // to become readable and validate both calls around the multiply.
        auto *site = reinterpret_cast<BYTE *>(GetModuleHandleW(nullptr)) + 0x3beb4d0;
        constexpr BYTE expected[] = {
            0xe8, 0x37, 0xc2, 0xb1, 0x02,
            0xf3, 0x41, 0x0f, 0x59, 0xc1, // mulss xmm0, xmm9
            0xe8, 0x0f, 0xc2, 0xb1, 0x02,
        };
        constexpr BYTE nops[] = {0x90, 0x90, 0x90, 0x90, 0x90};
        for (int attempt = 0; attempt < 2000; ++attempt) {
            BYTE bytes[sizeof(expected)];
            if (ReadProcessMemory(GetCurrentProcess(), site, bytes, sizeof(bytes), nullptr) &&
                !std::memcmp(bytes, expected, 5) && !std::memcmp(bytes + 10, expected + 10, 5)) {
                if (!std::memcmp(bytes + 5, nops, sizeof(nops))) {
                    log::get()->info("Ultrawide: external FOV correction already applied");
                    return 0;
                }
                if (std::memcmp(bytes, expected, sizeof(bytes)))
                    break;
                auto hook = safetyhook::MidHook::create(site + 5, preserve_vertical_fov);
                if (hook) {
                    projection = std::move(*hook);
                    log::get()->info("Ultrawide: enabled FOV correction above 16:9");
                    return 0;
                }
                break;
            }
            Sleep(5);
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
