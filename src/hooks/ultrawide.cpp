#include "hooks/ultrawide.hpp"

#include <Windows.h>
#include <cstring>
#include <safetyhook/mid_hook.hpp>
#include <utility>

#include "logger.hpp"

namespace {
    safetyhook::MidHook projection;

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

void hooks::install_ultrawide() {
    if (const auto thread = CreateThread(nullptr, 0, wait_for_projection, nullptr, 0, nullptr))
        CloseHandle(thread);
    else
        log::get()->warn("Ultrawide: could not start projection worker");
}
