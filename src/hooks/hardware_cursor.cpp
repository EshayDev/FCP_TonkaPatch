#include "hooks/hardware_cursor.hpp"
#include "hooks/cursor_image.hpp"
#include "logger.hpp"

#include <CommCtrl.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <exception>
#include <utility>
#include <safetyhook/mid_hook.hpp>

namespace {
    namespace art = hooks::cursor_image;
    using State = art::State;
    using Context = safetyhook::Context;
    using Frames = std::array<HCURSOR, art::frame_count>;

    std::optional<art::Image> image;
    std::atomic<HWND> window;
    constexpr int hidden = -1;
    std::atomic<int> requested {hidden};
    constexpr UINT refresh = WM_APP + 0x54C;
    constexpr UINT_PTR timer = 0x54434F52;
    constexpr UINT_PTR hideTimer = timer + 1;
    bool pendingHide;

    // Only the window thread touches USER handles and the ShowCursor counter.
    Frames cursors {};
    int width, increments;
    int current = hidden;
    DWORD started;

    void release(Frames &frames) {
        for (auto &cursor : frames) {
            if (cursor)
                DestroyCursor(cursor);
            cursor = nullptr;
        }
    }

    HCURSOR activeCursor() {
        const auto state = static_cast<State>(current);
        const auto index = art::frame(state, GetTickCount() - started);
        return cursors[index];
    }

    bool insideClient(HWND hwnd) {
        POINT point {};
        RECT client {};
        return GetCursorPos(&point) && ScreenToClient(hwnd, &point) &&
               GetClientRect(hwnd, &client) && PtInRect(&client, point);
    }

    bool resize(HWND hwnd) {
        RECT area {};
        if (!GetClientRect(hwnd, &area) || IsRectEmpty(&area))
            return width != 0;
        // Primal's pointer includes transparent padding. A 36-unit canvas
        // matches the software pointer's visible bounds on the map.
        constexpr int canvas = 36;
        const int size = std::clamp(std::min(MulDiv(area.right, canvas, 1280),
                                             MulDiv(area.bottom, canvas, 720)), 16, 256);
        if (size == width)
            return true;
        Frames next {};
        for (unsigned i = 0; i < next.size(); ++i) {
            try {
                next[i] = art::create(*image, size, i);
            } catch (const std::exception &error) {
                log::get()->warn("HardwareCursor: frame {} failed: {}", i, error.what());
            }
            if (!next[i]) {
                release(next);
                return width != 0;
            }
        }
        cursors.swap(next);
        width = size;
        if (current != hidden && GetForegroundWindow() == hwnd && insideClient(hwnd))
            SetCursor(activeCursor());
        release(next);
        return true;
    }

    void change(HWND hwnd, int next) {
        if (current == next)
            return;
        KillTimer(hwnd, timer);
        if (next == hidden) {
            if (GetForegroundWindow() == hwnd && insideClient(hwnd))
                SetCursor(nullptr);
            while (increments > 0) {
                ShowCursor(FALSE);
                --increments;
            }
        } else {
            started = GetTickCount();
            if (current == hidden) {
                while (increments < 32) {
                    const int count = ShowCursor(TRUE);
                    if (count > 0) {
                        ShowCursor(FALSE);
                        break;
                    }
                    ++increments;
                    if (!count)
                        break;
                }
            }
            if (next != static_cast<int>(State::normal))
                SetTimer(hwnd, timer, 15, nullptr);
        }
        current = next;
        if (next != hidden && insideClient(hwnd))
            SetCursor(activeCursor());
        static unsigned seen = 0;
        if (!(seen & (1u << (next + 1)))) {
            seen |= 1u << (next + 1);
            constexpr const char *names[] = {"hidden", "normal", "grab", "wait"};
            log::get()->info("HardwareCursor: {}", names[next + 1]);
        }
    }

    LRESULT CALLBACK process(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR) {
        if (msg == WM_NCDESTROY) {
            window = nullptr;
            requested = hidden;
            KillTimer(hwnd, hideTimer);
            pendingHide = false;
            change(hwnd, hidden);
            release(cursors);
            width = 0;
            RemoveWindowSubclass(hwnd, process, id);
        } else if (msg == refresh || msg == WM_ACTIVATEAPP || msg == WM_KILLFOCUS ||
                   msg == WM_SETFOCUS || (msg == WM_TIMER && wp == hideTimer)) {
            if (msg == WM_TIMER && !pendingHide)
                return 0;
            const bool focused = msg != WM_KILLFOCUS && (msg != WM_ACTIVATEAPP || wp) &&
                                 GetForegroundWindow() == hwnd;
            const int wanted = focused ? requested.load() : hidden;
            if (pendingHide) {
                KillTimer(hwnd, hideTimer);
                pendingHide = false;
            }
            // Ignore brief hide/show pairs between menu frames. Never delay focus loss.
            if (msg == refresh && focused && wanted == hidden && current != hidden &&
                SetTimer(hwnd, hideTimer, 60, nullptr)) {
                pendingHide = true;
                return 0;
            }
            change(hwnd, wanted);
            if (msg == refresh || msg == WM_TIMER)
                return 0;
        } else if (msg == WM_SIZE && wp != SIZE_MINIMIZED) {
            resize(hwnd);
        } else if (msg == WM_SETCURSOR && LOWORD(lp) == HTCLIENT && current != hidden &&
                   GetForegroundWindow() == hwnd) {
            SetCursor(activeCursor());
            return TRUE;
        } else if (msg == WM_TIMER && wp == timer) {
            if (current != hidden && GetForegroundWindow() == hwnd) {
                if (insideClient(hwnd))
                    SetCursor(activeCursor());
                if (current == static_cast<int>(State::grab) &&
                    art::frame(State::grab, GetTickCount() - started) == art::frame(State::grab, 1000))
                    KillTimer(hwnd, timer);
            }
            return 0;
        }
        return DefSubclassProc(hwnd, msg, wp, lp);
    }

