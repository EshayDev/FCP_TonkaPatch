#include "fcb.hpp"

#include <cstring>

#include <bit>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace fcb {
    namespace {
        using Byte  = std::uint8_t;
        using Word  = std::uint32_t;
        using Bytes = std::span<const Byte>;
        static_assert(std::endian::native == std::endian::little);
        constexpr Word   magic     = 0x4643626e; // nbCF
        constexpr Word   version   = 2;
        constexpr Byte   reference = 0xfe;
        constexpr Byte   extended  = 0xff;
        constexpr size_t maxDepth  = 128;

        // Bound the expanded tree, not just the input: references can multiply whole subtrees.
        struct Budget {
            size_t left = 512 * 1024 * 1024;

            void charge(size_t bytes) {
                if (bytes > left)
                    throw std::runtime_error("FCB tree too large");
                left -= bytes;
            }

            void node(const Node &value, size_t depth) {
                if (depth > maxDepth)
                    throw std::runtime_error("FCB tree too deep");
                charge(value.children.size() * sizeof(Node));
                charge(value.fields.size() * sizeof(Field));
                for (const auto &field : value.fields)
                    charge(field.data.size());
                for (const auto &child : value.children)
                    node(child, depth + 1);
            }
        };

        struct Reader {
            explicit Reader(Bytes bytes) : input(bytes) {}

            Bytes                             input;
            size_t                            pos = 0;
            Budget                            budget;
            std::vector<const Node *>         nodes;
            std::unordered_map<size_t, Bytes> literals;
            size_t                            links  = 0;
            size_t                            fields = 0;

            Bytes take(size_t size) {
                if (size > input.size() - pos)
                    throw std::runtime_error("Truncated FCB");
                auto bytes = input.subspan(pos, size);
                pos += size;
                return bytes;
            }

            Word word() {
                Word value;
                std::memcpy(&value, take(sizeof(value)).data(), sizeof(value));
                return value;
            }

            Word count(Byte tag) {
                if (tag == reference)
                    throw std::runtime_error("Unexpected FCB reference");
                return tag == extended ? word() : tag;
            }

            Bytes payload() {
                const auto start = pos;
                const auto tag   = take(1).front();
                if (tag == reference) {
                    // Distances are measured between length tags, not payload starts.
                    const auto distance = word();
                    if (distance <= start) {
                        const auto it = literals.find(start - distance);
                        if (it != literals.end())
                            return it->second;
                    }
                    throw std::runtime_error("Invalid FCB field reference");
                }
                const auto bytes = take(count(tag));
                literals.emplace(start, bytes);
                return bytes;
            }

            void node(Node &out, size_t depth) {
                if (depth > maxDepth)
                    throw std::runtime_error("FCB tree too deep");
                const auto tag = take(1).front();
                if (tag == reference) {
                    const auto index = word();
                    if (index >= nodes.size() || !nodes[index])
                        throw std::runtime_error("Invalid FCB node reference");
                    budget.node(*nodes[index], depth);
                    out = *nodes[index];
                    return;
                }

                // Preorder indices count definitions only. Keep ancestors unavailable until
                // complete, and size child arrays once so published addresses remain stable.
                const auto index = nodes.size();
                nodes.push_back(nullptr);
                const auto children = count(tag);
                out.hash            = word();
                const auto n        = count(take(1).front());
                if (std::uint64_t(children) * 5 + std::uint64_t(n) * 5 > input.size() - pos)
                    throw std::runtime_error("Invalid FCB counts");
                links += children;
                fields += n;
                budget.charge(sizeof(Field) * n);
                budget.charge(sizeof(Node) * children);
                out.fields.reserve(n);
                for (Word i = 0; i < n; ++i) {
                    const auto hash = word();
                    const auto data = payload();
                    budget.charge(data.size());
                    out.fields.push_back({hash, {data.begin(), data.end()}});
                }
                out.children.resize(children);
                for (auto &child : out.children)
                    node(child, depth + 1);
                nodes[index] = &out;
            }
        };

        struct Writer {
            std::vector<Byte> bytes;
            Word              nodes = 0;

            void word(Word value) {
                const auto start = bytes.size();
                bytes.resize(start + sizeof(value));
                std::memcpy(bytes.data() + start, &value, sizeof(value));
            }

            void count(size_t value) {
                if (value < reference) {
                    bytes.push_back(static_cast<Byte>(value));
                } else {
                    bytes.push_back(extended);
                    word(static_cast<Word>(value));
                }
            }

            void node(const Node &value) {
                ++nodes;
                count(value.children.size());
                word(value.hash);
                count(value.fields.size());
                for (const auto &field : value.fields) {
                    word(field.hash);
                    count(field.data.size());
                    bytes.insert(bytes.end(), field.data.begin(), field.data.end());
                }
                for (const auto &child : value.children)
                    node(child);
            }
        };
    } // namespace

    Node decode(Bytes bytes) {
        Reader reader {bytes};
        if (reader.word() != magic || reader.word() != version)
            throw std::runtime_error("Invalid or unsupported FCB header");
        const auto nodes = reader.word();
        const auto count = reader.word();
        Node       root;
        reader.node(root, 0);
        // Stock Primal counts definitions and child links. Mod tools often count fields
        // instead of links, and some omit the root from the definition count.
        const auto definitions = reader.nodes.size();
        const bool stock       = definitions == nodes && reader.links == count;
        const bool mod         = (definitions == nodes || definitions - 1 == nodes) &&
                                 reader.fields == count;
        if (reader.pos != bytes.size() || (!stock && !mod))
            throw std::runtime_error("FCB size or header counts do not match");
        return root;
    }

    std::vector<Byte> encode(const Node &root) {
        // The expansion budget also keeps every serialized count within a 32-bit word.
        Budget {}.node(root, 0);
        Writer writer;
        writer.word(magic);
        writer.word(version);
        writer.word(0);
        writer.word(0);
        writer.node(root);
        // Emit literal definitions throughout: every non-root node has one incoming link.
        const Word links = writer.nodes - 1;
        std::memcpy(writer.bytes.data() + 8, &writer.nodes, sizeof(Word));
        std::memcpy(writer.bytes.data() + 12, &links, sizeof(Word));
        return std::move(writer.bytes);
    }
} // namespace fcb
