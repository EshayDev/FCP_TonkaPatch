#include "early/intro.hpp"

#include <atomic>
#include <cstring>
#include <utility>

#include <Windows.h>

#include <safetyhook/inline_hook.hpp>
#include <safetyhook/mid_hook.hpp>

#include "logger.hpp"

namespace {
    safetyhook::InlineHook warningPage;
    safetyhook::MidHook autosavePage, languageDone;
    using OnAutosaveComplete = void (*)(uintptr_t);
    OnAutosaveComplete autosaveComplete;
    bool skipWarning, skipAutosave;

    // MainMenuRootLoaded normally opens the epilepsy page. Its completion
    // starts the logo and sets state 0. Enter that state without either page
    // or movie, leaving the game's normal readiness checks in charge.
    void skip_warning_page(BYTE *screens) {
        *reinterpret_cast<DWORD *>(screens + 0xA0) = 0;
        log::get()->info("SkipIntro: bypassed epilepsy page and logo");
    }

    void skip_autosave_page(safetyhook::Context &ctx, uintptr_t resume) {
        const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        // AutoSaveWarningComplete sets the completion flag and state 4.
        autosaveComplete(ctx.rcx);
        ctx.rip = base + resume;
        log::get()->info("SkipIntro: bypassed autosave notice");
    }

    void complete_autosave(safetyhook::Context &ctx) {
        // Skip both the page call and the caller's write of state 1.
        skip_autosave_page(ctx, 0x4E44C84);
    }

    void after_language(safetyhook::Context &ctx) {
        // First launch still needs the language choice to be committed.
        skip_autosave_page(ctx, 0x4E43EE9);
    }

    template<size_t N>
    bool matches(const BYTE *site, const BYTE (&bytes)[N]) {
        MEMORY_BASIC_INFORMATION region {};
        return VirtualQuery(site, &region, sizeof(region)) && region.State == MEM_COMMIT &&
               !(region.Protect & PAGE_GUARD) &&
               (region.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) &&
               !std::memcmp(site, bytes, N);
    }

    DWORD WINAPI wait_for_warning(LPVOID) {
        auto *base = reinterpret_cast<BYTE *>(GetModuleHandleW(nullptr));
        constexpr BYTE root[] {0xe9,0xab,0xee,0xff,0xff};
        constexpr BYTE page[] {0x49,0x89,0xe3,0x55,0x41,0x54,0x49,0x8d,0x6b,0xa1,0x48,0x81,0xec,0xb8,0,0,0};
        constexpr BYTE end[] {0xc7,0x87,0xa0,0,0,0,0,0,0,0,0x48,0x83,0xc4,0x70,0x5f,0xc3};
        constexpr BYTE done[] {0xc6,0x41,0x58,1,0xc7,0x81,0xa0,0,0,0,4,0,0,0,0xc3};
        constexpr BYTE show[] {0xe8,0xe6,0xeb,0xff,0xff,0xc7,0x83,0xa0,0,0,0,1,0,0,0,0x48,0x83,0xc4,0x20,0x5b,0xc3};
        constexpr BYTE language[] {0xe8,0x77,0xf9,0xff,0xff,0x48,0x83,0xc4,0x20,0x5b};
        bool warning = skipWarning, autosave = skipAutosave;
        for (int i = 0; i < 2000 && (warning || autosave); ++i) {
            if (warning && matches(base + 0x4E44CD0, root) && matches(base + 0x4E43B80, page) &&
                matches(base + 0x4DE333E, end)) {
                auto hook = safetyhook::InlineHook::create(base + 0x4E43B80,
                    reinterpret_cast<void *>(&skip_warning_page));
                if (hook)
                    warningPage = std::move(*hook);
                warning = false;
            }
            if (autosave && matches(base + 0x4DE3290, done) && matches(base + 0x4E44C75, show) &&
                matches(base + 0x4E43EE4, language)) {
                autosaveComplete = reinterpret_cast<OnAutosaveComplete>(base + 0x4DE3290);
                auto main = safetyhook::MidHook::create(base + 0x4E44C75, complete_autosave);
                auto firstRun = safetyhook::MidHook::create(base + 0x4E43EE4, after_language);
                if (main && firstRun) {
                    autosavePage = std::move(*main);
                    languageDone = std::move(*firstRun);
                }
                autosave = false;
            }
            if (warning || autosave)
                Sleep(5);
        }
        log::get()->info("SkipIntro: page hooks installed: epilepsy={}, autosave={}",
                         warningPage.enabled(), autosavePage.enabled());
        return 0;
    }

