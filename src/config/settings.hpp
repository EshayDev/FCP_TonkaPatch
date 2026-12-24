#pragma once

#include <filesystem>

namespace config {
    struct Settings {
        bool logging = true;
        bool skipIntro = false;
        bool skipWarning = false;
        bool skipAutosave = false;
        bool hardwareCursor = false;
        bool disableFocusPause = false;
        bool anisotropicFiltering = false;
        bool systemDetection = false;
        unsigned jobThreads = 0;
        bool separateCores = false;
        bool windowsShortcuts = false;
        bool flipModel = false;
        bool allowTearing = false;
        bool unlockUlcRewards = false;
    };

    Settings read(const std::filesystem::path &path);
} // namespace config
