#include <Windows.h>
#include <atomic>
#include <mutex>
#include <string_view>
#include "loader.hpp"
#include "logger.hpp"

namespace {
namespace fs = std::filesystem;
fs::path installed[2], overlay[2];
std::atomic_bool live{false};

// Intercept only FCPrimal's reads of the two exact game paths. The loader, other
// plugins and the rest of the process continue to see the installed archives.
const wchar_t* route(const wchar_t* name) noexcept {
    if (!name || !live) return nullptr;
    std::wstring_view path(name);
    if (path.size() < 9) return nullptr;
    const auto tail = path.data() + path.size() - 9;
    int i;
    if (!_wcsicmp(tail, L"patch.fat")) i = 0;
    else if (!_wcsicmp(tail, L"patch.dat")) i = 1;
    else return nullptr;
    wchar_t full[2048];
    DWORD n = GetFullPathNameW(name, ARRAYSIZE(full), full, nullptr);
    if (!n || n >= ARRAYSIZE(full)) return nullptr;
    const wchar_t* absolute = wcsncmp(full, L"\\\\?\\", 4) == 0 ? full + 4 : full;
    return !_wcsicmp(absolute, installed[i].c_str()) ? overlay[i].c_str() : nullptr;
}

const wchar_t* route(const char* name) noexcept {
    if (!name || !live) return nullptr;
    const auto length = strlen(name);
    if (length < 9 || _strnicmp(name + length - 9, "patch.", 6)) return nullptr;
    wchar_t wide[2048];
    return MultiByteToWideChar(CP_ACP, 0, name, -1, wide, ARRAYSIZE(wide)) ? route(wide) : nullptr;
}

template<typename Char>
HANDLE WINAPI open_file(const Char* path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa,
                        DWORD action, DWORD flags, HANDLE templateFile) {
    if (action == OPEN_EXISTING && !(flags & FILE_FLAG_DELETE_ON_CLOSE) &&
        !(access & (GENERIC_WRITE | GENERIC_ALL | DELETE | FILE_WRITE_DATA | FILE_APPEND_DATA |
                    FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | WRITE_DAC | WRITE_OWNER))) {
        if (auto redirected = route(path)) {
            HANDLE file = CreateFileW(redirected, access, share, sa, action, flags, templateFile);
            const auto error = GetLastError();
            const int i = redirected == overlay[0].c_str() ? 0 : 1;
            static std::atomic_bool seen[2]{};
            if (!seen[i].exchange(true)) {
                try {
                    log::get("loader")->info("FCPrimal: virtual {} open: {}", i ? "patch.dat" : "patch.fat",
                        file == INVALID_HANDLE_VALUE ? std::to_string(error) : "OK");
                } catch (...) {}
            }
            SetLastError(error);
            return file;
        }
    }
    if constexpr (sizeof(Char) == 1) return CreateFileA(path, access, share, sa, action, flags, templateFile);
    else return CreateFileW(path, access, share, sa, action, flags, templateFile);
}

template<typename Char>
DWORD WINAPI attributes(const Char* path) {
    if (auto redirected = route(path)) return GetFileAttributesW(redirected);
    if constexpr (sizeof(Char) == 1) return GetFileAttributesA(path);
    else return GetFileAttributesW(path);
}

BOOL WINAPI extended(const wchar_t* path, GET_FILEEX_INFO_LEVELS level, void* result) {
    auto redirected = route(path);
    return GetFileAttributesExW(redirected ? redirected : path, level, result);
}

template<typename Char, typename Data>
HANDLE WINAPI find_first(const Char* path, Data* data) {
    auto redirected = route(path);
    if constexpr (sizeof(Char) == 1) {
        if (!redirected) return FindFirstFileA(path, data);
        WIN32_FIND_DATAW wide{};
        HANDLE h = FindFirstFileW(redirected, &wide);
        if (h != INVALID_HANDLE_VALUE) {
            static_assert(offsetof(Data, cFileName) == offsetof(WIN32_FIND_DATAW, cFileName));
            memcpy(data, &wide, offsetof(Data, cFileName));
            WideCharToMultiByte(CP_ACP, 0, wide.cFileName, -1, data->cFileName, MAX_PATH, nullptr, nullptr);
            data->cAlternateFileName[0] = 0;
        }
        return h;
    } else return FindFirstFileW(redirected ? redirected : path, data);
}

bool attach(HMODULE engine) {
    auto base = reinterpret_cast<BYTE*>(engine);
    auto headers = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    auto dir = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.Size) return false;
    struct Hook { std::string_view name; void* callback; };
    const Hook hooks[] = {
        {"CreateFileA", reinterpret_cast<void*>(&open_file<char>)},
        {"CreateFileW", reinterpret_cast<void*>(&open_file<wchar_t>)},
        {"GetFileAttributesA", reinterpret_cast<void*>(&attributes<char>)},
        {"GetFileAttributesW", reinterpret_cast<void*>(&attributes<wchar_t>)},
        {"GetFileAttributesExW", reinterpret_cast<void*>(&extended)},
        {"FindFirstFileA", reinterpret_cast<void*>(&find_first<char, WIN32_FIND_DATAA>)},
        {"FindFirstFileW", reinterpret_cast<void*>(&find_first<wchar_t, WIN32_FIND_DATAW>)}
    };
    bool opens = false;
    for (auto dll = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); dll->Name; ++dll) {
        if (!dll->OriginalFirstThunk || _stricmp(reinterpret_cast<char*>(base + dll->Name), "kernel32.dll")) continue;
        auto names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + dll->OriginalFirstThunk);
        auto slots = reinterpret_cast<IMAGE_THUNK_DATA*>(base + dll->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            auto entry = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            for (const auto& hook : hooks) {
                if (hook.name != entry->Name) continue;
                auto slot = reinterpret_cast<void**>(&slots->u1.Function);
                DWORD old{};
                if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return false;
                InterlockedExchangePointer(slot, hook.callback);
                VirtualProtect(slot, sizeof(void*), old, &old);
                opens |= hook.name.starts_with("CreateFile");
            }
        }
    }
    return opens;
}

