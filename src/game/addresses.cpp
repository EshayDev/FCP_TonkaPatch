#include "game/addresses.hpp"

#include <cstdint>
#include <cstring>

#include <algorithm>
#include <bit>
#include <charconv>
#include <emmintrin.h>
#include <vector>

namespace {
    struct Pattern {
        struct Literal {
            size_t index;
            BYTE   value;
        };
        std::vector<Literal> literals;
        size_t               length {};

        bool parse(std::string_view bytes) {
            while (!bytes.empty()) {
                const auto end   = bytes.find(' ');
                const auto token = bytes.substr(0, end);
                if (token != "?") {
                    BYTE value {};
                    auto last   = token.data() + token.size();
                    auto result = std::from_chars(token.data(), last, value, 16);
                    if (token.size() != 2 || result.ec != std::errc {} || result.ptr != last)
                        return false;
                    literals.push_back({length, value});
                }
                ++length;
                if (end == bytes.npos)
                    break;
                bytes.remove_prefix(end + 1);
            }
            return literals.size() >= 2;
        }

        bool matches(const BYTE *p) const {
            for (auto [index, value] : literals)
                if (p[index] != value)
                    return false;
            return true;
        }

        // Filter 16 possible starts at once. The final load stays within the readable span.
        bool scan(BYTE *begin, BYTE *end, BYTE *&hit) const {
            if (static_cast<size_t>(end - begin) < length)
                return true;
            auto      *limit  = end - length + 1;
            const auto filter = [](const BYTE *p, Literal byte) {
                auto data = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p + byte.index));
                return _mm_cmpeq_epi8(data, _mm_set1_epi8(static_cast<char>(byte.value)));
            };
            const auto accept = [&](BYTE *p) {
                if (!matches(p))
                    return true;
                if (hit)
                    return false;
                hit = p;
                return true;
            };
            while (limit - begin >= 16) {
                const auto mask =
                    _mm_and_si128(filter(begin, literals.front()), filter(begin, literals.back()));
                auto bits = static_cast<unsigned>(_mm_movemask_epi8(mask));
                for (; bits; bits &= bits - 1)
                    if (!accept(begin + std::countr_zero(bits)))
                        return false;
                begin += 16;
            }
            for (; begin < limit; ++begin)
                if (!accept(begin))
                    return false;
            return true;
        }
    };

    auto *image() {
        return reinterpret_cast<BYTE *>(GetModuleHandleW(nullptr));
    }

    bool accessible(const BYTE *p, size_t size, DWORD access) {
        MEMORY_BASIC_INFORMATION region {};
        return VirtualQuery(p, &region, sizeof region) && region.AllocationBase == image() &&
               region.State == MEM_COMMIT && !(region.Protect & PAGE_GUARD) &&
               (region.Protect & access) &&
               size <= region.RegionSize -
                           static_cast<size_t>(p - static_cast<BYTE *>(region.BaseAddress));
    }
} // namespace

game::Build game::build() {
    const auto *base = image();
    const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
    const auto stamp = nt->FileHeader.TimeDateStamp;
    const auto size = nt->OptionalHeader.SizeOfImage;
    if (stamp == 0x57D93BD3 && size == 0xA333000)
        return Build::standard;
    if (stamp == 0x61438EE1 && size == 0x14F8F000)
        return Build::plus;
    return Build::unknown;
}

static BYTE *scan(game::Site site, bool &ambiguous) {
    auto   *base = image();
    Pattern pattern;
    if (!base || !pattern.parse(site.bytes) || site.offset >= pattern.length)
        return nullptr;
    auto *dos     = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    auto *nt      = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
    BYTE *hit     = nullptr;
    auto *section = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
        const auto start = section->VirtualAddress;
        const auto size  = section->Misc.VirtualSize;
        if (!(section->Characteristics & IMAGE_SCN_MEM_EXECUTE))
            continue;
        if (start >= nt->OptionalHeader.SizeOfImage ||
            size > nt->OptionalHeader.SizeOfImage - start)
            return nullptr;
        auto *begin = base + start;
        auto *end   = begin + size;
        for (auto *p = begin; p < end;) {
            MEMORY_BASIC_INFORMATION region {};
            if (!VirtualQuery(p, &region, sizeof region))
                return nullptr;
            auto *next =
                (std::min)(end, static_cast<BYTE *>(region.BaseAddress) + region.RegionSize);
            constexpr DWORD readableCode = PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                                           PAGE_EXECUTE_WRITECOPY;
            if (region.State != MEM_COMMIT || !(region.Protect & readableCode) ||
                (region.Protect & PAGE_GUARD)) {
                if ((ambiguous = !pattern.scan(begin, p, hit)))
                    return nullptr;
                begin = next;
            }
            p = next;
        }
        if ((ambiguous = !pattern.scan(begin, end, hit)))
            return nullptr;
    }
    return hit ? hit + site.offset : nullptr;
}

BYTE *game::find(Site site) {
    bool ambiguous = false;
    return scan(site, ambiguous);
}

