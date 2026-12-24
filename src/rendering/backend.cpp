// Rendering backend adapted from FarCry4-DLSS (MIT).
// Copyright (c) 2026 the FarCry4-DLSS author
#include "backend.hpp"
#include "frame_generation.h"
#include "fur_motion.h"
#include "ground_detail.h"
#include "log.h"
#include "present_hook.h"
#include "settings.h"
#include "logger.hpp"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cwchar>

RenderingSettings settings;
static wchar_t folder[MAX_PATH];

const wchar_t* settings_folder() { return folder; }

void log_line(const char* format, ...) {
    char message[2048];
    va_list args;
    va_start(args, format);
    _vsnprintf_s(message, _TRUNCATE, format, args);
    va_end(args);
    log::get("Rendering")->info("{}", message);
}

bool fcp::rendering::start(const Options &options) {
    if (!options.method && !options.frame_method) return true;
    static LONG installed;
    if (InterlockedExchange(&installed, 1)) return false;

    const DWORD length = GetModuleFileNameW(nullptr, folder, MAX_PATH);
    if (!length || length >= MAX_PATH) return false;
    auto* slash = std::wcsrchr(folder, L'\\');
    if (!slash || slash - folder + 1 + std::size(L"streamline\\sl.interposer.dll") > MAX_PATH) return false;
    slash[1] = 0;

    settings.method = options.method;
    settings.frame_method = options.frame_method;
    settings.mode = options.method && options.quality >= 0 ? Mode::Scaled : Mode::Native;
    settings.quality = std::clamp(options.quality, 0, options.method == 3 ? 5 : 3);
    settings.generated_frames = options.frame_method ? 1 : 0;
    settings.sharpness = std::clamp(options.sharpness, 0, 10);
    if (options.model == 5 || options.model == 6 || options.model == 10) settings.model = options.model;
    settings.sharper_textures = options.sharper_textures;
    if (!present_hook_install()) return false;
    frame_generation_preload();
    if (settings.method) fur_motion_install();
    if (settings.mode == Mode::Scaled && settings.sharper_textures) ground_detail_install();
    const char* names[] = { "Off", "DLSS", "FSR", "XeSS" };
    log_line("Upscaling: %s, quality %d, Frame Generation: %s", names[settings.method],
             options.quality, names[settings.frame_method]);
    return true;
}
