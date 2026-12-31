#pragma once

#include <string_view>

#include <Windows.h>

namespace game {
    enum class Build { unknown, standard, plus };
    Build build();

    struct Site {
        std::string_view bytes;
        size_t           offset = 0;
    };

    BYTE  *find(Site site);
    BYTE  *wait(Site site);
    BYTE  *relative(const BYTE *end, size_t size = 1);
    BYTE  *settings_slot(const BYTE *load);
    void **import_slot(const char *name);
    BYTE  *warning_page();
    BYTE  *detector_call();
    BYTE  *variable(Site site, size_t instructionSize);

    inline constexpr Site detector_loader {
        "48 8D 0D ? ? ? ? 49 89 7B F0 FF 15 ? ? ? ? 48 8D 15 ? ? ? ? 48 89 C1 48 89 05 ? ? ? ? "
        "FF 15 ? ? ? ? FF D0 48 8B 0D ? ? ? ? 48 8D 15 ? ? ? ? 48 89 05 ? ? ? ? FF 15 ? ? ? ? FF D0"};
    inline constexpr Site worker {
        "48 85 C9 74 12 48 63 93 00 01 00 00 FF 15 ? ? ? ? 48 85 C0 74 ? B0 01", 18};
    inline constexpr Site keyboard {
        "41 B8 0F A2 4E C3 48 8B 01 45 8D 80 07 5E B1 3C FF 50 68 85 C0 0F 99 D0", 16};
    inline constexpr Site keyboard_plus {
        "48 8B 49 40 41 B8 16 00 00 00 48 8B 01 FF 50 68 85 C0 0F 99 D0", 13};

    inline constexpr Site warning_root {
        "F3 0F 11 83 9C 00 00 00 48 83 C4 20 5B C3 CC CC CC CC CC 66 66 66 2E 0F 1F 84 00 00 00 00 00 E9 ? ? ? ?",
        31};
    inline constexpr Site warning_root_plus {"E9 ? ? ? ? 41 58 48 8B 04 C6 5E 48 87 04 24 C3"};
    inline constexpr Site warning_end {"C7 87 A0 00 00 00 00 00 00 00 48 83 C4 70 5F C3"};
    inline constexpr Site autosave_done {"C6 41 58 01 C7 81 A0 00 00 00 04 00 00 00 C3"};
    inline constexpr Site autosave_show {
        "E8 ? ? ? ? C7 83 A0 00 00 00 01 00 00 00 48 83 C4 20 5B C3"};
    inline constexpr Site language {
        "40 81 FA FF FF 00 00 74 10 48 89 D9 E8 ? ? ? ? 48 89 D9 E8 ? ? ? ? 48 83 C4 20 5B F3 C3",
        20};

    inline constexpr Site visibility {"44 0F B6 C2 48 8D 54 24 20 E8 ? ? ? ? E8 ? ? ? ? 48 89 C1"};
    inline constexpr Site clip {
        "48 89 43 10 44 0F B6 43 18 48 8B 4B 10 48 8D 54 24 20 E8 ? ? ? ? 48 8B 4B 08 BA", 9};
    inline constexpr Site animation {
        "39 51 1C 74 ? 89 51 1C 85 D2 74 ? FF CA 74 ? FF CA 75 ? 4C 8B 05", 5};
    inline constexpr Site detach {
        "48 83 79 08 00 48 8D 05 ? ? ? ? 48 89 CB 48 89 01 0F 84 ? ? ? ?"};
    inline constexpr Site attach {"48 8D 15 ? ? ? ? 48 89 D9 FF 15 ? ? ? ? 8D 56 01 48 89 D9"};

    inline constexpr Site transition {
        "0F 2F 05 ? ? ? ? 76 ? 8B 44 24 50 80 64 8A 08 F8 89 44 8A 04"};
    inline constexpr Site reset {
        "0F 2F 05 ? ? ? ? 76 DB 8B 44 24 48 80 64 8A 08 F8 48 8B 7C 24 40"};
    inline constexpr Site rewards {"85 B5 80 01 00 00 49 8B 85 90 00 00 00 0F 97 D1 88 4C 10 10"};

    inline constexpr Site pair {
        "E8 ? ? ? ? 0F 28 B4 24 80 00 00 00 44 0F 28 4C 24 50 48 81 C4 98 00 00 00"};
    inline constexpr Site stop {
        "0F 57 DB 0F 28 D3 44 8B 5C 24 30 8B 44 24 34 48 8D 54 24 38 48 89 F9 44 89 5C 24 38 89 44 24 3C E8 ? ? ? ? 48 8B 5C 24 40 48 83 C4 20 5F C3",
        32};
    inline constexpr Site grip {"44 0F B7 C8 E8 ? ? ? ? 48 83 C4 28 C3"};
    inline constexpr Site clear {"48 89 5C 24 08 48 89 74 24 18 57 48 83 EC 20 0F B7 DA 31 F6"};

    inline constexpr Site profile {"48 8B 0D ? ? ? ? 0F 29 74 24 30 F3 0F 10 35 ? ? ? ?"};
    inline constexpr Site pawn {"48 8B 41 78 48 05 E0 01 00 00 C3"};
    // Anchor on the shared blend call, not the padding between the two FOV paths.
    inline constexpr Site world {
        "F3 41 0F 10 0F E8 ? ? ? ? 41 80 BC 24 90 00 00 00 00 4C 8B BC 24 58 02 00 00", 5};
    inline constexpr Site projection {
        "E8 ? ? ? ? ? ? ? ? ? E8 ? ? ? ? F3 0F 59 3D ? ? ? ? 0F 57 C9 0F 2F F9 77 03", 5};

    inline constexpr Site viewport {
        "48 8B 15 ? ? ? ? 48 89 B4 24 20 0E 00 00 4C 89 B4 24 30 0E 00 00 75 36 83 BA AC 00 00 00 00 44 8B 82 B0 00 00 00 44 8B 8A B4 00 00 00"};
    inline constexpr Site secondary {
        "48 8B 0D ? ? ? ? 75 2A 83 B9 AC 00 00 00 00 8B 81 B0 00 00 00 44 8B 91 B4 00 00 00"};
    inline constexpr Site resolution {"44 8B 5B 30 44 8B 4B 2C 48 8B 0D ? ? ? ? 4C 8D 05 ? ? ? ?"};

    inline constexpr Site focus {
        "48 8B 01 FF 50 40 84 C0 75 ? 48 8B 05 ? ? ? ? 40 38 68 15 75 ? 39 2D ? ? ? ? BF", 23};
    inline constexpr Site dof {
        "44 39 25 ? ? ? ? 75 04 B2 01 EB 02 30 D2 44 38 67 02 75 ? 44 38 67 03"};
    inline constexpr Site variable_table {
        "4C 8D 1D ? ? ? ? 48 8D 15 ? ? ? ? 48 8D 4C 24 28 41 89 D8 4C 89 1E 89 5E 28"};
} // namespace game
