#include "init.hpp"

#include <Windows.h>

#include "config/settings.hpp"
#include "early/intro.hpp"
#include "early/launch.hpp"
#include "early/system_detection.hpp"
#include "hooks/flip_model.hpp"
#include "hooks/focus.hpp"
#include "hooks/hardware_cursor.hpp"
#include "hooks/anisotropic_filtering.hpp"
#include "hooks/ulc_rewards.hpp"
#include "hooks/window_management.hpp"
#include "logger.hpp"
#include "plugin_info.hpp"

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

    // These early startup paths have only been inspected on this Primal build.
    if (nt->FileHeader.TimeDateStamp != 0x57D93BD3 || nt->OptionalHeader.SizeOfImage != 0xA333000) {
        logger->warn("Unrecognized FCPrimal.exe build. Keeping original startup behaviour.");
        return;
    }
    if (settings.systemDetection)
        early::install_system_detection();
    if (settings.jobThreads)
        early::install_launch(settings.jobThreads, settings.separateCores);
    if (settings.windowsShortcuts)
        hooks::install_window_management();
    if (settings.skipIntro)
        early::install_intro();
    if (settings.skipWarning || settings.skipAutosave)
        early::install_warning_skip(settings.skipWarning, settings.skipAutosave);
    if (settings.hardwareCursor)
        hooks::install_hardware_cursor();
    if (settings.disableFocusPause)
        hooks::install_focus();
    if (settings.anisotropicFiltering)
        hooks::install_anisotropic_filtering();
    if (settings.flipModel)
        hooks::install_flip_model(settings.allowTearing);
    if (settings.unlockUlcRewards)
        hooks::install_ulc_rewards();
}
