#include "merge.hpp"
#include "fcb.hpp"
#include "ndb.hpp"
#include "logger.hpp"
#include "fov.hpp"
#include <algorithm>
#include <charconv>
#include <format>
#include <fstream>
#include <optional>
#include <unordered_map>
#include <utility>

namespace tonka {
namespace {
namespace fs = std::filesystem;
using fcb::Node;
using fcb::Field;
using Bytes = std::vector<uint8_t>;
using Text = std::string_view;

void require(bool ok, Text reason) {
    if (!ok) throw std::runtime_error(std::string(reason));
}

uint32_t number(Text value, int radix = 16) {
    uint32_t result{};
    const auto end = value.data() + value.size();
    auto [ptr, ec] = std::from_chars(value.data(), end, result, radix);
    require(ec == std::errc{} && ptr == end, "Invalid recipe number");
    return result;
}

Bytes bytes(Text value) {
    require(value.size() % 2 == 0, "Odd hex payload");
    Bytes data;
    data.reserve(value.size()/2);
    for (size_t i = 0; i < value.size(); i += 2)
        data.push_back(static_cast<uint8_t>(number(value.substr(i, 2))));
    return data;
}

Text take(Text& text, char separator) {
    auto at = text.find(separator);
    require(at != text.npos, "Incomplete recipe row");
    auto front = text.substr(0, at);
    text.remove_prefix(at + 1);
    return front;
}

struct Selector {
    uint32_t hash;
    std::optional<uint32_t> index;
    std::optional<Field> key;

    explicit Selector(Text part) : hash(number(part.substr(0, 8))) {
        require(part.size() >= 8, "Short object hash");
        if (part.size() == 8) return;
        if (part[8] == '#') index = number(part.substr(9), 10);
        else {
            require(part[8] == ':' && part.size() >= 18 && part[17] == '=', "Invalid key");
            key = Field{number(part.substr(9, 8)), bytes(part.substr(18))};
        }
    }

    bool matches(const Node& node) const {
        if (node.hash != hash) return false;
        if (!key) return true;
        return std::ranges::any_of(node.fields, [&](const Field& field) {
            return field.hash == key->hash && field.data == key->data;
        });
    }
};

// Resolve every pack against the same original tree. A deletion or insertion
// must never shift a lower-priority pack's sibling index or primary key.
struct Document {
    Node root;
    std::unordered_map<uint32_t, std::vector<Node*>> byHash;
    std::unordered_map<Node*, Node*> parent;
    void index(Node& node, Node* owner = nullptr) {
        byHash[node.hash].push_back(&node);
        parent.emplace(&node, owner);
        for (auto& child : node.children) index(child, &node);
    }

