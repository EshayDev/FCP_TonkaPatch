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
        bool fixMuffledAudio = false;
        bool impulseTriggers = false;
        bool matchViewmodelFov = false;
        bool disableDepthOfField = false;
        bool anisotropicFiltering = false;
        bool ambientOcclusion = false;
        bool diffuseGI = false;
        bool rayTracing = false;
        bool softShadows = false;
        bool systemDetection = false;
        unsigned jobThreads = 0;
        bool separateCores = false;
        bool windowsShortcuts = false;
        bool ultrawide = false;
        bool flipModel = false;
        bool allowTearing = false;
        int upscaler = 0;
        int quality = -1;
        int frameMethod = 0;
        bool unlockUlcRewards = false;
    };

    Settings read(const std::filesystem::path &path);
} // namespace config
