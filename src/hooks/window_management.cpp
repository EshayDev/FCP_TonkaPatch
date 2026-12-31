#include "hooks/window_management.hpp"

#include <Windows.h>
#include <atomic>
#include <safetyhook/mid_hook.hpp>
#include <utility>

#include "game/addresses.hpp"
#include "logger.hpp"

namespace {
    safetyhook::MidHook keyboardHook;

    // FCPrimal's keyboard wrapper computes 0x16 in R8D before calling
    // IDirectInputDevice8::SetCooperativeLevel. Leave the separate mouse
    // and controller wrappers and other modules' DirectInput devices alone.
    void allowShortcuts(safetyhook::Context &ctx) {
        constexpr uintptr_t noWinKey = 0x10; // DISCL_NOWINKEY
        const auto flags = ctx.r8;
        ctx.r8 &= ~noWinKey;
        static std::atomic_flag logged;
        if (!logged.test_and_set())
            log::get()->info("Windows Shortcuts: keyboard cooperative flags {:#x} -> {:#x}",
                             flags, ctx.r8);
    }

    DWORD WINAPI waitForKeyboard(LPVOID) {
        const auto setup = game::build() == game::Build::plus ? game::keyboard_plus : game::keyboard;
        if (auto *site = game::wait(setup)) {
            auto hook = safetyhook::MidHook::create(site, allowShortcuts);
            if (!hook) {
                log::get()->warn("Windows Shortcuts: keyboard hook creation failed");
                return 0;
            }
            keyboardHook = std::move(*hook);
            log::get()->info("Windows Shortcuts: installed keyboard hook");
            return 0;
        }
        log::get()->warn("Windows Shortcuts: keyboard setup signature not found");
        return 0;
    }
} // namespace

void hooks::install_window_management() {
    const HANDLE thread = CreateThread(nullptr, 0, waitForKeyboard, nullptr, 0, nullptr);
    if (!thread) {
        log::get()->warn("Windows Shortcuts: failed to start worker ({})", GetLastError());
        return;
    }
    CloseHandle(thread);
}
