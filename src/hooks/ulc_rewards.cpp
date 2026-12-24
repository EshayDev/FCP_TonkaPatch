#include "hooks/ulc_rewards.hpp"

#include <Windows.h>
#include <cstdint>
#include <cstring>
#include <safetyhook/mid_hook.hpp>
#include <utility>

#include "logger.hpp"

namespace {
    safetyhook::MidHook rewardHook;

    constexpr uintptr_t hookRva = 0x4faa65a;

    // OfflineServiceData.<account>.bin supplies a 25-bit reward mask for the
    // profile's reward table. Force every FCPRIREWARD slot so Ubisoft Connect
    // rewards stay owned offline even when the cache is missing or belongs to
    // another account.
    constexpr uint32_t rewardMask = 0x01ff0840;

    constexpr unsigned char expected[] = {
        0x85, 0xb5, 0x80, 0x01, 0x00, 0x00,       // test dword ptr [rbp+180h], esi
        0x49, 0x8b, 0x85, 0x90, 0x00, 0x00, 0x00, // mov rax, [r13+90h]
        0x0f, 0x97, 0xd1,                         // seta cl
        0x88, 0x4c, 0x10, 0x10,                   // mov [rax+rdx+10h], cl
    };

    void grantRewards(safetyhook::Context &ctx) {
        *reinterpret_cast<uint32_t *>(ctx.rbp + 0x180) = rewardMask;
    }

    // The executable starts encrypted and decrypts its code before reaching
    // the game entry point, so wait until the reward loop is readable.
    DWORD WINAPI waitAndInstall(LPVOID) {
        auto *base = reinterpret_cast<unsigned char *>(GetModuleHandleW(nullptr));
        for (int attempt = 0; attempt < 2000; ++attempt) {
            if (!std::memcmp(base + hookRva, expected, sizeof(expected))) {
                Sleep(50);
                if (!std::memcmp(base + hookRva, expected, sizeof(expected))) {
                    auto hook = safetyhook::MidHook::create(base + hookRva, grantRewards);
                    if (!hook) {
                        log::get()->warn(
                            "ULC Rewards: hook creation failed, keeping original reward cache");
                        return 0;
                    }
                    rewardHook = std::move(*hook);
                    log::get()->info("ULC Rewards: enabled offline Ubisoft Connect rewards");
                    return 0;
                }
            }
            Sleep(5);
        }
        log::get()->warn(
            "ULC Rewards: decrypted reward loop not found, keeping original reward cache");
        return 0;
    }
} // namespace

void hooks::install_ulc_rewards() {
    auto *base = reinterpret_cast<unsigned char *>(GetModuleHandleW(nullptr));
    if (!base)
        return;
    const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != 0x57d93bd3 || nt->OptionalHeader.SizeOfImage != 0xa333000) {
        log::get()->warn("ULC Rewards: unsupported build, keeping original reward cache");
        return;
    }
    const HANDLE thread = CreateThread(nullptr, 0, waitAndInstall, nullptr, 0, nullptr);
    if (!thread) {
        log::get()->warn("ULC Rewards: worker thread unavailable, keeping original reward cache");
        return;
    }
    CloseHandle(thread);
}
