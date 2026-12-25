#pragma once

#include <cstdint>

#include <filesystem>
#include <span>
#include <string_view>
#include <vector>

namespace tonka {
    struct ArchiveEntry {
        std::uint64_t         hash;
        std::filesystem::path source; // DAT or loose file, not the index.
        std::uint64_t         offset;
        std::uint32_t         storedSize;
        std::uint32_t         size; // Logical byte count, including for uncompressed files.
        std::uint32_t         compression; // 0 = raw, 2 = Primal LZ4. Archive copies preserve stored bytes.
    };

    std::uint64_t             pathHash(std::string_view gamePath);
    std::vector<ArchiveEntry> readArchive(const std::filesystem::path &fat);
    ArchiveEntry              looseEntry(std::uint64_t hash, const std::filesystem::path &file);

    // Pass installed entries first, then overrides in load order. Last hash wins.
    // Both output paths must be new. Publish the staging directory only after success.
    void writeArchive(const std::filesystem::path &fat, std::span<const ArchiveEntry> entries);
} // namespace tonka
