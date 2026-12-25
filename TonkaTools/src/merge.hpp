#pragma once
#include "archive.hpp"
#include <map>
#include <string>

namespace tonka {
    struct Recipe {
        std::filesystem::path file;
        std::string pack;
        size_t priority;
    };
    struct MergePlan {
        std::vector<Recipe> recipes;
        std::vector<std::filesystem::path> sources;
        std::map<uint64_t, size_t> wholeFiles;

        void addSources(const std::filesystem::path& data, std::vector<std::filesystem::path>& inputs);
        void apply(const std::filesystem::path& spool, std::vector<ArchiveEntry>& entries) const;
    };
}
