#include "ndb.hpp"

#include <algorithm>
#include <stdexcept>
#include <string_view>
#include <unordered_map>

namespace ndb {
    namespace {
        using Bytes = std::vector<std::uint8_t>;
        using Word = std::uint32_t;
        using Text = std::string_view;
        using Names = std::unordered_map<Word, Text>;

        void require(bool ok) {
            if (!ok)
                throw std::runtime_error("Malformed or unsupported Primal NDB");
        }

        // Match a3_ndb.name_id. Zero is reserved for the root name dictionary:
        // NDB stores literal names, while the shared merger addresses hashes.
        Word remember(Names &names, Text name) {
            Word id = 2166136261u;
            for (unsigned char c : name) {
                if (c >= 'A' && c <= 'Z')
                    c += 'a' - 'A';
                id = (id ^ c) * 16777619u;
            }
            auto [it, added] = names.emplace(id, name);
            require(id && !name.empty() && (added || it->second == name));
            return id;
        }

        struct Reader {
            std::span<const std::uint8_t> data;
            Text strings;
            Names names;
            Word nodes = 0, fields = 0;

            Word number() {
                require(!data.empty());
                Word value = data.front();
                data = data.subspan(1);
                if (value == 255) {
                    require(data.size() >= 4);
                    value = 0;
                    for (unsigned i = 0; i < 4; ++i)
                        value |= Word(data[i]) << (8 * i);
                    data = data.subspan(4);
                }
                return value;
            }

            Text string() {
                auto offset = number();
                require(offset < strings.size() && (!offset || strings[offset - 1] == 0));
                auto end = strings.find('\0', offset);
                require(end != Text::npos);
                return strings.substr(offset, end - offset);
            }

            fcb::Node read(unsigned depth) {
                require(depth < 128 && nodes);
                --nodes;
                fcb::Node node{remember(names, string()), {}, {}};
                require(string().empty()); // Only attribute-based databases.
                auto attributes = number();
                auto children = number();
                require(attributes <= fields && children <= nodes);
                fields -= attributes;
                for (Word i = 0; i < attributes; ++i) {
                    require(number() == 0);
                    auto key = remember(names, string());
                    auto value = string();
                    node.fields.push_back({key, Bytes(value.begin(), value.end())});
                }
                for (Word i = 0; i < children; ++i)
                    node.children.push_back(read(depth + 1));
                return node;
            }
        };

        void put(Bytes &out, size_t value) {
            require(value <= UINT32_MAX);
            if (value < 255) {
                out.push_back(static_cast<std::uint8_t>(value));
                return;
            }
            out.push_back(255);
            for (unsigned i = 0; i < 4; ++i)
                out.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
        }

        Text text(const Bytes &bytes) {
            return bytes.empty() ? Text{} : Text(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        }

        struct Writer {
            Names names;
            std::unordered_map<Text, size_t> offsets;
            Bytes tree, strings;
            size_t nodes = 0, fields = 0;

            void string(Text value) {
                auto [it, added] = offsets.emplace(value, strings.size());
                if (added) {
                    require(!value.contains('\0'));
                    if (!value.empty())
                        strings.insert(strings.end(), value.begin(), value.end());
                    strings.push_back(0);
                }
                put(tree, it->second);
            }

            void write(const fcb::Node &node, unsigned depth) {
                require(depth < 128);
                ++nodes;
                string(names.at(node.hash));
                string({});
                auto count = node.fields.size() - (depth == 0);
                fields += count;
                put(tree, count);
                put(tree, node.children.size());
                for (const auto &field : node.fields) {
                    if (!field.hash) {
                        require(!depth);
                        continue;
                    }
                    put(tree, 0);
                    string(names.at(field.hash));
                    string(text(field.data));
                }
                for (const auto &child : node.children)
                    write(child, depth + 1);
            }
        };
    } // namespace

    fcb::Node decode(std::span<const std::uint8_t> bytes) {
        Reader input{bytes, {}, {}};
        require(input.number() == 0 && input.number() == 0);
        auto size = input.number();
        input.nodes = input.number();
        input.fields = input.number();
        require(size <= input.data.size());
        input.strings = Text(reinterpret_cast<const char *>(bytes.data() + bytes.size() - size), size);
        input.data = input.data.first(input.data.size() - size);
        auto root = input.read(0);
        require(!input.nodes && !input.fields && input.data.empty());
        Bytes dictionary;
        for (auto &[id, name] : input.names) {
            dictionary.insert(dictionary.end(), name.begin(), name.end());
            dictionary.push_back(0);
        }
        root.fields.push_back({0, std::move(dictionary)});
        return root;
    }

    Bytes encode(const fcb::Node &root) {
        Writer out;
        require(std::ranges::count(root.fields, 0u, &fcb::Field::hash) == 1);
        auto names = text(std::ranges::find(root.fields, 0u, &fcb::Field::hash)->data);
        while (!names.empty()) {
            auto end = names.find('\0');
            require(end != Text::npos);
            remember(out.names, names.substr(0, end));
            names.remove_prefix(end + 1);
        }
        out.write(root, 0);
        Bytes bytes{0, 0};
        put(bytes, out.strings.size());
        put(bytes, out.nodes);
        put(bytes, out.fields);
        bytes.insert(bytes.end(), out.tree.begin(), out.tree.end());
        bytes.insert(bytes.end(), out.strings.begin(), out.strings.end());
        return bytes;
    }
} // namespace ndb