void start(HMODULE module) {
    wchar_t filename[2048];
    const auto n = GetModuleFileNameW(module, filename, ARRAYSIZE(filename));
    if (!n || n >= ARRAYSIZE(filename)) return;
    fs::path ini(filename);
    ini.replace_extension(".ini");
    const auto game = ini.parent_path().parent_path();
    auto engine = GetModuleHandleW(L"FCPrimal.exe");
    if (!engine) return;
    auto cache = tonka::prepare(game, ini, true);
    if (cache.empty()) return;
    for (int i = 0; i != 2; ++i) {
        const auto leaf = i ? L"patch.dat" : L"patch.fat";
        installed[i] = game / "data_win32" / leaf;
        overlay[i] = cache / leaf;
    }
    if (!attach(engine)) {
        throw std::runtime_error("FCPrimal file imports unavailable");
    }
    live = true;
    log::get("loader")->info("Virtual patch: {}", cache.string());
}
}

extern "C" BOOL WINAPI _DllMainCRTStartup(HINSTANCE, DWORD, LPVOID);
extern "C" IMAGE_DOS_HEADER __ImageBase;
extern "C" __declspec(dllexport) void InitializeASI() {
    static std::once_flag once;
    std::call_once(once, [] {
        try { start(reinterpret_cast<HMODULE>(&__ImageBase)); }
        catch (const std::exception& e) { log::get("loader")->error("Startup failed: {}", e.what()); }
    });
}

extern "C" BOOL WINAPI asi_entry(HINSTANCE module, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_DETACH && reserved) return TRUE;
    return _DllMainCRTStartup(module, reason, reserved);
}
