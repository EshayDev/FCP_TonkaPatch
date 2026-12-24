#include "early/system_detection.hpp"

#include <cwchar>

#include <array>
#include <intrin.h>

#include <Windows.h>
#include <wincrypt.h>

#include "logger.hpp"

#include "early/api_hook.hpp"

namespace {
    constexpr wchar_t      detector[] = L"systemdetection64.dll";
    wchar_t                detectorPath[MAX_PATH];
    safetyhook::InlineHook g_load_w;

    // Match the actual file, not just its timestamp (shared with FC4).
    bool matches_detector(HANDLE file) {
        constexpr std::array<BYTE, 32> expected {0xb9, 0x27, 0x60, 0xec, 0xe2, 0x23, 0xfd, 0xa5,
                                                 0xaa, 0x0f, 0x30, 0x23, 0x7f, 0x4c, 0x08, 0xa3,
                                                 0x7f, 0xc0, 0xa0, 0x48, 0x24, 0x3e, 0xc2, 0xf7,
                                                 0xf9, 0xe4, 0x83, 0x5d, 0xc1, 0xc4, 0x0e, 0x92};
        LARGE_INTEGER                  size {};
        HCRYPTPROV                     provider {};
        if (!GetFileSizeEx(file, &size) || size.QuadPart != 484072 ||
            !CryptAcquireContextW(&provider, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT))
            return false;

        HCRYPTHASH hash {};
        bool       match = false;
        if (CryptCreateHash(provider, CALG_SHA_256, 0, 0, &hash)) {
            BYTE  buffer[16384];
            DWORD read = 0;
            while (ReadFile(file, buffer, sizeof(buffer), &read, nullptr)) {
                if (!read) {
                    std::array<BYTE, 32> digest {};
                    DWORD                length = sizeof(digest);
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

    HMODULE WINAPI load_w(LPCWSTR path) {
        // Accept the bare name or the exact adjacent file checked at startup.
        if (path && (!_wcsicmp(path, detector) || !_wcsicmp(path, detectorPath))) {
            const DWORD              error = GetLastError();
            MEMORY_BASIC_INFORMATION region {};
            HMODULE                  self = nullptr;
            if (VirtualQuery(_ReturnAddress(), &region, sizeof(region)) &&
                region.AllocationBase == GetModuleHandleW(nullptr) && !GetModuleHandleW(detector) &&
                GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                                   reinterpret_cast<LPCWSTR>(&g_load_w),
                                   &self)) {
                // The game's FreeLibrary balances this extra reference.
                log::get()->debug("SystemDetection: redirected FCPrimal's LoadLibraryW");
                SetLastError(error);
                return self;
            }
            SetLastError(error);
        }
        return g_load_w.unsafe_call<HMODULE>(path);
    }
} // namespace

void early::install_system_detection() {
    // init::install has already checked the executable name and build.
    if (GetModuleHandleW(detector) || !known_detector()) {
        log::get()->warn(
            "SystemDetection: unknown build or detector already loaded; keeping original");
        return;
    }
    if (detail::arm(g_load_w, "LoadLibraryW", reinterpret_cast<void *>(&load_w)))
        log::get()->debug("SystemDetection: hooked LoadLibraryW");
    else
        log::get()->warn("SystemDetection: LoadLibraryW hook unavailable; keeping original");
}
