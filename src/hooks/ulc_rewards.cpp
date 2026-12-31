#include "hooks/ulc_rewards.hpp"

#include <Windows.h>
#include <cstdint>
#include <safetyhook/mid_hook.hpp>
#include <utility>

#include "game/addresses.hpp"
#include "logger.hpp"

namespace {
    safetyhook::MidHook rewardHook;

    // OfflineServiceData.<account>.bin supplies a 25-bit reward mask for the
    // profile's reward table. Force every FCPRIREWARD slot so Ubisoft Connect
    // rewards stay owned offline even when the cache is missing or belongs to
    // another account.
    constexpr uint32_t rewardMask = 0x01ff0840;

    void grantRewards(safetyhook::Context &ctx) {
        *reinterpret_cast<uint32_t *>(ctx.rbp + 0x180) = rewardMask;
    }

    // The executable starts encrypted and decrypts its code before reaching
    // the game entry point, so wait until the reward loop is readable.
    DWORD WINAPI waitAndInstall(LPVOID) {
        if (auto *site = game::wait(game::rewards)) {
            Sleep(50);
            if (game::find(game::rewards) == site) {
                auto hook = safetyhook::MidHook::create(site, grantRewards);
                if (!hook) {
                    log::get()->warn("ULC Rewards: hook creation failed, keeping original reward cache");
                    return 0;
                }
                rewardHook = std::move(*hook);
                log::get()->info("ULC Rewards: enabled offline Ubisoft Connect rewards");
                return 0;
            }
        }
        log::get()->warn(
            "ULC Rewards: decrypted reward loop not found, keeping original reward cache");
        return 0;
    }
} // namespace

void hooks::install_ulc_rewards() {
    const HANDLE thread = CreateThread(nullptr, 0, waitAndInstall, nullptr, 0, nullptr);
    if (!thread) {
        log::get()->warn("ULC Rewards: worker thread unavailable, keeping original reward cache");
        return;
    }
    CloseHandle(thread);
}