    // On the window thread after CreateWindowExW and ShowCursor, before ShowWindow.
    void attach(Context &ctx) {
        const auto hwnd = reinterpret_cast<HWND>(ctx.rbx);
        if (!hwnd || window.load())
            return;
        try {
            wchar_t path[MAX_PATH];
            const auto length = GetModuleFileNameW(nullptr, path, MAX_PATH);
            if (length && length < MAX_PATH && !image)
                image = art::load(std::filesystem::path(path).parent_path().parent_path() / L"data_win32");
            if (image && resize(hwnd) && SetWindowSubclass(hwnd, process, timer, 0)) {
                window = hwnd;
                log::get()->info("HardwareCursor: attached, {}px, {} frames", width, cursors.size());
                return;
            }
        } catch (const std::exception &error) {
            log::get()->warn("HardwareCursor: {}", error.what());
        }
        release(cursors);
        width = 0;
        log::get()->warn("HardwareCursor: {} failed, keeping software cursor",
                         image ? "window or cursor setup" : "artwork load");
    }

    bool request(int state) {
        const auto hwnd = window.load();
        if (!hwnd) {
            static std::atomic_flag warned;
            if (state != hidden && !warned.test_and_set())
                log::get()->warn("HardwareCursor: no attached window, keeping software cursor");
            return false;
        }
        if (requested.exchange(state) == state || PostMessageW(hwnd, refresh, 0, 0))
            return true;
        requested = hidden;
        return false;
    }

    // Keep CFireMouseCursor's logical visibility (+18h) and timeline intact.
    // Override only the argument passed to the Fire clip's visibility setter.
    void visibility(Context &ctx) {
        if (request((ctx.rdx & 0xff) ? 0 : hidden))
            ctx.rdx = 0;
    }
    void clipReady(Context &ctx) {
        const auto state = *reinterpret_cast<const unsigned *>(ctx.rbx + 0x1c);
        if (state <= 2 && request(ctx.r8 ? static_cast<int>(state) : hidden))
            ctx.r8 = 0;
    }
    void animation(Context &ctx) {
        const auto state = static_cast<unsigned>(ctx.rdx);
        if (state <= 2 && *reinterpret_cast<const unsigned char *>(ctx.rcx + 0x18))
            request(static_cast<int>(state));
    }
    void detachClip(Context &) {
        request(hidden);
    }

    struct Site {
        unsigned rva;
        unsigned char bytes[14];
        safetyhook::MidHookFn callback;
    };
    // Attach last: no Fire callback can suppress a clip until the window is ready.
    constexpr Site sites[] = {
        {0x54b058b, {0x44,0x0f,0xb6,0xc2,0x48,0x8d,0x54,0x24,0x20,0xe8,0xd7,0x6f,0xd3,0xfe}, visibility},
        {0x54ab375, {0x48,0x8b,0x4b,0x10,0x48,0x8d,0x54,0x24,0x20,0xe8,0xed,0xc1,0xd3,0xfe}, clipReady},
        {0x54ab282, {0x89,0x51,0x1c,0x85,0xd2,0x74,0x46,0xff,0xca,0x74,0x25,0xff,0xca,0x75}, animation},
        {0x54b5ada, {0x48,0x83,0x79,0x08,0x00,0x48,0x8d,0x05,0x0a,0x82,0x7d,0xfd,0x48,0x89}, detachClip},
        {0x3a3bc04, {0x48,0x8d,0x15,0x55,0x01,0x02,0xff,0x48,0x89,0xd9,0xff,0x15,0xfc,0x54}, attach},
    };
    using Hooks = std::array<safetyhook::MidHook, std::size(sites)>;
    Hooks hooksInstalled;

    bool matches(const BYTE *address, const Site &site) {
        MEMORY_BASIC_INFORMATION region {};
        constexpr DWORD executable = PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        return VirtualQuery(address, &region, sizeof(region)) && region.State == MEM_COMMIT &&
               !(region.Protect & PAGE_GUARD) && (region.Protect & executable) &&
               std::memcmp(address, site.bytes, sizeof(site.bytes)) == 0;
    }

    DWORD WINAPI waitForFire(LPVOID) {
        // init::install checks the PE identity. Wait for the game to unpack all five sites.
        auto *base = reinterpret_cast<BYTE *>(GetModuleHandleW(nullptr));
        for (int attempt = 0; attempt < 2000; ++attempt) {
            const auto *missing = std::find_if(std::begin(sites), std::end(sites),
                [base](const Site &site) { return !matches(base + site.rva, site); });
            if (missing != std::end(sites)) {
                if (attempt == 1999)
                    log::get()->warn("HardwareCursor: signature missing at {:#x}", missing->rva);
                Sleep(5);
                continue;
            }
            Hooks pending;
            for (size_t i = 0; i < pending.size(); ++i) {
                const auto &site = sites[i];
                auto hook = safetyhook::MidHook::create(base + site.rva, site.callback);
                if (!hook) {
                    log::get()->warn("HardwareCursor: hook failed at {:#x}", site.rva);
                    return 0;
                }
                pending[i] = std::move(*hook);
            }
            hooksInstalled = std::move(pending);
            log::get()->info("HardwareCursor: hooked Fire UI");
            return 0;
        }
        return 0;
    }
} // namespace

void hooks::install_hardware_cursor() {
    const HANDLE thread = CreateThread(nullptr, 0, waitForFire, nullptr, 0, nullptr);
    if (!thread) {
        log::get()->warn("HardwareCursor: failed to start worker ({})", GetLastError());
        return;
    }
    CloseHandle(thread);
}
