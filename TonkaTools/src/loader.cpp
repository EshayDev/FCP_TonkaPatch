#include <Windows.h>
#include "loader.hpp"
#include "archive.hpp"
#include "merge.hpp"
#include "logger.hpp"
#include "packs.hpp"

#include <charconv>
#include <format>
#include <stdexcept>

namespace tonka {
namespace {
namespace fs = std::filesystem;
using Entries = std::vector<ArchiveEntry>;

void report(const std::string& text) { log::get("loader")->info("{}", text); }

std::string utf8(const fs::path& path) {
    auto bytes = path.generic_u8string();
    return {bytes.begin(), bytes.end()};
}

bool ignored(const fs::directory_entry& item) {
    const DWORD attr = GetFileAttributesW(item.path().c_str());
    return item.path().filename().native().starts_with(L".") ||
           (attr & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_REPARSE_POINT));
}

std::vector<std::string> discover(const fs::path& root) {
    std::set<std::string> ids;
    for (const auto& item : fs::directory_iterator(root)) {
        if (ignored(item)) continue;
        if (item.is_directory()) ids.insert(utf8(item.path().filename()));
        else if (!_wcsicmp(item.path().extension().c_str(), L".fat"))
            ids.insert(utf8(item.path().stem()));
        else if (!_wcsicmp(item.path().extension().c_str(), L".a3") ||
                 !_wcsicmp(item.path().extension().c_str(), L".bin"))
            report("Run import_a3.py to unpack " + utf8(item.path().filename()));
    }
    return {ids.begin(), ids.end()};
}

// Unpacked archives may have only a hash instead of the original game path.
uint64_t asset_id(const std::string& relative) {
    if (relative.starts_with("__UNKNOWN/") || relative.starts_with("__unknown/")) {
        const auto digits = relative.substr(10, 16);
        uint64_t value{};
        const auto end = digits.data() + digits.size();
        const auto parsed = std::from_chars(digits.data(), end, value, 16);
        if (digits.size() != 16 || parsed.ec != std::errc{} || parsed.ptr != end ||
            (relative.size() > 26 && relative[26] != '.'))
            throw std::runtime_error("Invalid raw asset ID: " + relative);
        return value;
    }
    return pathHash(relative);
}

Entries collect(const fs::path& root, const packs::Pack& pack, std::vector<fs::path>& inputs) {
    const auto name = fs::path(std::u8string(pack.id.begin(), pack.id.end()));
    const auto dir = root / name;
    const bool folder = fs::is_directory(dir);
    auto fat = folder ? dir / name : dir;
    fat += ".fat";
    auto dat = fs::path(fat).replace_extension(".dat");
    if (!folder || fs::exists(fat) || fs::exists(dat)) {
        auto entries = readArchive(fat);
        inputs.push_back(fat);
        inputs.push_back(dat);
        return entries;
    }

    std::vector<fs::path> files;
    for (fs::recursive_directory_iterator it(dir), end; it != end; ++it) {
        if (ignored(*it)) { it.disable_recursion_pending(); continue; }
        if (!it->is_regular_file()) continue;
        const auto& file = it->path();
        if (file.parent_path() == dir && !_wcsicmp(file.filename().c_str(), L"pack.ini")) continue;
        files.push_back(file);
    }
    std::ranges::sort(files);
    Entries entries;
    std::set<uint64_t> seen;
    for (const auto& file : files) {
        const auto relative = utf8(file.lexically_relative(dir));
        const auto hash = asset_id(relative);
        if (!seen.insert(hash).second) throw std::runtime_error("Duplicate asset: " + relative);
        entries.push_back(looseEntry(hash, file));
    }
    inputs.insert(inputs.end(), files.begin(), files.end());
    return entries;
}

std::string snapshot(const std::vector<fs::path>& inputs) {
    std::string result = "FCP_TonkaTools v2\n";
    for (const auto& file : inputs)
        result += std::format("{} {} {}\n", fs::file_size(file),
            fs::last_write_time(file).time_since_epoch().count(), utf8(file));
    return result;
}

constexpr auto indexName = L"patch.fat";
constexpr auto dataName = L"patch.dat";

std::string manifest(const fs::path& dir, const std::string& signature) {
    return std::format("{} {}\n{}", fs::file_size(dir / indexName), fs::file_size(dir / dataName), signature);
}

// Only touch our generated files, never remove arbitrary pack contents.
void clear_slot(const fs::path& dir) {
    if (!fs::exists(dir)) return;
    if (GetFileAttributesW(dir.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT)
        throw std::runtime_error("Unexpected cache link");
    // The manifest is both the commit record and the reader lock. Never
    // touch either archive file if another process still holds this record.
    for (auto file : {L"inputs.txt", indexName, dataName, L"merged.tmp", L"fcb.log"}) fs::remove(dir / file);
}

fs::path publish(const fs::path& cache, const std::vector<fs::path>& inputs,
                 const fs::path& base, const Entries& replacements, const MergePlan& merge, bool pinForProcess) {
    fs::create_directories(cache);
    if (GetFileAttributesW(cache.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT)
        throw std::runtime_error("Unexpected cache link");
    struct Lock {
        HANDLE file;
        ~Lock() { if (file != INVALID_HANDLE_VALUE) CloseHandle(file); }
    } lock{CreateFileW((cache / "build.lock").c_str(), GENERIC_WRITE, 0, nullptr,
                       OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (lock.file == INVALID_HANDLE_VALUE) throw std::runtime_error("Cache busy or read-only");

    const auto fingerprint = [&] { return snapshot(inputs); };
    const auto signature = fingerprint();
    // Alternate fixed slots, not directory renames. A directory handle
    // without FILE_SHARE_DELETE must not prevent publishing a finished pair.
    const auto pin = [&](const fs::path& dir) {
        if (!pinForProcess) return;
        // Held until process exit. Acquire before releasing build.lock.
        if (CreateFileW((dir / "inputs.txt").c_str(), GENERIC_READ, FILE_SHARE_READ,
                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr) == INVALID_HANDLE_VALUE)
            throw std::runtime_error("Cannot pin archive cache");
    };
    auto current = cache / "active";
    auto next = cache / "building";
    for (const auto& dir : {current, next})
        if (fs::exists(dir) && (GetFileAttributesW(dir.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT))
            throw std::runtime_error("Unexpected cache link");
    if (fs::exists(next / "inputs.txt") && (!fs::exists(current / "inputs.txt") ||
        fs::last_write_time(next / "inputs.txt") > fs::last_write_time(current / "inputs.txt")))
        std::swap(current, next);
    if (fs::is_regular_file(current / indexName) && fs::is_regular_file(current / dataName)) {
        std::ifstream file(current / "inputs.txt", std::ios::binary);
        const std::string saved{std::istreambuf_iterator<char>(file), {}};
        file.close();
        if (saved == manifest(current, signature)) {
            bool valid = false;
            try {
                (void)readArchive(current / indexName);
                valid = true;
            } catch (const std::exception&) {
                report("patch: invalid cached index; rebuilding");
            }
            if (valid) {
                pin(current);
                report("patch: cache hit");
                if (!merge.recipes.empty()) {
                    std::ifstream diagnostics(current / "fcb.log");
                    for (std::string line; std::getline(diagnostics,line); ) {
                        if (line.starts_with("FCB:")) log::get("loader")->error("{}",line);
                        else report(line);
                    }
                }
                return current;
            }
        }
    }
    clear_slot(next);
    fs::create_directory(next);
    auto entries = readArchive(base);
    report(std::format("patch: building cache ({} installed, {} pack entries)", entries.size(), replacements.size()));
    entries.insert(entries.end(), replacements.begin(), replacements.end());
    const auto spool = next / "merged.tmp";
    const auto before = entries.size();
    merge.apply(spool, entries);
    if (entries.size() != before) report(std::format("FCB: merged {} files", entries.size() - before));
    if (!merge.recipes.empty() && entries.size() == before && replacements.empty()) {
        fs::remove(spool);
        report("No applicable FCB edits; keeping installed archives");
        return {};
    }
    writeArchive(next / indexName, entries);
    if (!merge.recipes.empty()) fs::remove(spool);
    if (fingerprint() != signature)
        throw std::runtime_error("Inputs changed while building");
    std::ofstream out;
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out.open(next / "inputs.txt", std::ios::binary);
    out << manifest(next, signature);
    out.close();
    pin(next);
    try { clear_slot(current); } catch (const fs::filesystem_error&) { report("Previous cache still in use"); }
    return next;
}
} // namespace

std::filesystem::path prepare(const fs::path& game, const fs::path& ini, bool pinForProcess) {
    mINI::INIStructure config;
    if (!mINI::INIFile(ini.string()).read(config)) throw std::runtime_error("Cannot read FCP_TonkaTools.ini");
    const auto enabled = hooks::default_parser<bool>{};
    if (enabled(config.get("Logging").get("Enabled")))
        log::init(fs::path(ini).replace_extension(".log").string());
    report("FCP_TonkaTools loaded");
    const auto loader = config.get("Loader");
    const auto folder = loader.get("Folder");
    const auto data = game / "data_win32";
    const auto root = folder.empty() ? data / "TonkaTools" : (game / fs::path(folder)).lexically_normal();
    fs::create_directories(root);
    if (fs::equivalent(root, data) || fs::equivalent(root, game))
        throw std::runtime_error("Use a separate pack folder");
    const auto order = packs::arrange(ini, root, discover(root), config, enabled(loader.get("AutoLoad")), report);
    report(std::format("folder {}, packs {}", utf8(root), order.size()));
    std::vector<fs::path> inputs;
    std::map<uint64_t, std::string> owners;
    std::map<std::pair<std::string,std::string>,size_t> conflicts;
    Entries replacements;
    MergePlan merge;
    size_t priority = 0;
    for (const auto& pack : order) {
        if (!pack.dependency.empty() && std::ranges::none_of(order, [&](const auto& other) {
                return other.id == pack.dependency && other.id != pack.id;
            })) {
            log::get("loader")->warn("{} skipped: enable {} first", pack.id, pack.dependency);
            continue;
        }
        report(std::format("priority {}: {}", ++priority, pack.id));
        Entries assets;
        try {
            if (!pack.provider.empty() || !pack.asis.empty())
                throw std::runtime_error("Native providers are not data packs");
            assets = collect(root, pack, inputs);
            auto file = packs::manifest(root,pack.id);
            if (file.filename() == "pack.ini") {
                file.replace_filename(".tonka-fcb");
                if (fs::is_regular_file(file)) {
                    inputs.push_back(file);
                    merge.recipes.push_back({file,pack.id,priority});
                }
            }
        } catch (const std::exception& e) {
            log::get("loader")->error("{} skipped: {}", pack.id, e.what());
            continue;
        }
        for (auto& asset : assets) {
            const auto [it, won] = owners.emplace(asset.hash, pack.id);
            if (won) {
                merge.wholeFiles.emplace(asset.hash,priority);
                replacements.push_back(std::move(asset));
            }
            else {
                ++conflicts[{it->second, pack.id}];
                log::get("loader")->debug("Conflict {:016x}: {} wins over {}", asset.hash, it->second, pack.id);
            }
        }
    }
    for (const auto& [pair, count] : conflicts)
        report(std::format("Conflict: {} wins over {} ({} shared {}).", pair.first, pair.second,
                           count, count == 1 ? "file" : "files"));
    if (replacements.empty() && merge.recipes.empty()) {
        report("No active mod packs. Using the installed archives.");
        return {};
    }
    const auto base = data / indexName;
    if (!fs::is_regular_file(base) || !fs::is_regular_file(data / dataName))
        throw std::runtime_error("Incomplete installed patch archive");
    inputs.push_back(base);
    inputs.push_back(data / dataName);
    merge.addSources(data,inputs);
    return publish(fs::path(ini).replace_extension(".cache.d"), inputs, base, replacements, merge, pinForProcess);
}
} // namespace tonka
