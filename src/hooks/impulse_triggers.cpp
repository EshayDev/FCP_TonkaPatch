#include "hooks/impulse_triggers.hpp"
#include "game/addresses.hpp"
#include "logger.hpp"
#include <Windows.h>
#include <algorithm>
#include <cstring>
#include <utility>

#include <array>
#include <atomic>
#include <roapi.h>
#include <windows.gaming.input.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>
#include <safetyhook/mid_hook.hpp>

namespace {
    namespace wgi = ABI::Windows::Gaming::Input;
    using Microsoft::WRL::ComPtr;
    using Motors = std::array<float, 4>;
    constexpr auto channel = "hooks.impulse_triggers";

    safetyhook::MidHook capture, resetEffect, output, stop;
    std::atomic_uint received {}, grips {};
    uintptr_t resume {};
    std::atomic_bool ready {};
    SRWLOCK lock = SRWLOCK_INIT;
    CONDITION_VARIABLE changed = CONDITION_VARIABLE_INIT;
    Motors pending {};
    ULONGLONG lastUpdate {}, lastTrigger {};
    std::array<float, 2> triggers {};
    bool engaged {};

    // WGI doesn't expose XInput slot numbers. Keep stock vibration rather
    // than guessing which controller to drive when several are connected.
    ComPtr<wgi::IGamepad> sole_gamepad(wgi::IGamepadStatics &statics) {
        ComPtr<ABI::Windows::Foundation::Collections::IVectorView<wgi::Gamepad *>> pads;
        ComPtr<wgi::IGamepad> pad;
        unsigned count {};
        if (SUCCEEDED(statics.get_Gamepads(&pads)) && pads &&
            SUCCEEDED(pads->get_Size(&count)) && count == 1 && SUCCEEDED(pads->GetAt(0, &pad)))
            return pad;
        return {};
    }

    // Keep WinRT activation, device enumeration and Bluetooth writes off the
    // input thread. Resend sustained effects, but never replay on reconnect.
    DWORD WINAPI worker(void *) {
        Microsoft::WRL::Wrappers::RoInitializeWrapper runtime(RO_INIT_MULTITHREADED);
        ComPtr<wgi::IGamepadStatics> statics;
        const Microsoft::WRL::Wrappers::HStringReference name(RuntimeClass_Windows_Gaming_Input_Gamepad);
        if (FAILED(runtime) || FAILED(RoGetActivationFactory(name.Get(), IID_PPV_ARGS(&statics)))) {
            log::get(channel)->warn("Windows.Gaming.Input unavailable. Keeping XInput vibration.");
            return 0;
        }
        ComPtr<wgi::IGamepad> pad;
        ULONGLONG scan {}, resend {};
        const auto start = GetTickCount64();
        unsigned reports {};
        Motors sent {};
        for (;;) {
            const auto now = GetTickCount64();
            if (now >= scan) {
                scan = now + 1000;
                if (reports < 2 && now - start >= (reports ? 120000 : 30000)) {
                    ++reports;
                    log::get(channel)->info("Calls after {}s: PC effect pairs {}, grip output {}",
                        (now - start) / 1000, received.load(), grips.load());
                }
                auto next = sole_gamepad(*statics.Get());
                if (next.Get() != pad.Get()) {
                    AcquireSRWLockExclusive(&lock);
                    ready = false;
                    pending = {};
                    engaged = false;
                    triggers = {};
                    ReleaseSRWLockExclusive(&lock);
                    if (pad && sent != Motors{}) pad->put_Vibration({});
                    sent = {};
                    pad = std::move(next);
                    ready = pad != nullptr;
                    log::get(channel)->info("{}", pad ? "Gamepad connected" : "Using stock XInput vibration");
                }
            }
            AcquireSRWLockExclusive(&lock);
            if (pending != Motors{} && now > lastUpdate + 500) {
                pending = {};
                triggers = {};
            }
            if (pending == sent && (sent == Motors{} || now < resend)) {
                const auto due = sent == Motors{} ? scan : (std::min)(scan, resend);
                SleepConditionVariableSRW(&changed, &lock, static_cast<DWORD>(due - now), 0);
                ReleaseSRWLockExclusive(&lock);
                continue;
            }
            sent = pending;
            ReleaseSRWLockExclusive(&lock);
            resend = now + 100;
            if (!pad) continue;
            if (FAILED(pad->put_Vibration({sent[0], sent[1], sent[2], sent[3]}))) {
                AcquireSRWLockExclusive(&lock);
                ready = false;
                pending = {};
                engaged = false;
                triggers = {};
                ReleaseSRWLockExclusive(&lock);
                sent = {};
                pad.Reset();
                log::get(channel)->warn("Vibration write failed. Returning to XInput.");
            } else if (sent[2] || sent[3]) {
                static bool reported = false;
                if (!reported)
                    log::get(channel)->info("Native trigger output accepted by Windows");
                reported = true;
            }
        }
    }

