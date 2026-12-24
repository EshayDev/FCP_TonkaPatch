#include "early/launch.hpp"

#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <intrin.h>

#include "early/api_hook.hpp"
#include "logger.hpp"

namespace {
    std::wstring           arguments;
    std::string            narrowArguments;
    char                  *narrowLine;
    safetyhook::InlineHook commandLine;
    std::uintptr_t         imageBase;
    DWORD                  imageSize;
    std::atomic_flag       delivered;
    decltype(&SetThreadAffinityMask) originalAffinity;
    std::array<DWORD_PTR, 32> workerMasks {};
    unsigned workerCount;

    // Choose one available logical processor per fastest-class physical core.
    // Don't infer SMT pairs from processor numbers or span processor groups.
    bool select_cores(unsigned workers) {
        DWORD_PTR allowed, system;
        if (GetActiveProcessorGroupCount() != 1 ||
            !GetProcessAffinityMask(GetCurrentProcess(), &allowed, &system))
            return false;
        DWORD bytes = 0;
        GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &bytes);
        if (!bytes)
            return false;
        std::vector<BYTE> data(bytes);
        if (!GetLogicalProcessorInformationEx(RelationProcessorCore,
                reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(data.data()), &bytes))
            return false;

        BYTE fastest = 0;
        unsigned count = 0;
        std::array<DWORD_PTR, 32> candidates {};
        for (DWORD pos = 0; pos < bytes;) {
            const auto *record = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(
                data.data() + pos);
            const auto &core = record->Processor;
            if (!record->Size || record->Size > bytes - pos || core.GroupCount != 1)
                return false;
            pos += record->Size;
            if (core.EfficiencyClass > fastest) {
                fastest = core.EfficiencyClass;
                count = 0;
            }
            const auto mask = core.GroupMask[0].Mask & allowed;
            if (core.EfficiencyClass == fastest && mask && count < workers)
                candidates[count++] = mask & (~mask + 1);
        }
        if (count != workers)
            return false;
        workerMasks = candidates;
        return true;
    }

    // These import RVAs are specific to the executable checked in init.cpp.
    // Require a resolved, unmodified slot. Leave other modules' imports alone.
    bool replace_import(DWORD rva, const void *expected, void *replacement) {
        if (!expected || rva > imageSize - sizeof(void *))
            return false;
        auto **slot = reinterpret_cast<void **>(imageBase + rva);
        if (*slot != expected)
            return false;
        DWORD old;
        if (!VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old))
            return false;
        const auto previous = InterlockedCompareExchangePointer(slot, replacement,
                                                                const_cast<void *>(expected));
        VirtualProtect(slot, sizeof(void *), old, &old);
        return previous == expected;
    }

    DWORD_PTR assign_worker(HANDLE thread, DWORD_PTR mask, std::uintptr_t caller) {
        // Primal also walks every CPU with a single thread at +0x3A45025.
        // Only change the distinct worker assignments observed in the v0.3 log.
        if (caller != 0x5E90217 || !std::has_single_bit(mask))
            return originalAffinity(thread, mask);
        const auto slot = static_cast<unsigned>(std::countr_zero(mask));
        if (slot >= workerCount)
            return originalAffinity(thread, mask);
        auto target = workerMasks[slot] ? workerMasks[slot] : mask;
        auto result = originalAffinity(thread, target);
        if (!result && target != mask) {
            target = mask;
            result = originalAffinity(thread, target);
        }
        const auto error = GetLastError();
        log::get()->debug("JobThreads: worker {} thread {} -> CPU {} ({})",
                          slot, GetThreadId(thread), std::countr_zero(target), result ? "ok" : "failed");
        SetLastError(error);
        return result;
    }

    DWORD_PTR WINAPI worker_affinity(HANDLE thread, DWORD_PTR mask) {
        return assign_worker(thread, mask, reinterpret_cast<std::uintptr_t>(_ReturnAddress()) - imageBase);
    }

    LPWSTR WINAPI game_command_line() {
        // Keep the process command line and other DLLs' views unchanged.
        const auto caller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
        if (caller - imageBase < imageSize) {
            if (!delivered.test_and_set()) {
                const auto error = GetLastError();
                log::get()->debug("JobThreads: supplied modified command line to FCPrimal.exe+{:#x}",
                                  caller - imageBase);
                SetLastError(error);
            }
            return arguments.data();
        }
        return commandLine.original<decltype(&GetCommandLineW)>()();
    }
} // namespace

void early::install_launch(unsigned workers, bool separateCores) {
    if (!workers || commandLine)
        return;

    // Conservative FC4 limits, not a verified Primal descriptor capacity.
    SYSTEM_INFO system {};
    GetSystemInfo(&system);
    if (workers < 4 || workers > 32 || workers >= system.dwNumberOfProcessors) {
        log::get()->info("JobThreads: ignoring {} on {} logical processors", workers,
                         system.dwNumberOfProcessors);
        return;
    }

    const auto *line = GetCommandLineW();
    if (FindStringOrdinal(FIND_FROMSTART, line, -1, L"-threadcount=", -1, TRUE) >= 0) {
        log::get()->info("JobThreads: keeping explicit -threadcount argument");
        return;
    }

    // Unlike FC4 there is no FC64 import to replace. Only subsequent command
    // line reads by the EXE can see this request; never resize a running pool.
    arguments = std::wstring(line) + L" -threadcount=" + std::to_wstring(workers);
    if (arguments.size() >= 32767) {
        log::get()->warn("JobThreads: command line too long");
        return;
    }
    imageBase = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(imageBase);
    const auto *nt  = reinterpret_cast<const IMAGE_NT_HEADERS *>(imageBase + dos->e_lfanew);
    imageSize       = nt->OptionalHeader.SizeOfImage;
    // WinMain can receive the ANSI command line from the CRT without a call
    // to GetCommandLineW. Give only Primal a private copy of the data import.
    const auto crt = GetModuleHandleW(L"msvcr100.dll");
    const auto acmdln = crt ? reinterpret_cast<char **>(GetProcAddress(crt, "_acmdln")) : nullptr;
    bool redirected = false;
    if (acmdln && *acmdln && **acmdln && !std::strstr(*acmdln, "-threadcount=")) {
        narrowArguments = std::string(*acmdln) + " -threadcount=" + std::to_string(workers);
        narrowLine = narrowArguments.data();
        if (narrowArguments.size() < 32767)
            redirected = replace_import(0x68E0F28, acmdln, &narrowLine);
    }
    const bool wide = detail::arm(commandLine, "GetCommandLineW",
                                  reinterpret_cast<void *>(&game_command_line));
    log::get()->info("JobThreads: requested -threadcount={}, CRT import: {}, wide hook: {}",
                     workers, redirected, wide);
    if (separateCores || log::get()->should_log(spdlog::level::debug)) {
        workerCount = workers;
        const bool mapped = separateCores && select_cores(workers);
        originalAffinity = &SetThreadAffinityMask;
        const bool observed = replace_import(0x68E0228, reinterpret_cast<void *>(originalAffinity),
                                             reinterpret_cast<void *>(&worker_affinity));
        log::get()->info("JobThreads: affinity hook: {}, separate physical cores: {}",
                         observed, observed && mapped);
    }
}