    // Bink 2 can receive a custom I/O handle instead of a filename. Identify
    // common.dat's UbisoftLogo.bik from its decoded header, not playback order.
    struct Movie {
        DWORD width, height, frames, frame, lastFrame, rate, divisor;
        DWORD readError, openFlags, type, size, reserved[3], tracks;
    };

    using Seek = void (*)(void *, DWORD, DWORD);
    Seek                   seek;
    std::atomic_flag       skipped;
    safetyhook::InlineHook decode;
    bool skipLogo, trackPlayback;
    std::atomic<ULONGLONG> movieUntil {};

    // Primal keeps rendering the world under some full-screen movies. Use
    // decoder activity, not open handles (which can be preloaded or cached).
    // Bridge the gaps between video frames and expire even on an aborted movie.
    void note_movie(const Movie &movie) {
        if (movie.width < 1280 || movie.height < 720 || movie.frames < 2)
            return;
        const auto now = GetTickCount64();
        const auto previous = movieUntil.exchange(now + 200, std::memory_order_relaxed);
        if (previous <= now)
            log::get()->info("Bink: decoding {}x{}, frame {}/{}", movie.width, movie.height,
                             movie.frame, movie.frames);
    }

    int do_frame(void *handle) {
        if (handle && (trackPlayback || (skipLogo && !skipped.test()))) {
            Movie movie;
            std::memcpy(&movie, handle, sizeof(movie));
            if (trackPlayback)
                note_movie(movie);
            if (skipLogo && movie.frame == 1 && movie.size == 73161988 && movie.frames == 750 &&
                movie.width == 1920 && movie.height == 1080 && movie.rate == 30000 &&
                movie.divisor == 1001 && movie.tracks == 6 && !skipped.test_and_set()) {
                // Frame buffers are registered by now. Seek before the first
                // decode and let the game handle the last frame and cleanup.
                seek(handle, movie.frames, 0);
                std::memcpy(&movie, handle, sizeof(movie));
                log::get()->info("SkipIntro: UbisoftLogo.bik at frame {}/{} after seek",
                                 movie.frame, movie.frames);
            }
        }
        return decode.unsafe_call<int>(handle);
    }
} // namespace

void early::install_warning_skip(bool epilepsy, bool autosave) {
    skipWarning = epilepsy;
    skipAutosave = autosave;
    if (const auto thread = CreateThread(nullptr, 0, wait_for_warning, nullptr, 0, nullptr))
        CloseHandle(thread);
    else
        log::get()->warn("SkipIntro: could not start page hook worker");
}

bool early::bink_playing() {
    return GetTickCount64() < movieUntil.load(std::memory_order_relaxed);
}

void early::install_bink(bool skip, bool track) {
    skipLogo = skip;
    trackPlayback = track;
    const auto bink = GetModuleHandleW(L"bink2w64.dll");
    if (!bink) {
        log::get()->warn("SkipIntro: Bink not loaded");
        return;
    }
    const auto *base = reinterpret_cast<const BYTE *>(bink);
    const auto *nt   = reinterpret_cast<const IMAGE_NT_HEADERS *>(
        base + reinterpret_cast<const IMAGE_DOS_HEADER *>(base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != 0x5373F477 || nt->OptionalHeader.SizeOfImage != 0x8D000) {
        log::get()->warn("SkipIntro: unrecognized Bink build");
        return;
    }

    auto *target = reinterpret_cast<void *>(GetProcAddress(bink, "BinkDoFrame"));
    seek         = reinterpret_cast<Seek>(GetProcAddress(bink, "BinkGoto"));
    if (target && (!skipLogo || seek)) {
        auto hook = safetyhook::InlineHook::create(
            target, reinterpret_cast<void *>(&do_frame), safetyhook::InlineHook::StartDisabled);
        if (hook) {
            decode = std::move(*hook);
            if (decode.enable()) {
                log::get()->debug("Bink: skip logo={}, track playback={}", skipLogo, trackPlayback);
                return;
            }
            decode.reset();
        }
    }
    log::get()->warn("SkipIntro: Bink hook unavailable");
}
