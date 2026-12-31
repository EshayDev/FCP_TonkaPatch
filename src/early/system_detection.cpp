#include "early/system_detection.hpp"

#include <cwchar>

#include <array>
#include <utility>
#include <safetyhook/mid_hook.hpp>

#include <Windows.h>
#include <wincrypt.h>

#include "logger.hpp"

#include "game/addresses.hpp"

namespace {
    constexpr wchar_t      detector[] = L"systemdetection64.dll";
    wchar_t                detectorPath[MAX_PATH];
    safetyhook::MidHook detectorHook;
    uintptr_t resume;

    // Match the actual file, not just its timestamp (shared with FC4).
    bool matches_detector(HANDLE file) {
        // The detector shared by bin and bin_plus has the same PE sections as the original.
        using Digest = std::array<BYTE, 32>;
        constexpr Digest original {0xb9, 0x27, 0x60, 0xec, 0xe2, 0x23, 0xfd, 0xa5,
                                   0xaa, 0x0f, 0x30, 0x23, 0x7f, 0x4c, 0x08, 0xa3,
                                   0x7f, 0xc0, 0xa0, 0x48, 0x24, 0x3e, 0xc2, 0xf7,
                                   0xf9, 0xe4, 0x83, 0x5d, 0xc1, 0xc4, 0x0e, 0x92};
        constexpr Digest ubisoft {0xd7, 0xa5, 0x63, 0x2e, 0x7a, 0xf7, 0x51, 0xd1,
                                  0x5c, 0x5d, 0x15, 0x1b, 0xb6, 0x54, 0xeb, 0xee,
                                  0x39, 0x1e, 0x7c, 0x0e, 0xf7, 0xb5, 0xeb, 0x8a,
                                  0x9f, 0xf1, 0xb9, 0x56, 0x04, 0xb4, 0x04, 0xaf};
        LARGE_INTEGER size {};
        HCRYPTPROV    provider {};
        if (!GetFileSizeEx(file, &size) || (size.QuadPart != 484072 && size.QuadPart != 478208) ||
            !CryptAcquireContextW(&provider, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT))
            return false;

        HCRYPTHASH hash {};
        bool       match = false;
        if (CryptCreateHash(provider, CALG_SHA_256, 0, 0, &hash)) {
            BYTE  buffer[16384];
            DWORD read = 0;
            while (ReadFile(file, buffer, sizeof(buffer), &read, nullptr)) {
                if (!read) {
                    Digest      digest {};
                    DWORD       length = sizeof(digest);
                    const auto &expected = size.QuadPart == 484072 ? original : ubisoft;
                    match = CryptGetHashParam(hash, HP_HASHVAL, digest.data(), &length, 0) &&
                            digest == expected;
                    break;
                }
                if (!CryptHashData(hash, buffer, read, 0))
                    break;
            }
            CryptDestroyHash(hash);
        }
        CryptReleaseContext(provider, 0);
        return match;
    }

    bool known_detector() {
        const DWORD size = GetModuleFileNameW(nullptr, detectorPath, MAX_PATH);
        if (!size || size >= MAX_PATH)
            return false;
        auto *leaf = wcsrchr(detectorPath, L'\\');
        if (!leaf || wcscpy_s(leaf + 1, MAX_PATH - (leaf + 1 - detectorPath), detector))
            return false;
        const HANDLE file = CreateFileW(detectorPath,
                                        GENERIC_READ,
                                        FILE_SHARE_READ,
                                        nullptr,
                                        OPEN_EXISTING,
                                        FILE_ATTRIBUTE_NORMAL,
                                        nullptr);
        if (file == INVALID_HANDLE_VALUE)
            return false;
        const bool known = matches_detector(file);
        CloseHandle(file);
        return known;
    }

    void redirect(safetyhook::Context &ctx) {
        // Leave the original call intact on failure. The game's FreeLibrary
        // balances the reference acquired here on each successful load.
        const DWORD error = GetLastError();
        HMODULE self = nullptr;
        if (!GetModuleHandleW(detector) &&
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                               reinterpret_cast<LPCWSTR>(&detectorHook), &self)) {
            ctx.rax = reinterpret_cast<uintptr_t>(self);
            ctx.rip = resume;
            log::get()->debug("SystemDetection: redirected FCPrimal's detector request");
        }
        SetLastError(error);
    }

    DWORD WINAPI install_detector(LPVOID) {
        // The executable can still be unpacking when InitializeASI runs.
        auto *call = game::detector_call();
        if (call && !GetModuleHandleW(detector)) {
            resume = reinterpret_cast<uintptr_t>(call + 6);
            auto hook = safetyhook::MidHook::create(call, redirect);
            if (hook) {
                detectorHook = std::move(*hook);
                log::get()->debug("SystemDetection: hooked detector call");
                return 0;
            }
        }
        log::get()->warn("SystemDetection: detector call unavailable or already loaded; keeping original");
        return 0;
    }
} // namespace

void early::install_system_detection() {
    // init::install has already checked the executable name and build.
    if (GetModuleHandleW(detector) || !known_detector()) {
        log::get()->warn(
            "SystemDetection: unknown build or detector already loaded; keeping original");
        return;
    }
    if (const auto thread = CreateThread(nullptr, 0, install_detector, nullptr, 0, nullptr))
        CloseHandle(thread);
    else
        log::get()->warn("SystemDetection: worker unavailable; keeping original");
}
