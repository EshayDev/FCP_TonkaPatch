#include "init.hpp"

#include <Windows.h>

#include "config/settings.hpp"
#include "game/addresses.hpp"
#include "rendering/lighting.hpp"
#include "early/intro.hpp"
#include "early/launch.hpp"
#include "early/system_detection.hpp"
#include "hooks/flip_model.hpp"
#include "hooks/audio.hpp"
#include "hooks/impulse_triggers.hpp"
#include "hooks/console_variables.hpp"
#include "hooks/hardware_cursor.hpp"
#include "hooks/anisotropic_filtering.hpp"
#include "hooks/ulc_rewards.hpp"
#include "hooks/window_management.hpp"
#include "hooks/ultrawide.hpp"
#include "logger.hpp"
#include "plugin_info.hpp"
#include "rendering/backend.hpp"

namespace {
    bool runtime_available(const std::filesystem::path &folder, int method, bool frames) {
        const auto has = [&](const wchar_t *name) {
            std::error_code error;
            return std::filesystem::is_regular_file(folder / name, error);
        };
        switch (method) {
        case 1:
            if (!frames) return has(L"nvngx_dlss.dll");
            for (auto name : {L"streamline\\sl.interposer.dll", L"streamline\\sl.common.dll",
                              L"streamline\\sl.dlss_g.dll", L"streamline\\sl.reflex.dll",
                              L"streamline\\sl.pcl.dll", L"streamline\\nvngx_dlssg.dll"})
                if (!has(name)) return false;
            return true;
        case 2: return has(L"amd_fidelityfx_dx12.dll");
        case 3: return frames ? has(L"libxess_fg.dll") && has(L"libxell.dll") : has(L"libxess.dll");
        default: return true;
        }
    }
}

void init::install() {
    wchar_t     path[MAX_PATH];
    const DWORD size = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (!size || size >= MAX_PATH)
        return;
    const std::filesystem::path exe(path);
    if (_wcsicmp(exe.filename().c_str(), L"FCPrimal.exe"))
        return;

    const auto folder   = exe.parent_path();
    const auto settings = config::read(folder / L"FCP_TonkaPatch.ini");
    if (settings.logging)
        log::init((folder / L"FCP_TonkaPatch.log").native());

    const auto logger = log::get();
    const auto *base = reinterpret_cast<const BYTE *>(GetModuleHandleW(nullptr));
    const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
    logger->info("{} v{} initialized", plugin::output_name, plugin::version::string);
    logger->info("FCPrimal.exe timestamp {:#x}, image size {:#x}, {} active logical processors",
                 nt->FileHeader.TimeDateStamp, nt->OptionalHeader.SizeOfImage,
                 GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
    logger->info("System Detection: {}, Intro Skip: {}, Job Threads: {} (0 = native)",
                 settings.systemDetection, settings.skipIntro, settings.jobThreads);

    const auto build = game::build();
    if (build == game::Build::unknown) {
        logger->warn("Unrecognized FCPrimal.exe build. Keeping original startup behaviour.");
        return;
    }
    logger->info("FCPrimal.exe build: {}", build == game::Build::plus ? "Ubisoft+" : "Steam / Ubisoft Connect");
    if (settings.systemDetection)
        early::install_system_detection();
    if (settings.jobThreads)
        early::install_launch(settings.jobThreads, settings.separateCores);
    if (settings.windowsShortcuts)
        hooks::install_window_management();
    if (settings.ultrawide)
        hooks::install_ultrawide();
    if (settings.matchViewmodelFov)
        hooks::install_viewmodel_fov();
    if (settings.skipIntro || settings.frameMethod)
        early::install_bink(settings.skipIntro, settings.frameMethod != 0);
    if (settings.skipWarning || settings.skipAutosave)
        early::install_warning_skip(settings.skipWarning, settings.skipAutosave);
    if (settings.hardwareCursor)
        hooks::install_hardware_cursor();
    if (settings.disableFocusPause)
        hooks::install_focus();
    if (settings.fixMuffledAudio)
        hooks::install_audio_fix();
    if (settings.impulseTriggers)
        hooks::install_impulse_triggers();
    if (settings.disableDepthOfField)
        hooks::disable_depth_of_field();
    if (settings.anisotropicFiltering)
        hooks::install_anisotropic_filtering();
    fcp::rendering::install_lighting(settings.ambientOcclusion, settings.softShadows, settings.diffuseGI, settings.rayTracing);
    bool usePresenter = false;
    if (settings.upscaler || settings.frameMethod) {
        fcp::rendering::Options options;
        options.quality = settings.quality;
        if (runtime_available(folder, settings.upscaler, false))
            options.method = settings.upscaler;
        else
            logger->warn("Upscaling: missing runtime, keeping native rendering");
        if (runtime_available(folder, settings.frameMethod, true))
            options.frame_method = settings.frameMethod;
        else
            logger->warn("Frame Generation: missing runtime, keeping standard presentation");
        if (!fcp::rendering::start(options))
            logger->warn("Rendering backend unavailable, keeping native rendering");
        else
            usePresenter = options.frame_method != 0;
    }
    if (usePresenter)
        logger->info("FlipModel: leaving presentation to Frame Generation");
    else if (settings.flipModel)
        hooks::install_flip_model(settings.allowTearing);
    if (settings.unlockUlcRewards)
        hooks::install_ulc_rewards();
}
