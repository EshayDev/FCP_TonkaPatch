#include "low_resolution.h"
#include "log.h"
#include "game/addresses.hpp"

#include <cstddef>
#include <cstring>

// Primal's resolution log reads width and height at +2C/+30.
// Both viewport paths below preserve the original dimensions at +1804/+1808
// and substitute +B0/+B4 when +AC is enabled.
struct GameVideoSettings
{
    BYTE prefix[0x2c];
    UINT width, height;
    BYTE other[0x78];
    UINT enabled, sub_width, sub_height;
};
static_assert(offsetof(GameVideoSettings, enabled) == 0xac);

static GameVideoSettings** locate_settings()
{
    auto *first = game::find(game::viewport);
    auto *second = game::find(game::secondary);
    if (!first || !second || !game::find(game::resolution)) return nullptr;
    auto *slot = game::settings_slot(first);
    if (!slot || slot != game::settings_slot(second)) return nullptr;
    return reinterpret_cast<GameVideoSettings**>(slot);
}

static GameVideoSettings** settings_slot()
{
    static auto slot = locate_settings();
    static bool logged;
    if (!logged) log_line("Primal SubResolution: %s", slot ? "both viewport paths matched" : "unknown build, using native AA");
    logged = true;
    return slot;
}

bool low_resolution_is_possible() { return settings_slot() != nullptr; }

bool low_resolution_set(Size render_size, Size window_size)
{
    static GameVideoSettings* owner;
    static Size original, applied;
    auto slot = settings_slot();
    GameVideoSettings* current = nullptr;
    if (!slot || !ReadProcessMemory(GetCurrentProcess(), slot, &current, sizeof current, nullptr) || !current) return false;
    MEMORY_BASIC_INFORMATION region{};
    if (!VirtualQuery(current, &region, sizeof region) || region.State != MEM_COMMIT || region.Protect != PAGE_READWRITE ||
        reinterpret_cast<UINT_PTR>(current) - reinterpret_cast<UINT_PTR>(region.BaseAddress) + sizeof(*current) > region.RegionSize)
        return false;
    auto& game = *current;
    if (owner != current || !game.enabled || game.sub_width != applied.width || game.sub_height != applied.height)
        owner = nullptr;
    if (render_size.is_empty() || game.width != window_size.width || game.height != window_size.height)
    {
        if (owner)
        {
            game.enabled = 0;
            game.sub_width = original.width;
            game.sub_height = original.height;
            owner = nullptr;
            log_line("Primal SubResolution: restored native rendering");
        }
        return false;
    }
    if (owner && applied == render_size) return true;
    if (!owner && game.enabled) return false;
    if (!owner) original = { game.sub_width, game.sub_height };
    owner = current;
    applied = render_size;
    game.sub_width = render_size.width;
    game.sub_height = render_size.height;
    game.enabled = 1;
    log_line("Primal SubResolution: requested %ux%u -> %ux%u", render_size.width, render_size.height,
             window_size.width, window_size.height);
    return true;
}
