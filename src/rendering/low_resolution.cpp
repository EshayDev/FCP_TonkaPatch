#include "low_resolution.h"
#include "log.h"

#include <cstddef>
#include <cstring>

// Primal's video settings. The resolution log at RVA 3B9B2BE prints +2C/+30.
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
    const auto game = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
    if (!game) return nullptr;
    const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(game);
    const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(game + dos->e_lfanew);
    if (nt->OptionalHeader.SizeOfImage < 0x3d09b55) return nullptr;

    // Both RIP-relative loads must still resolve to the same global. ReadProcessMemory
    // allows an unrecognised build with inaccessible sections to fall back cleanly.
    const auto matches = [game](DWORD rva, const auto& bytes)
    {
        BYTE actual[sizeof bytes];
        return ReadProcessMemory(GetCurrentProcess(), game + rva, actual, sizeof actual, nullptr) &&
               std::memcmp(actual, bytes, sizeof actual) == 0;
    };
    constexpr BYTE first[] = {0x48,0x8b,0x15,0x6a,0xee,0x4f,0xff};
    constexpr BYTE select[] = {0x83,0xba,0xac,0,0,0,0, 0x44,0x8b,0x82,0xb0,0,0,0, 0x44,0x8b,0x8a,0xb4,0,0,0};
    constexpr BYTE second[] = {0x48,0x8b,0x0d,0xb3,0xe8,0x4f,0xff,0x75,0x2a,
                               0x83,0xb9,0xac,0,0,0,0, 0x8b,0x81,0xb0,0,0,0, 0x44,0x8b,0x91,0xb4,0,0,0};
    constexpr BYTE resolution[] = {0x44,0x8b,0x5b,0x30,0x44,0x8b,0x4b,0x2c};
    if (!matches(0x3d09577, first) || !matches(0x3d09590, select) || !matches(0x3d09b2e, second) ||
        !matches(0x3b9b2be, resolution)) return nullptr;
    return reinterpret_cast<GameVideoSettings**>(game + 0x32083e8);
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
