#include "hooks/console_variables.hpp"

#include <Windows.h>
#include <cstring>

#include "game/addresses.hpp"
#include "logger.hpp"

namespace {
    struct Variable {
        game::Site read;
        size_t length;
        const char *name;
        LONG desired;
    };

    // Only change the pause policy, not the focus state shared with input and DXGI.
    Variable focus {game::focus, 6, "debug_EnablePauseOnUnfocus", 0};
    // The shared post-effect check runs before the gameplay and cinematic flags.
    Variable depthOfField {game::dof, 7, "gfx_disableDepthOfField", 1};

    DWORD WINAPI applyVariable(LPVOID parameter) {
        const auto &spec = *static_cast<const Variable *>(parameter);
        auto *variable = game::variable(spec.read, spec.length);
        auto *load = game::wait(game::variable_table);
        auto *table = load ? game::relative(load + 7, sizeof(void *)) : nullptr;
        if (!variable || !table) {
            log::get()->warn("{}: writable variable={}, vtable={}", spec.name,
                             variable != nullptr, table != nullptr);
            return 0;
        }
        auto *value = reinterpret_cast<volatile LONG *>(variable + 0x28);
        const auto identified = [&] {
            const BYTE *identity[2];
            std::memcpy(identity, variable, sizeof identity);
            char name[64];
            const auto size = std::strlen(spec.name) + 1;
            return identity[0] == table && size <= sizeof name &&
                   ReadProcessMemory(GetCurrentProcess(), identity[1], name, size, nullptr) &&
                   !std::memcmp(name, spec.name, size);
        };

        // The constructor stores the vtable just before writing the default.
        // Wait for a stable identity so our change isn't immediately reset.
        for (int attempt = 0; attempt < 2000; ++attempt) {
            if (identified()) {
                Sleep(50);
                if (!identified())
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
