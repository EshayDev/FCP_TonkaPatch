#include "config/settings.hpp"

#include <charconv>
#include <cstring>

#include <mini/ini.h>

config::Settings config::read(const std::filesystem::path &path) {
    mINI::INIStructure ini;
    mINI::INIFile(path).read(ini);
    const auto enabled = [&](const char *section, bool fallback = false, const char *key = "Enabled") {
        const auto value = ini.get(section).get(key);
        if (value.empty())
            return fallback;
        return !_stricmp(value.c_str(), "true") || !_stricmp(value.c_str(), "yes") || value == "1";
    };

    Settings settings;
    settings.logging         = enabled("Logging", true);
    settings.skipIntro       = enabled("Intro Skip");
    settings.skipWarning     = settings.skipIntro && enabled("Intro Skip", false, "SkipEpilepsyWarning");
    settings.skipAutosave    = settings.skipIntro && enabled("Intro Skip", false, "SkipAutosaveWarning");
    settings.hardwareCursor  = enabled("Hardware Cursor");
    settings.disableFocusPause = enabled("Disable Pause on Focus Loss");
    settings.fixMuffledAudio = enabled("Audio", false, "FixMuffledAudio");
    settings.impulseTriggers = enabled("Impulse Triggers");
    settings.matchViewmodelFov = enabled("Viewmodel FOV");
    settings.disableDepthOfField = enabled("Disable Depth of Field");
    settings.anisotropicFiltering = enabled("Anisotropic Filtering");
    settings.ambientOcclusion = enabled("Ambient Occlusion");
    settings.diffuseGI = enabled("Global Illumination");
    settings.rayTracing = enabled("Ray Tracing");
    settings.softShadows = enabled("Soft Shadows");
    settings.systemDetection = enabled("System Detection");
    settings.separateCores   = enabled("Job Threads", false, "SeparateCores");
    settings.windowsShortcuts = enabled("Window Management", false, "WindowsShortcuts");
    settings.ultrawide = enabled("Ultrawide");
    settings.flipModel       = enabled("Flip Model");
    settings.allowTearing    = enabled("Flip Model", true, "AllowTearing");
    settings.unlockUlcRewards = enabled("ULC Rewards");
    const auto method = [](const std::string &name) {
        if (!_stricmp(name.c_str(), "DLSS")) return 1;
        if (!_stricmp(name.c_str(), "FSR")) return 2;
        if (!_stricmp(name.c_str(), "XeSS")) return 3;
        return 0;
    };
    const auto upscaling = ini.get("Upscaling");
    settings.upscaler = method(upscaling.get("Method"));
    const auto mode = upscaling.get("Mode");
    constexpr const char *qualities[] = {"Quality", "Balanced", "Performance", "Ultra Performance",
                                         "Ultra Quality", "Ultra Quality Plus"};
    for (int i = 0; i < (settings.upscaler == 3 ? 6 : 4); ++i)
        if (!_stricmp(mode.c_str(), qualities[i]))
            settings.quality = i;
    if (settings.quality < 0 && !mode.empty() && _stricmp(mode.c_str(), "Native"))
        settings.upscaler = 0;
    if (settings.flipModel)
        settings.frameMethod = method(ini.get("Frame Generation").get("Mode"));
    if (enabled("Job Threads")) {
        const auto value = ini.get("Job Threads").get("Workers");
        const auto end   = value.data() + value.size();
        unsigned workers = 0;
        const auto result = std::from_chars(value.data(), end, workers);
        if (result.ec == std::errc {} && result.ptr == end && workers >= 4 && workers <= 32)
            settings.jobThreads = workers;
    }
    return settings;
}
