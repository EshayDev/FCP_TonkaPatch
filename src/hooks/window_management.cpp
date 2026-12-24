#include "hooks/window_management.hpp"

#include <Windows.h>
#include <atomic>
#include <cstring>
#include <safetyhook/mid_hook.hpp>
#include <utility>

#include "logger.hpp"

namespace {
    safetyhook::MidHook keyboardHook;

    // FCPrimal's keyboard wrapper computes 0x16 in R8D before calling
    // IDirectInputDevice8::SetCooperativeLevel. Leave the separate mouse
    // and controller wrappers and other modules' DirectInput devices alone.
    constexpr auto keyboardRva = 0x3ae3648;
    constexpr BYTE setup[] = {
        0x41, 0xb8, 0x0f, 0xa2, 0x4e, 0xc3,       // mov r8d, 0xc34ea20f
        0x48, 0x8b, 0x01,                         // mov rax, [rcx]
        0x45, 0x8d, 0x80, 0x07, 0x5e, 0xb1, 0x3c, // lea r8d, [r8+0x3cb15e07]
        0xff, 0x50, 0x68,                         // call [rax+68h]
        0x85, 0xc0,                               // test eax, eax
        0x0f, 0x99, 0xd0,                         // setns al
    };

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
        const auto site = reinterpret_cast<BYTE *>(GetModuleHandleW(nullptr)) + keyboardRva;
        // The executable unpacks this code during startup. Install before the
        // first keyboard acquisition, never against the packed bytes.
        for (int attempt = 0; attempt < 2000; ++attempt) {
            MEMORY_BASIC_INFORMATION region {};
            constexpr DWORD readableCode = PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                                           PAGE_EXECUTE_WRITECOPY;
            if (VirtualQuery(site, &region, sizeof(region)) && region.State == MEM_COMMIT &&
                !(region.Protect & PAGE_GUARD) && (region.Protect & readableCode) &&
                std::memcmp(site, setup, sizeof(setup)) == 0) {
                auto hook = safetyhook::MidHook::create(site + 0x10, allowShortcuts);
                if (!hook) {
                    log::get()->warn("Windows Shortcuts: keyboard hook creation failed");
                    return 0;
                }
                keyboardHook = std::move(*hook);
                log::get()->info("Windows Shortcuts: installed keyboard hook at FCPrimal.exe+3AE3658");
                return 0;
            }
            Sleep(5);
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
