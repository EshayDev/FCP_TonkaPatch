#include <Windows.h>
#include "archive.hpp"
#include "fcb.hpp"
#include "ndb.hpp"
#include "loader.hpp"
#include <fstream>
#include <iostream>
#include <set>
#include <stdexcept>
#include <algorithm>

namespace fs = std::filesystem;
using namespace tonka;

static void check(bool good, const char* label) {
    if (!good) throw std::runtime_error(label);
}
static void put(const fs::path& p, std::string_view value) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f.exceptions(std::ios::badbit | std::ios::failbit);
    f << value;
}
static std::string get(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}
static std::string asset(const fs::path& dir, uint64_t id) {
    auto entries = readArchive(dir / "patch.fat");
    auto it = std::ranges::find(entries, id, &ArchiveEntry::hash);
    check(it != entries.end(), "missing asset");
    std::ifstream in(it->source, std::ios::binary);
    in.seekg(it->offset);
    std::string data(it->storedSize, '\0');
    check(bool(in.read(data.data(), it->storedSize)), "short read");
    return data;
}

static void checkMerge(const fs::path& game) {
    const std::vector<uint8_t> database{0,0,7,1,1,0,2,1,0,0,3,5,'R',0,0,'A',0,'1',0};
    auto node = ndb::decode(database);
    check(ndb::encode(node) == database, "NDB round trip");
    node.fields.at(0).data = {'2','5'};
    check(ndb::decode(ndb::encode(node)).fields.at(0).data == node.fields.at(0).data, "NDB string resize");

    auto data = game / "data_win32";
    fs::create_directories(data);
    writeArchive(data / "patch.fat", std::vector<ArchiveEntry>{});
    auto packs = data / "TonkaTools";
    auto ini = game / "bin/FCP_TonkaTools.ini";
    const auto id = pathHash("test.fcb");
    const auto bytes = fcb::encode({1, {}, {{2, {{3,{1}}}, {}}, {2, {{3,{2}}}, {}}}});
    put(packs / "base/test.fcb", {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
    put(packs / "first/.tonka-fcb",
        "TTFCB1\ntest.fcb\t00000001/00000002:00000003=02\t00000004\tAA\n"
        "test.fcb\t00000001/00000002#0\t-\t\n"
        "test.fcb\t00000001/00000006@1\t+\t\n"
        "test.fcb\t00000001/00000006@1\t00000007\t77\n");
    put(packs / "second/.tonka-fcb",
        "TTFCB1\ntest.fcb\t00000001/00000002#1\t00000004\tBB\n"
        "test.fcb\t00000001/00000002#1\t00000005\tCC\n");
    put(packs / "broken/.tonka-fcb",
        "TTFCB1\ntest.fcb\t00000001\t00000009\tDD\ntest.fcb\tFFFFFFFF\t00000003\t00\n");
    auto run = [&](std::string order) {
        put(ini, "[Logging]\nEnabled=true\n[Loader]\nAutoLoad=false\n[Broken]\nEnabled=true\n" + order);
        auto result = asset(prepare(game,ini),id);
        return fcb::decode({reinterpret_cast<const uint8_t*>(result.data()),result.size()});
    };
    std::string first = "[First]\nEnabled=true\n", second = "[Second]\nEnabled=true\n", base = "[Base]\nEnabled=true\n";
    auto merged = run(first + second + base);
    check(merged.fields.empty(), "no partial edits from broken selector");
    const auto& a = merged.children.at(0).fields;
    check(a.size() == 3 && a.at(0).data.at(0) == 2 && a.at(1).data.at(0) == 0xaa &&
          a.at(2).data.at(0) == 0xcc, "field priority, stable sibling indices and independent edits");
    check(merged.children.size() == 2 && merged.children.at(1).hash == 6 &&
          merged.children.at(1).fields.at(0).data.at(0) == 0x77, "template insertion");
    check(run(second + first + base).children.at(0).fields.at(1).data.at(0) == 0xbb, "reordered fields");
    check(run(base + first + second).children.at(1).fields.size() == 1, "whole file wins");
    check(run("[First]\nEnabled=false\n" + second + base).children.at(1).fields.size() == 3, "disabled recipe");

    constexpr auto input = "actionmaps/hidinputmap.xml";
    put(packs / "base" / input, "<Root>\r\n<!--stock-->\r\n</Root>");
    put(packs / "keys/pack.ini", "[Pack]\nRequires=translations\n");
    put(packs / "translations/strings.bin", "example");
    put(packs / "keys/.tonka-fcb",
        "TTFCB1\nactionmaps/hidinputmap.xml\tRoot\tAPPEND\t3C42696E64696E6720696E7075743D224122202F3E\n"
        "test.fcb\t00000001/00000007@1\t+\t\n");
    put(packs / "keys2/.tonka-fcb",
        "TTFCB1\nactionmaps/hidinputmap.xml\tRoot\tAPPEND\t3C42696E64696E6720696E7075743D224222202F3E\n");
    const std::string keys = "[Keys]\nEnabled=true\n[Keys2]\nEnabled=true\n";
    check(run(keys + base).children.size() == 2, "skip script without dependency");
    check(run(keys + base + "[Translations]\nEnabled=true\n").children.size() == 3,
          "enable script independently of dependency priority");
    check(asset(prepare(game,ini),pathHash(input)) ==
          "<Root>\r\n<!--stock-->\r\n    <Binding input=\"A\" />\r\n    <Binding input=\"B\" />\r\n</Root>",
          "merge input bindings without replacing stock");
}

static bool probe(const wchar_t* fat, const char* dat, DWORD indexSize, DWORD dataSize) {
    WIN32_FIND_DATAA found{};
    auto search = FindFirstFileA(dat, &found);
    if (search == INVALID_HANDLE_VALUE) return false;
    FindClose(search);
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (found.nFileSizeLow != dataSize ||
        GetFileAttributesA(dat) == INVALID_FILE_ATTRIBUTES ||
        GetFileAttributesW(fat) == INVALID_FILE_ATTRIBUTES ||
        !GetFileAttributesExW(fat, GetFileExInfoStandard, &info) ||
        info.nFileSizeLow != indexSize) return false;
    HANDLE a = CreateFileA(dat, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    HANDLE w = CreateFileW(fat, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    bool ok = a != INVALID_HANDLE_VALUE && w != INVALID_HANDLE_VALUE &&
              GetFileSize(a, nullptr) == dataSize && GetFileSize(w, nullptr) == indexSize;
    if (a != INVALID_HANDLE_VALUE) CloseHandle(a);
    if (w != INVALID_HANDLE_VALUE) CloseHandle(w);
    return ok;
}

int main(int argc, char** argv) try {
    // Optional integration check: use a separate test INI and cache outside the game.
    if (argc == 4 && std::string_view(argv[1]) == "--verify") {
        const auto game = fs::absolute(argv[2]);
        const auto ini = fs::absolute(argv[3]);
        const auto cache = prepare(game, ini);
        check(!cache.empty(), "no active packs");
        const auto entries = readArchive(cache / "patch.fat");
        std::set<uint64_t> ids;
        for (const auto& entry : entries) ids.insert(entry.hash);
        for (const auto& entry : readArchive(game / "data_win32/patch.fat"))
            check(ids.contains(entry.hash), "missing installed asset");
        check(!get(cache / "fcb.log").contains("FCB:"), "failed recipe");
        check(prepare(game, ini) == cache, "cache reuse");
        std::cout << entries.size() << " entries in " << cache << '\n';
        return 0;
    }
    if (argc != 2) return 2;
    auto source = fs::absolute(argv[1]);
    const auto game = source.parent_path() / std::to_string(GetCurrentProcessId());
    check(fs::create_directory(game), "isolated fixture");
    auto bin = game / "bin";
    auto data = game / "data_win32";
    auto root = data / "TonkaTools";
    auto ini = bin / "FCP_TonkaTools.ini";
    auto plugin = bin / source.filename();
    fs::create_directories(bin);
    fs::create_directories(root);
    fs::copy_file(source, plugin);
    fs::copy_file(source.parent_path() / ini.filename(), ini);
    auto id = pathHash("soundbinary/0019b827.spk");
    auto base = pathHash("ui/base");
    check(id == 0x6e72969ccb50a710 && id == pathHash("SOUNDBINARY\\0019B827.SPK"), "FCP path hash");
    put(game / "source", "preserved");
    writeArchive(data / "patch.fat", std::vector{looseEntry(base, game / "source")});
    check(prepare(game, ini).empty(), "empty catalog");
    // Preserve compressed records verbatim, even at unaligned offsets.
    put(game / "packed", "xcompressed");
    const ArchiveEntry packed{base, game / "packed", 1, 10, 50, 2};
    writeArchive(game / "packed.fat", std::vector{packed});
    auto record = readArchive(game / "packed.fat").at(0);
    check(record.compression == 2 && record.size == 50 && record.storedSize == 10 &&
          get(game / "packed.dat") == "compressed", "Primal compressed record");
    put(root / "music/pack.ini", "[Pack]\nName=Loading Music\nBefore=archive\n");
    put(root / "music/soundbinary/0019b827.spk", "loose");
    put(game / "source", "archived");
    writeArchive(root / "archive.fat", std::vector{looseEntry(id, game / "source")});
    auto building = bin / "FCP_TonkaTools.cache.d/building";
    fs::create_directories(building);
    auto held = CreateFileW(building.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    check(held != INVALID_HANDLE_VALUE, "hold directory without delete sharing");
    auto cache = prepare(game, ini);
    CloseHandle(held);
    check(cache.parent_path() == bin / "FCP_TonkaTools.cache.d" &&
          !fs::exists(root / "FCP_TonkaTools.cache.d"), "cache beside the INI, not among packs");
    check(asset(cache, id) == "loose" && asset(cache, base) == "preserved", "hint and preservation");
    check(get(ini).find("[Loading Music]") < get(ini).find("[Archive]"), "discovery order");
    check(get(bin / "FCP_TonkaTools.log").contains("Conflict: music wins over archive"), "conflict log");
    auto stamp = fs::last_write_time(cache / "patch.dat");
    check(prepare(game, ini) == cache && fs::last_write_time(cache / "patch.dat") == stamp, "cache hit");
    HANDLE reader = CreateFileW((cache / "inputs.txt").c_str(), GENERIC_READ, FILE_SHARE_READ,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    check(reader != INVALID_HANDLE_VALUE, "pin original cache");
    put(root / "music/soundbinary/0019b827.spk", "updated");
    check(asset(prepare(game, ini), id) == "updated", "loose change");
    check(asset(cache, id) == "loose", "concurrent reader retains old pair");
    CloseHandle(reader);
    std::string config = "[Logging]\nEnabled=true\n[Loader]\nAutoLoad=false\n";
    put(ini, config + "[Archive]\nEnabled=true\n[Loading Music]\nEnabled=true\n");
    check(asset(prepare(game, ini), id) == "archived", "manual order");
    put(ini, config + "[Archive]\nEnabled=false\n[Loading Music]\nEnabled=true\n");
    cache = prepare(game, ini);
    check(asset(cache, id) == "updated", "disable");
    fs::resize_file(cache / "patch.dat", 0);
    cache = prepare(game, ini);
    check(asset(cache, id) == "updated", "truncated cache");
    put(cache / "patch.fat", std::string(72, '\0'));
    check(asset(prepare(game, ini), id) == "updated", "damaged cache index");
    fs::rename(data / "patch.dat", game / "saved.dat");
    bool rejected = false;
    try { (void)prepare(game, ini); }
    catch (const std::runtime_error&) { rejected = true; }
    check(rejected, "incomplete installed pair must not be replaced");
    fs::rename(game / "saved.dat", data / "patch.dat");
    put(ini, config + "[Archive]\nEnabled=false\n[Loading Music]\nEnabled=false\n");
    check(prepare(game, ini).empty(), "disabled all");
    put(ini, config + "[Loading Music]\nEnabled=true\n");
    fs::current_path(bin);
    auto asi = LoadLibraryW(plugin.c_str());
    check(asi, "load test modules");
    auto initialize = reinterpret_cast<void(*)()>(GetProcAddress(asi,"InitializeASI"));
    check(initialize, "exports");
    initialize();
    initialize();
    check(probe(L"..\\data_win32\\PATCH.FAT", "../data_win32/patch.dat", 72, 16), "virtual pair");
    // The statically linked CRT shares the test executable's redirected imports.
    // Open via the original system export to check the underlying file.
    auto stockOpen = reinterpret_cast<decltype(&CreateFileW)>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "CreateFileW"));
    check(stockOpen != nullptr, "system file export");
    HANDLE stock = stockOpen((data / "patch.dat").c_str(), GENERIC_READ, FILE_SHARE_READ,
                             nullptr, OPEN_EXISTING, 0, nullptr);
    char bytes[16]{};
    DWORD count{};
    check(stock != INVALID_HANDLE_VALUE && ReadFile(stock, bytes, sizeof(bytes), &count, nullptr)
          && std::string_view(bytes, count) == "preserved", "installed DAT untouched");
    CloseHandle(stock);
    put(bin / "patch.fat", "x");
    put(bin / "patch.dat", "y");
    check(probe(L"patch.fat","patch.dat",1,1), "unrelated basename");
    checkMerge(game / "merge");
    std::cout << "Discovery, FCB merges, conflicts, cache and FCPrimal routing passed\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