// The ASI runs before Primal has unpacked its code. Retry only missing
// signatures on startup workers, never ambiguous ones or per-frame lookups.
BYTE *game::wait(Site site) {
    // All sites share the original startup budget, even in multi-hook groups.
    static const auto deadline = GetTickCount64() + 10000;
    DWORD             delay    = 10;
    do {
        bool  ambiguous = false;
        auto *hit       = scan(site, ambiguous);
        if (hit || ambiguous)
            return hit;
        Sleep(delay);
        delay = (std::min)(delay * 2, 250UL);
    } while (GetTickCount64() < deadline);
    return nullptr;
}

BYTE *game::relative(const BYTE *end, size_t size) {
    int32_t displacement;
    std::memcpy(&displacement, end - sizeof displacement, sizeof displacement);
    auto           *p = reinterpret_cast<BYTE *>(reinterpret_cast<uintptr_t>(end) + displacement);
    constexpr DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                               PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return accessible(p, size, readable) ? p : nullptr;
}

BYTE *game::settings_slot(const BYTE *load) {
    // Both camera and viewport code only read the pointer. The settings
    // object it points to has its own lifetime and write checks.
    auto *slot = load ? relative(load + 7, sizeof(void *)) : nullptr;
    return reinterpret_cast<uintptr_t>(slot) % alignof(void *) == 0 ? slot : nullptr;
}

BYTE *game::detector_call() {
    auto *site = wait(detector_loader);
    if (!site)
        return nullptr;
    // LEA RCX, detector; ... CALL [LoadLibraryW]; two GetProcAddress lookups.
    const auto matches = [](const BYTE *end, const auto &name) {
        auto *target = relative(end, sizeof name);
        return target && !std::memcmp(target, name, sizeof name);
    };
    if (!matches(site + 7, L"systemdetection64.dll") ||
        !matches(site + 24, "GetHardwareInstance") || !matches(site + 56, "GetScoreInstance"))
        return nullptr;
    auto *slot = relative(site + 17, sizeof(void *));
    return slot && slot == reinterpret_cast<BYTE *>(import_slot("LoadLibraryW")) ? site + 11 : nullptr;
}

BYTE *game::warning_page() {
    // The autosave page has the same prologue. Follow MainMenuRootLoaded's jump.
    constexpr BYTE prologue[] =
        {0x49, 0x89, 0xe3, 0x55, 0x41, 0x54, 0x49, 0x8d, 0x6b, 0xa1, 0x48, 0x81, 0xec, 0xb8, 0, 0, 0};
    constexpr DWORD code = PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    const bool plus = build() == Build::plus;
    auto *root = wait(plus ? warning_root_plus : warning_root);
    if (!root)
        return nullptr;
    if (plus) {
        // Ubisoft+ routes this jump through a separate executable thunk.
        root = relative(root + 5, 5);
        if (!root || !accessible(root, 5, code) || *root != 0xe9)
            return nullptr;
    }
    auto *page = relative(root + 5, sizeof prologue);
    if (!page || !accessible(page, sizeof prologue, code) ||
        std::memcmp(page, prologue, sizeof prologue))
        return nullptr;
    return wait(warning_end) ? page : nullptr;
}

BYTE *game::variable(Site site, size_t instructionSize) {
    auto *read  = wait(site);
    auto *value = read ? relative(read + instructionSize, sizeof(LONG)) : nullptr;
    if (!value || reinterpret_cast<uintptr_t>(value) % alignof(LONG))
        return nullptr;
    auto *object = value - 0x28;
    // Unpacking can leave data pages executable as well as writable.
    // Never change page protection to force a console variable write.
    constexpr DWORD writable = PAGE_READWRITE | PAGE_WRITECOPY |
                               PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return accessible(object, 0x28 + sizeof(LONG), writable) ? object : nullptr;
}

// These slots are needed before unpacking. Use the executable's original
// thunk names rather than searching for code that calls them later.
void **game::import_slot(const char *name) {
    auto       *base = image();
    const auto *dos  = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    const auto *nt   = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
    const auto &dir  = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !dir.Size)
        return nullptr;
    auto  *dll  = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR *>(base + dir.VirtualAddress);
    void **slot = nullptr;
    for (; dll->Name; ++dll) {
        if (!dll->OriginalFirstThunk)
            continue;
        auto  *thunk = reinterpret_cast<const IMAGE_THUNK_DATA *>(base + dll->OriginalFirstThunk);
        auto **iat   = reinterpret_cast<void **>(base + dll->FirstThunk);
        for (; thunk->u1.AddressOfData; ++thunk, ++iat) {
            if (IMAGE_SNAP_BY_ORDINAL(thunk->u1.Ordinal))
                continue;
            auto *entry =
                reinterpret_cast<const IMAGE_IMPORT_BY_NAME *>(base + thunk->u1.AddressOfData);
            if (!std::strcmp(entry->Name, name)) {
                if (slot)
                    return nullptr;
                slot = iat;
            }
        }
    }
    return slot;
}
