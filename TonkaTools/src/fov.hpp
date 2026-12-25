#pragma once

#include <cstdint>
#include <string_view>

namespace tonka {
    // Wenja's Viewmodel FOV also lists archetypes without a weapon component.
    // Only this exact data edit may skip a missing component or field.
    inline bool viewmodelFov(std::string_view target, std::string_view path, std::uint32_t field) {
        return target.ends_with(".ark.fcb") && field == 0xdcd2897c &&
               (path == "A115F62D/5B7C0249/FC33DE57" || path == "a115f62d/5b7c0249/fc33de57");
    }
} // namespace tonka