    // The PC mixer stores the grip pair, then sends the remaining two
    // clamped curves to a no-op.
    // Hook only that caller, not the stub shared by unrelated features.
    void receive(safetyhook::Context &ctx) {
        const float left = ctx.xmm2.f32[0], right = ctx.xmm3.f32[0];
        if (++received == 1)
            log::get(channel)->info("First PC trigger pair: {:.3f}, {:.3f}", left, right);
        if (!(left >= 0 && left <= 1 && right >= 0 && right <= 1)) return;
        AcquireSRWLockExclusive(&lock);
        triggers = {left, right};
        lastTrigger = GetTickCount64();
        ReleaseSRWLockExclusive(&lock);
        static std::atomic_flag reported {};
        if ((left || right) && !reported.test_and_set())
            log::get(channel)->info("Native trigger signal: left {:.3f}, right {:.3f}", left, right);
    }

    void clear(safetyhook::Context &) {
        AcquireSRWLockExclusive(&lock);
        triggers = {};
        pending = {};
        WakeConditionVariable(&changed);
        ReleaseSRWLockExclusive(&lock);
    }

    // Before the grip-only equality check, so trigger-only changes survive.
    void send(safetyhook::Context &ctx) {
        ++grips;
        static std::atomic_flag reported {};
        if ((static_cast<WORD>(ctx.r8) || static_cast<WORD>(ctx.r9)) && !reported.test_and_set())
            log::get(channel)->info("First nonzero grip output. PC effect pairs {}", received.load());
        if (!ready) return;
        const bool muted = *reinterpret_cast<const BYTE *>(ctx.rcx + 0x94) != 0;
        AcquireSRWLockExclusive(&lock);
        const auto now = GetTickCount64();
        // Grip updates continue even if a trigger source disappears.
        if (muted || now > lastTrigger + 500) triggers = {};
        if (ready && (engaged || triggers[0] || triggers[1])) {
            engaged = true;
            lastUpdate = now;
            const Motors next {static_cast<WORD>(ctx.r8) / 65535.f, static_cast<WORD>(ctx.r9) / 65535.f,
                               triggers[0], triggers[1]};
            if (pending != next) {
                pending = next;
                WakeConditionVariable(&changed);
            }
            ctx.rip = resume;
        }
        ReleaseSRWLockExclusive(&lock);
    }

    DWORD WINAPI install(void *) {
        auto *pair = game::wait(game::pair);
        auto *end = game::wait(game::stop);
        auto *grip = game::wait(game::grip);
        auto *reset = game::wait(game::clear);
        if (pair && end && grip && reset) {
            resume = reinterpret_cast<uintptr_t>(grip + 9);
            auto a = safetyhook::MidHook::create(pair, receive);
            auto b = safetyhook::MidHook::create(reset, clear);
            auto c = safetyhook::MidHook::create(grip + 4, send);
            auto d = safetyhook::MidHook::create(end, [](safetyhook::Context &) {
                AcquireSRWLockExclusive(&lock);
                triggers = {};
                ReleaseSRWLockExclusive(&lock);
            });
            if (a && b && c && d) {
                resetEffect = std::move(*d);
                capture = std::move(*a);
                stop = std::move(*b);
                output = std::move(*c);
                log::get(channel)->info("Listening for native trigger effects");
                return worker(nullptr);
            }
        }
        log::get(channel)->warn("Trigger hooks unavailable. Keeping XInput.");
        return 0;
    }
}

void hooks::install_impulse_triggers() {
    if (HANDLE thread = CreateThread(nullptr, 0, install, nullptr, 0, nullptr))
        CloseHandle(thread);
    else
        log::get(channel)->warn("Could not start trigger worker");
}
