#include "hooks/console_variables.hpp"

#include <Windows.h>
#include <cstring>

#include "logger.hpp"

namespace {
    struct Variable {
        DWORD objectRva, nameRva;
        const char *name;
        LONG desired;
    };

    // Only change the pause policy, not the focus state shared with input and DXGI.
    Variable focus {0x3276ae8, 0x2c2eed8, "debug_EnablePauseOnUnfocus", 0};
    // The shared post-effect check at +3D9077A reads this before testing
    // the gameplay and cinematic flags. No GamerProfile.xml edits needed.
    Variable depthOfField {0x3216860, 0x2ac6708, "gfx_disableDepthOfField", 1};

    DWORD WINAPI applyVariable(LPVOID parameter) {
        const auto &spec = *static_cast<const Variable *>(parameter);
        auto *base = reinterpret_cast<BYTE *>(GetModuleHandleW(nullptr));
        auto *variable = base + spec.objectRva;
        auto *value = reinterpret_cast<volatile LONG *>(variable + 0x28);
        const BYTE *identity[] = {base + 0x2a69860, base + spec.nameRva};

        // The constructor stores the vtable just before writing the default.
        // Wait for a stable identity so our change isn't immediately reset.
        for (int attempt = 0; attempt < 2000; ++attempt) {
            if (std::memcmp(variable, identity, sizeof(identity)) == 0) {
                Sleep(50);
                if (std::memcmp(variable, identity, sizeof(identity)) != 0 ||
                    std::memcmp(identity[1], spec.name, std::strlen(spec.name) + 1) != 0)
                    break;

                const LONG previous = InterlockedCompareExchange(value, spec.desired, 1 - spec.desired);
                if (previous == 0 || previous == 1)
                    log::get()->info("{}: {} -> {}", spec.name, previous, spec.desired);
                else
                    log::get()->warn("{}: unexpected value {}, leaving unchanged", spec.name, previous);
                return 0;
            }
            Sleep(5);
        }
        log::get()->warn("{}: variable not recognized, keeping original behaviour", spec.name);
        return 0;
    }

    void install(Variable &spec) {
        if (const HANDLE thread = CreateThread(nullptr, 0, applyVariable, &spec, 0, nullptr))
            CloseHandle(thread);
        else
            log::get()->warn("{}: could not start worker ({})", spec.name, GetLastError());
    }
} // namespace

void hooks::install_focus() {
    install(focus);
}

void hooks::disable_depth_of_field() {
    install(depthOfField);
}
