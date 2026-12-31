#include "hooks/audio.hpp"

#include <Windows.h>
#include <safetyhook/mid_hook.hpp>
#include <utility>

#include "game/addresses.hpp"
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

    bool install(BYTE *first, BYTE *second) {
        auto transition = safetyhook::MidHook::create(first, finishTransition);
        if (!transition)
            return false;
        auto reset = safetyhook::MidHook::create(second, finishReset);
        if (!reset)
            return false;
        transitionHook = std::move(*transition);
        resetHook = std::move(*reset);
        return true;
    }

    DWORD WINAPI waitAndInstall(LPVOID) {
        auto *first = game::wait(game::transition);
        auto *second = game::wait(game::reset);
        if (first && second) {
            Sleep(50);
            if (game::find(game::transition) == first && game::find(game::reset) == second) {
                if (install(first, second))
                    log::get()->info("Audio: enabled muffled sound fix");
                else
                    log::get()->warn("Audio: failed to hook obstruction updates");
                return 0;
            }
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
