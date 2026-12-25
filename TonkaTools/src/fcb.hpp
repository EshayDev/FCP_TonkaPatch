#pragma once

#include <cstdint>

#include <span>
#include <vector>

namespace fcb {
    struct Field {
        std::uint32_t             hash;
        std::vector<std::uint8_t> data;
    };

    struct Node {
        std::uint32_t      hash;
        std::vector<Field> fields;
        std::vector<Node>  children;
    };

    // References expand to independent values so edits affect only the selected branch.
    Node                      decode(std::span<const std::uint8_t> bytes);
    std::vector<std::uint8_t> encode(const Node &root);
} // namespace fcb
