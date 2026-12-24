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
    settings.anisotropicFiltering = enabled("Anisotropic Filtering");
    settings.systemDetection = enabled("System Detection");
    settings.separateCores   = enabled("Job Threads", false, "SeparateCores");
    settings.windowsShortcuts = enabled("Window Management", false, "WindowsShortcuts");
    settings.flipModel       = enabled("Flip Model");
    settings.allowTearing    = enabled("Flip Model", true, "AllowTearing");
    settings.unlockUlcRewards = enabled("ULC Rewards");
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
