#include "hooks/audio.hpp"

#include <Windows.h>
#include <cstring>
#include <safetyhook/mid_hook.hpp>
#include <utility>

#include "logger.hpp"

namespace {
    safetyhook::MidHook transitionHook, resetHook;

    // Like FC4, Primal skips changes <= 0.1 even on the last step back to zero.
    // Raise only the comparison operand. The engine still writes the actual
    // zero from the stack and clears the emitter's three update flags.
    void finishReset(safetyhook::Context &ctx) {
        auto &delta = ctx.xmm0.f32[0];
        if (delta > 0.0f && delta <= 0.1f)
            delta = 1.0f;
    }

    void finishTransition(safetyhook::Context &ctx) {
        if (ctx.xmm2.f32[0] == 0.0f)
            finishReset(ctx);
    }

    bool install(unsigned char *base) {
        auto transition = safetyhook::MidHook::create(base + 0x3f37b01, finishTransition);
        if (!transition)
            return false;
        auto reset = safetyhook::MidHook::create(base + 0x3f37965, finishReset);
        if (!reset)
            return false;
        transitionHook = std::move(*transition);
        resetHook = std::move(*reset);
        return true;
    }

    bool ready(const unsigned char *base) {
        // COMISS xmm0, [0.1f] / JBE skipWrite / MOV eax, [rsp + target]
        constexpr unsigned char transition[] = {
            0x0f, 0x2f, 0x05, 0x3c, 0x71, 0xb3, 0xfe, 0x76, 0xcc, 0x8b, 0x44, 0x24, 0x50};
        constexpr unsigned char reset[] = {
            0x0f, 0x2f, 0x05, 0xd8, 0x72, 0xb3, 0xfe, 0x76, 0xdb, 0x8b, 0x44, 0x24, 0x48};
        unsigned char bytes[sizeof(transition)];
        static_assert(sizeof(reset) == sizeof(transition));
        return ReadProcessMemory(GetCurrentProcess(), base + 0x3f37b01, bytes, sizeof(bytes), nullptr) &&
               !std::memcmp(bytes, transition, sizeof(transition)) &&
               ReadProcessMemory(GetCurrentProcess(), base + 0x3f37965, bytes, sizeof(bytes), nullptr) &&
               !std::memcmp(bytes, reset, sizeof(reset));
    }

    // init::install checks the executable build, but its code can still be
    // encrypted when the ASI loads. Wait for both paths before installing.
    DWORD WINAPI waitAndInstall(LPVOID) {
        auto *base = reinterpret_cast<unsigned char *>(GetModuleHandleW(nullptr));
        for (int attempt = 0; attempt < 2000; ++attempt) {
            if (ready(base)) {
                Sleep(50);
                if (ready(base)) {
                    if (install(base))
                        log::get()->info("Audio: enabled muffled sound fix");
                    else
                        log::get()->warn("Audio: failed to hook obstruction updates");
                    return 0;
                }
            }
            Sleep(5);
        }
        log::get()->warn("Audio: obstruction update signatures not found");
        return 0;
    }
} // namespace

void hooks::install_audio_fix() {
    const HANDLE thread = CreateThread(nullptr, 0, waitAndInstall, nullptr, 0, nullptr);
    if (thread)
        CloseHandle(thread);
    else
        log::get()->warn("Audio: worker thread unavailable");
}
