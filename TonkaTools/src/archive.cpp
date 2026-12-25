#include "archive.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <map>
#include <stdexcept>

namespace tonka {
    namespace {
        namespace fs                     = std::filesystem;
        using Word                       = std::uint32_t;
        using Record                     = std::array<Word, 5>;
        constexpr Word          magic    = 0x46415432; // "2TAF", little-endian Windows.
        constexpr Word          flagsFCP = 0x401;
        constexpr Word          sizeMask = 0x3fffffff;
        constexpr std::uint64_t datLimit = 1ULL << 34;

        fs::path dataPath(fs::path fat) {
            return fat.replace_extension(".dat");
        }

        template<size_t N>
        std::array<Word, N> readWords(std::istream &input) {
            std::array<Word, N> words;
            input.read(reinterpret_cast<char *>(words.data()), N * sizeof(Word));
            return words;
        }

        template<size_t N>
        void writeWords(std::ostream &output, const std::array<Word, N> &words) {
            output.write(reinterpret_cast<const char *>(words.data()), N * sizeof(Word));
        }

        void validate(const ArchiveEntry &entry) {
            if (entry.size > sizeMask || entry.storedSize > sizeMask ||
                (entry.compression != 0 && entry.compression != 2) ||
                (!entry.compression && entry.size != entry.storedSize) ||
                entry.offset >= datLimit || entry.storedSize > datLimit - entry.offset)
                throw std::runtime_error("Invalid Primal archive entry");
        }
    } // namespace

    std::uint64_t pathHash(std::string_view gamePath) {
        // Dunia's reflected CRC-64 uses a zero seed and no final complement.
        std::uint64_t hash = 0;
        for (unsigned char ch : gamePath) {
            if (ch == '/')
                ch = '\\';
            if (ch >= 'A' && ch <= 'Z')
                ch += 'a' - 'A';
            hash ^= ch;
            for (int bit = 0; bit < 8; ++bit)
                hash = (hash >> 1) ^ ((hash & 1) ? 0xd800000000000000ULL : 0);
        }
        return hash;
    }

    std::vector<ArchiveEntry> readArchive(const fs::path &fat) {
        const auto    dat    = dataPath(fat);
        std::ifstream input(fat, std::ios::binary);
        input.exceptions(std::ios::failbit | std::ios::badbit);
        const auto [signature, version, flags, grouped, groups, count] = readWords<6>(input);
        const auto total = std::uint64_t(count) + grouped;
        if (signature != magic || version != 9 || (flags != flagsFCP && flags != 0) ||
            fs::file_size(fat) != 32 + total * 20 + std::uint64_t(groups) * 4)
            throw std::runtime_error("Invalid or unsupported Primal FAT v9 index");

        // Empty language indexes shipped with some DLC have no companion DAT.
        const auto length = total ? fs::file_size(dat) : 0;
        std::vector<ArchiveEntry> entries;
        entries.reserve(total);
        auto readTable = [&](Word n) {
            for (Word i = 0; i < n; ++i) {
                const auto [high, low, meta, location, packed] = readWords<5>(input);
                // The low two offset bits are stored above the 30-bit stored size.
                const auto   offset      = (std::uint64_t(location) << 2) | (packed >> 30);
                const Word   stored      = packed & sizeMask;
                const Word   compression = meta & 3;
                ArchiveEntry entry {(std::uint64_t(high) << 32) | low,
                                    dat,
                                    offset,
                                    stored,
                                    compression ? meta >> 2 : stored,
                                    compression};
                validate(entry);
                if (offset + stored > length)
                    throw std::runtime_error("FAT entry extends beyond the DAT file");
                entries.push_back(std::move(entry));
            }
        };
        readTable(count);
        if (readWords<2>(input) != std::array<Word, 2> {})
            throw std::runtime_error("Unsupported Primal FAT extension");
        // Grouped FAT v9 indexes append counted tables after the main table.
        for (Word i = 0; i < groups; ++i) {
            const auto n = readWords<1>(input)[0];
            if (n > total - entries.size())
                throw std::runtime_error("Invalid Primal FAT group size");
            readTable(n);
        }
        if (entries.size() != total)
            throw std::runtime_error("Incomplete Primal FAT groups");
        return entries;
    }

    ArchiveEntry looseEntry(std::uint64_t hash, const fs::path &file) {
        const auto length = fs::file_size(file);
        if (length > sizeMask)
            throw std::runtime_error("Loose file exceeds Primal's 30-bit size limit");
        const auto size = static_cast<Word>(length);
        return {hash, file, 0, size, size, 0};
    }

    void writeArchive(const fs::path &fat, std::span<const ArchiveEntry> entries) {
        std::map<std::uint64_t, const ArchiveEntry *> selected;
        for (const auto &entry : entries)
            selected[entry.hash] = &entry;
        if (selected.size() > UINT32_MAX)
            throw std::runtime_error("Too many Primal archive entries");

        const auto    dat = dataPath(fat);
        std::ofstream index, data;
        index.exceptions(std::ios::badbit | std::ios::failbit);
        data.exceptions(std::ios::badbit | std::ios::failbit);
        constexpr auto mode = std::ios::binary | std::ios::noreplace;
        data.open(dat, mode);
        bool createdIndex = false;
        try {
            index.open(fat, mode);
            createdIndex = true;
            writeWords(
                index,
                std::array<Word, 6> {magic, 9, flagsFCP, 0, 0, static_cast<Word>(selected.size())});
            std::ifstream input;
            input.exceptions(std::ios::badbit | std::ios::failbit);
            fs::path          source;
            std::vector<char> buffer(1024 * 1024);
            std::uint64_t     offset = 0;
            for (const auto &[hash, entry] : selected) {
                validate(*entry);
                if (offset >= datLimit || entry->storedSize > datLimit - offset)
                    throw std::runtime_error("Primal DAT exceeds the 34-bit offset limit");
                if (!input.is_open() || source != entry->source) {
                    if (input.is_open())
                        input.close();
                    source = entry->source;
                    input.open(source, std::ios::binary);
                }
                input.seekg(static_cast<std::streamoff>(entry->offset));
                for (Word left = entry->storedSize; left;) {
                    const Word bytes = std::min(left, static_cast<Word>(buffer.size()));
                    input.read(buffer.data(), bytes);
                    data.write(buffer.data(), bytes);
                    left -= bytes;
                }
                // Uncompressed records have a zero metadata word, not a second length.
                const Word meta = entry->compression ? (entry->size << 2) | entry->compression : 0;
                writeWords(index,
                           Record {static_cast<Word>(hash >> 32),
                                   static_cast<Word>(hash),
                                   meta,
                                   static_cast<Word>(offset >> 2),
                                   entry->storedSize | (static_cast<Word>(offset) << 30)});
                offset += entry->storedSize;
            }
            writeWords(index, std::array<Word, 2> {});
            data.close();
            index.close();
        } catch (...) {
            index.exceptions(std::ios::goodbit);
            data.exceptions(std::ios::goodbit);
            index.close();
            data.close();
            std::error_code ignored;
            if (createdIndex)
                fs::remove(fat, ignored);
            fs::remove(dat, ignored);
            throw;
        }
    }
} // namespace tonka
