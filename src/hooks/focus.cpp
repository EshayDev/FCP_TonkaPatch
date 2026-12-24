#include "hooks/focus.hpp"

#include <Windows.h>
#include <cstring>

#include "logger.hpp"

namespace {
    // The game's integer console variable is constructed after ASI loading.
    // Only change its value, not the focus state shared with input and DXGI.
    DWORD WINAPI disableFocusPause(LPVOID) {
        auto *base = reinterpret_cast<BYTE *>(GetModuleHandleW(nullptr));
        auto *variable = base + 0x3276ae8;
        auto *value = reinterpret_cast<volatile LONG *>(variable + 0x28);
        const BYTE *identity[] = {base + 0x2a69860, base + 0x2c2eed8};
        constexpr char name[] = "debug_EnablePauseOnUnfocus";

        // The constructor stores the vtable just before writing the default.
        // Wait for a stable identity so our change isn't immediately reset.
        for (int attempt = 0; attempt < 2000; ++attempt) {
            if (std::memcmp(variable, identity, sizeof(identity)) == 0) {
                Sleep(50);
                if (std::memcmp(variable, identity, sizeof(identity)) != 0 ||
                    std::memcmp(identity[1], name, sizeof(name)) != 0)
                    break;

                const LONG previous = InterlockedCompareExchange(value, 0, 1);
                if (previous == 0 || previous == 1)
                    log::get()->info("Focus: debug_EnablePauseOnUnfocus {} -> 0", previous);
                else
                    log::get()->warn("Focus: unexpected pause value {}, leaving unchanged", previous);
                return 0;
            }
            Sleep(5);
        }
        log::get()->warn("Focus: pause variable not recognized, keeping original behaviour");
        return 0;
    }
} // namespace

void hooks::install_focus() {
    // init::install has already checked the executable timestamp and image size.
    const HANDLE thread = CreateThread(nullptr, 0, disableFocusPause, nullptr, 0, nullptr);
    if (!thread) {
        const DWORD error = GetLastError();
        log::get()->warn("Focus: could not start pause worker (error {})", error);
        return;
    }
    CloseHandle(thread);
}