    std::vector<Node*> select(Text path, bool optional = false) {
        if (path.empty()) return {&root};
        std::vector<Node*> found;
        bool first = true;
        while (!path.empty()) {
            auto part = path.contains('/') ? take(path, '/') : std::exchange(path, Text{});
            Selector match(part);
            std::vector<Node*> next;
            if (first) {
                uint32_t ordinal = 0;
                for (auto node : byHash[match.hash])
                    if (match.matches(*node) && (!match.index || ordinal++ == *match.index))
                        next.push_back(node);
                first = false;
            } else {
                for (auto node : found) {
                    uint32_t ordinal = 0;
                    for (auto& child : node->children)
                        if (match.matches(child) && (!match.index || ordinal++ == *match.index))
                            next.push_back(&child);
                }
            }
            // Some A3s omit a wrapper. Only
            // bridge it when the exact key identifies one descendant.
            if (next.empty() && match.key && !found.empty()) {
                for (auto candidate : byHash[match.hash]) {
                    if (!match.matches(*candidate)) continue;
                    for (auto a = parent.at(candidate); a; a = parent.at(a)) {
                        if (std::ranges::find(found, a) == found.end()) continue;
                        require(next.empty(), "Ambiguous nested key");
                        next.push_back(candidate);
                        break;
                    }
                }
            }
            if (next.empty()) {
                if (optional) return {};
                throw std::runtime_error(std::format("selector {} not found", part));
            }
            found.swap(next);
        }
        return found;
    }
};

enum class Kind { Set, Append, Clear, Remove };
constexpr Text inputMap = "actionmaps/hidinputmap.xml";
struct Change {
    Kind kind;
    std::string path;
    Field field{};
    Node added{};
};
struct Changes {
    std::map<std::string,std::vector<Change>> targets;
};

// Template rows arrive depth-first. Only keep pointers along the current
// branch: growing a child vector invalidates pointers to its earlier siblings.
Changes parse(const fs::path& file) {
    std::ifstream in(file);
    std::string line;
    require(std::getline(in,line) && line == "TTFCB1", "Unsupported recipe header");
    Changes result;
    std::vector<std::pair<std::string, Node*>> branch;
    std::string previous;
    while (std::getline(in,line)) {
        Text text(line);
        std::string name(take(text, '\t'));
        auto path = take(text, '\t');
        auto op = take(text, '\t');
        if (name == inputMap) {
            require(path == "Root" && op == "APPEND", "Unsupported input map edit");
            auto binding = bytes(text);
            Text tag(reinterpret_cast<const char*>(binding.data()),binding.size());
            require(tag.starts_with("<Binding ") && tag.ends_with("/>") &&
                    tag.find('<',1) == Text::npos && tag.find('>') == tag.size()-1 &&
                    std::ranges::all_of(binding, [](auto c) { return c >= 32 && c < 127; }),
                    "Expected one ASCII input binding");
            branch.clear();
            result.targets[name].push_back({Kind::Append, {}, {0,std::move(binding)}});
            continue;
        }
        require((name.ends_with(".fcb") || name.ends_with(".ndb")) && path.size() < 16384 &&
                std::ranges::count(path, '/') < 128, "Invalid recipe target");
        if (name != previous) branch.clear();
        previous = name;
        auto& list = result.targets[name];
        if (op == "+") {
            require(text.empty(), "Unexpected insertion data");
            auto at = path.rfind('/');
            auto parent = at == Text::npos ? Text{} : path.substr(0,at);
            auto tail = path.substr(at + 1);
            require(tail.size() > 9 && tail[8] == '@' && number(tail.substr(9),10), "Invalid insertion");
            Node child{number(tail.substr(0,8)), {}, {}};
            Node* added;
            if (parent.contains('@')) {
                while (!branch.empty() && branch.back().first != parent) branch.pop_back();
                require(!branch.empty(), "Invalid template nesting");
                added = &branch.back().second->children.emplace_back(std::move(child));
            } else {
                branch.clear();
                added = &list.emplace_back(Change{Kind::Append, std::string(parent), {}, std::move(child)}).added;
            }
            branch.emplace_back(path, added);
        } else if (path.contains('@')) {
            while (!branch.empty() && branch.back().first != path) branch.pop_back();
            require(!branch.empty() && op.size() == 8, "Invalid template field");
            branch.back().second->fields.push_back({number(op),bytes(text)});
        } else {
            branch.clear();
            if (op == "!" || op == "-") {
                require(text.empty(), "Unexpected removal data");
                list.push_back({op == "!" ? Kind::Clear : Kind::Remove, std::string(path)});
            } else {
                require(op.size() == 8, "Invalid field hash");
                list.push_back({Kind::Set,std::string(path),{number(op),bytes(text)}});
            }
        }
    }
    require(in.eof() && !result.targets.empty(), "Invalid or empty recipe");
    return result;
}

// Primal's compression 2 is not a standard LZ4 block. A variable-length
// prefix precedes the tokens and long distances consume an extra byte. The
// literal tail is end-aligned; the last match may overlap it by several bytes.
Bytes unpack(std::span<const uint8_t> input, size_t size) {
    Bytes out;
    auto byte = [&] {
        require(!input.empty(), "Truncated Primal block");
        const auto value = input.front();
        input = input.subspan(1);
        return value;
    };
    for (unsigned i = 0; byte() & 0x80; ++i)
        require(i < 4, "Invalid Primal block prefix");
    auto length = [&](size_t n) {
        if (n == 15) {
            uint8_t extra;
            do {
                extra = byte();
                n += extra;
            } while (extra == 255);
        }
        return n;
    };
    auto literals = [&](size_t count) {
        require(count <= input.size() && count <= size - out.size(), "Invalid Primal literal length");
        out.insert(out.end(),input.begin(),input.begin()+count);
        input = input.subspan(count);
    };
    out.reserve(size);
    while (input.size() < size - out.size()) {
        const auto token = byte();
        literals(length(token >> 4));
        if (input.size() == size - out.size()) break;
        size_t distance = byte();
        distance |= size_t(byte()) << 8;
        if (distance >= 0xe000) distance += size_t(byte()) << 13;
        const auto count = 4 + length(token & 15);
        require(distance && distance <= out.size() && count <= size - out.size(), "Invalid Primal match");
        // Matches can overlap the bytes they produce.
        for (size_t i = 0; i < count; ++i) out.push_back(out[out.size()-distance]);
    }
    input = input.last(size - out.size());
    literals(input.size());
    return out;
}

Bytes readAsset(const ArchiveEntry& asset) {
    std::ifstream in(asset.source,std::ios::binary);
    Bytes data(asset.storedSize);
    in.seekg(asset.offset);
    require(bool(in.read(reinterpret_cast<char*>(data.data()),data.size())), "Cannot read FCB");
    if (asset.compression == 2) data = unpack(data,asset.size);
    else require(!asset.compression && data.size() == asset.size, "Unsupported Primal asset compression");
    return data;
}

struct Edits {
    std::map<uint32_t, std::pair<std::string,Bytes>> fields;
    std::vector<Node> added;
    std::string removed, cleared, touched;
};
using Pending = std::unordered_map<Node*, Edits>;

void materialize(Node& node, const Pending& pending) {
    // Visit children before moving or erasing anything referenced by the plan.
    const auto it = pending.find(&node);
    if (it == pending.end()) return;
    const auto& edits = it->second;
    if (!edits.cleared.empty()) node.children.clear();
    else {
        size_t kept = 0;
        for (auto& child : node.children) {
            auto change = pending.find(&child);
            if (change != pending.end() && !change->second.removed.empty()) continue;
            materialize(child,pending);
            if (&node.children[kept] != &child) node.children[kept] = std::move(child);
            ++kept;
        }
        node.children.resize(kept);
    }
    for (auto& [hash, write] : edits.fields) {
        auto field = std::ranges::find(node.fields,hash,&Field::hash);
        if (field == node.fields.end()) node.fields.push_back({hash,write.second});
        else field->data = write.second;
    }
    node.children.insert(node.children.end(),edits.added.begin(),edits.added.end());
}

struct Plan {
    std::string xml;
    std::string bindings;
    Document doc;
    Pending pending;
    bool dirty = false;
    bool database = false;
};
struct Match {
    Plan* plan;
    Node* node;
    const Change* edit;
    const std::string* target;
};

struct Diagnostics {
    std::ofstream file;
    explicit Diagnostics(const fs::path& path) {
        file.exceptions(std::ios::badbit | std::ios::failbit);
        file.open(path, std::ios::noreplace);
    }
    void conflict(const std::string& message) {
        log::get("loader")->info("{}",message);
        file << message << '\n';
    }
    void skipped(const Recipe& recipe, const std::exception& e) {
        auto message = std::format("FCB: {} skipped: {}",recipe.pack,e.what());
        log::get("loader")->error("{}",message);
        file << message << '\n';
    }
};

void applyRecipe(Diagnostics& diagnostics, const Recipe& recipe, const Changes& changes, std::map<uint64_t,Plan>& plans,
                 const std::map<uint64_t,ArchiveEntry>& sources, const MergePlan& merge) {
    std::vector<Match> matches;
    auto logger = log::get("loader");
    for (const auto& [target, edits] : changes.targets) {
        const auto hash = pathHash(target);
        if (auto owner = merge.wholeFiles.find(hash); owner != merge.wholeFiles.end() && owner->second < recipe.priority) {
            diagnostics.conflict(std::format("Conflict: higher priority file wins over {} ({})",recipe.pack,target));
            continue;
        }
        if (!sources.contains(hash)) throw std::runtime_error("Missing source: " + target);
        auto& plan = plans[hash];
        if (target == inputMap) {
            // Preserve the installed encoding, comments and unrelated key bindings.
            if (plan.xml.empty()) {
                const auto data = readAsset(sources.at(hash));
                std::string xml(data.begin(),data.end());
                require(xml.find("<Root>") < xml.rfind("</Root>") && xml.contains("</Root>"),
                        "Unexpected input map format");
                plan.xml = std::move(xml);
            }
            for (const auto& edit : edits) matches.push_back({&plan,nullptr,&edit,&target});
            continue;
        }
        if (plan.doc.parent.empty()) {
            plan.database = target.ends_with(".ndb");
            const auto data = readAsset(sources.at(hash));
            plan.doc.root = plan.database ? ndb::decode(data) : fcb::decode(data);
            plan.doc.index(plan.doc.root);
        }
        for (const auto& edit : edits) {
            try {
                const bool fov = viewmodelFov(target,edit.path,edit.field.hash);
                for (auto node : plan.doc.select(edit.path,fov)) {
                    if (fov && std::ranges::find(node->fields,edit.field.hash,&Field::hash) == node->fields.end())
                        continue;
                    require(edit.kind != Kind::Remove || node != &plan.doc.root, "Cannot remove root");
                    matches.push_back({&plan,node,&edit,&target});
                }
            } catch (const std::exception& e) {
                throw std::runtime_error(target + " " + edit.path + ": " + e.what());
            }
        }
    }
    // Removing a branch and inserting its replacement form a single change.
    // Reject a conflicting structural recipe before publishing any of its rows.
    for (const auto& [plan,node,edit,target] : matches) {
        const auto& p = plan->pending;
        for (auto a = node; a; a = plan->doc.parent.at(a)) {
            auto it = p.find(a);
            if (it == p.end()) continue;
            const auto& prior = it->second;
            if (!prior.removed.empty() || (!prior.cleared.empty() && (a != node || edit->kind != Kind::Set)) ||
                (a == node && edit->kind == Kind::Remove && !prior.touched.empty()) ||
                (a == node && edit->kind == Kind::Clear && (!prior.added.empty() ||
                    std::ranges::any_of(node->children, [&](auto& child) { return p.contains(&child); }))))
                throw std::runtime_error("Structural conflict with " + prior.touched + " in " + *target);
        }
    }
    size_t writes = 0;
    std::map<std::pair<std::string,std::string>,size_t> conflicts;
    for (const auto& [plan,node,edit,target] : matches) {
        if (!node) {
            const auto& tag = edit->field.data;
            plan->bindings.append("    ").append(tag.begin(),tag.end()).append("\r\n");
            plan->dirty = true;
            ++writes;
            continue;
        }
        auto& dest = plan->pending[node];
        if (edit->kind == Kind::Set) {
            auto& [owner,data] = dest.fields[edit->field.hash];
            if (!owner.empty() && owner != recipe.pack) {
                if (data != edit->field.data)
                    ++conflicts[{owner,*target}];
                continue;
            }
            owner = recipe.pack;
            data = edit->field.data;
        } else if (edit->kind == Kind::Remove) dest.removed = recipe.pack;
        else if (edit->kind == Kind::Clear) dest.cleared = recipe.pack;
        else dest.added.push_back(edit->added);
        for (auto a = node; a; a = plan->doc.parent.at(a)) {
            auto& owner = plan->pending[a].touched;
            if (!owner.empty()) break;
            owner = recipe.pack;
        }
        plan->dirty = true;
        ++writes;
    }
    for (auto& [pair,count] : conflicts)
        diagnostics.conflict(std::format("Conflict: {} wins over {} ({} fields in {})",pair.first,recipe.pack,count,pair.second));
    logger->info("FCB: {} applied {} edits",recipe.pack,writes);
}
} // namespace

void MergePlan::addSources(const fs::path& data, std::vector<fs::path>& inputs) {
    if (recipes.empty()) return;
    // The loader already supplies patch.fat and all selected whole-file overrides.
    for (auto stem : {"common","worlds/primal_main/primal_main","worlds/multicommon/multicommon"}) {
        auto file = data / stem;
        file += ".fat";
        if (!fs::exists(file)) continue;
        sources.push_back(file);
        inputs.push_back(file);
        inputs.push_back(file.replace_extension(".dat"));
    }
}

void MergePlan::apply(const fs::path& spool, std::vector<ArchiveEntry>& entries) const {
    if (recipes.empty()) return;
    Diagnostics diagnostics(spool.parent_path() / "fcb.log");
    std::map<uint64_t,Plan> plans;
    std::map<uint64_t,ArchiveEntry> assets;
    std::vector<std::pair<const Recipe*,Changes>> parsed;
    for (auto& recipe : recipes) {
        try {
            auto changes = parse(recipe.file);
            for (auto& [target,_] : changes.targets) plans.try_emplace(pathHash(target));
            parsed.emplace_back(&recipe,std::move(changes));
        } catch (const std::exception& e) {
            diagnostics.skipped(recipe,e);
        }
    }
    for (auto& entry : entries)
        if (plans.contains(entry.hash)) assets[entry.hash] = entry;
    for (auto& source : sources) {
        if (assets.size() == plans.size()) break;
        for (auto& entry : readArchive(source))
            if (plans.contains(entry.hash)) assets.try_emplace(entry.hash, std::move(entry));
    }
    for (auto& [recipe, changes] : parsed) {
        try { applyRecipe(diagnostics,*recipe,changes,plans,assets,*this); }
        catch (const std::exception& e) { diagnostics.skipped(*recipe,e); }
    }
    diagnostics.file.close();
    std::ofstream out;
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out.open(spool,std::ios::binary | std::ios::noreplace);
    for (auto& [hash,plan] : plans) {
        if (!plan.dirty) continue;
        Bytes bytes;
        if (!plan.xml.empty()) {
            plan.xml.insert(plan.xml.rfind("</Root>"),plan.bindings);
            bytes.assign(plan.xml.begin(),plan.xml.end());
        } else {
            materialize(plan.doc.root,plan.pending);
            bytes = plan.database ? ndb::encode(plan.doc.root) : fcb::encode(plan.doc.root);
        }
        require(bytes.size() <= 0x3fffffff, "FCB exceeds DAT record limit");
        const auto size = static_cast<uint32_t>(bytes.size());
        entries.push_back({hash,spool,static_cast<uint64_t>(out.tellp()),size,size,0});
        out.write(reinterpret_cast<const char*>(bytes.data()),size);
    }
    out.close();
}
} // namespace tonka
