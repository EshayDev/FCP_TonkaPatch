#include "rt_rigid.hpp"

#include <DirectXPackedVector.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <string_view>

namespace rt_scene {
    namespace {
        struct RigidShader {
            std::string_view hash;
            Kind kind;
            bool validated = false;
        };

        // Sorted by full DXBC identifier. Equivalent SV_Position code does not imply opacity.
        constexpr RigidShader shaders[] = {
            {"00eaddedb5fe112060ccc40de2585922", Kind::Single},
            {"07c3d41f60bb28f82439f6f8b381c4ac", Kind::Stream},
            {"080a2b505931b64d2fca3e40f6e14da2", Kind::Single},
            {"090d510046acce7b8416e4b804f9c195", Kind::Terrain},
            {"0e03b5e7b75b85ec3bc53b8dd315203d", Kind::Stream},
            {"0e42dd3edd28d62772ccd9ba49788a30", Kind::Array},
            {"0f4434623a220d01d200292ac6185e12", Kind::Array},
            {"151074d4734ffa1d6124e3a4de3ff587", Kind::Single, true},
            {"176526dce7145f584d0de336d304c40d", Kind::Stream},
            {"212cbb057ba10ee9f9384c27e5218610", Kind::Terrain},
            {"2294a1a779174aaefe911f679de4c662", Kind::Array},
            {"23b0296b9e857b02d4b28b70637a032f", Kind::Single, true},
            {"2515727b5bcc60afc52295725f5a2467", Kind::Single},
            {"275af34d166d6699832c3dc4210d482a", Kind::Array},
            {"2b40979a796f32922a91cc64d906e21d", Kind::Array},
            {"30b65cd7be0f3ecbeec9ec44eae78d6a", Kind::Terrain},
            {"319b3c5d9bdffeecdddd7d8c37ddb86d", Kind::Single},
            {"37c09314a489eb2afe7e638e48e49ce7", Kind::Stream, true},
            {"383b27665264e4a36b1c7e2906135ac3", Kind::Single},
            {"385ca043e95dd4c5e3b8463cf91fc25e", Kind::Array},
            {"3a9a11931841a95a6c1c2372bd8bb7ef", Kind::Single},
            {"3e9c1111710090b75b7e6811ea75abd8", Kind::Stream},
            {"433a64bdc93acb01b7753b3fff8bad8f", Kind::Stream},
            {"4b249666368c89ba14686ee620fc8677", Kind::Array},
            {"4cc5fb53af6028856158c8b3af658d61", Kind::Terrain},
            {"51d746d5f8d42bd0d8c4e232d074e790", Kind::Single},
            {"520cdb55711add0d7dc08c01ce51c3c7", Kind::Array, true},
            {"54c3e7544e227d5f3c7342cd1c6993ba", Kind::Array},
            {"56ef34ebef41ab0903adf06425a4cb2c", Kind::Single},
            {"5e74ddd8a81ad8261340cd005e057643", Kind::Terrain},
            {"66a70db2ac6c60a06f051a458b8b94be", Kind::Array},
            {"68d5f8a6c9adc09d38a117b71b6595d4", Kind::Array},
            {"69886c911d02efcd2978b3a4e4f450ea", Kind::Single},
            {"6dfcc9ffe745df6a4f2ec98ac32ee369", Kind::Array},
            {"6e591eed44e0f446df0932b37360d371", Kind::Array},
            {"6fc377492ba4714012dec82f81a380e9", Kind::Single},
            {"70f7a4ddaf1648218d196f7141095076", Kind::Single},
            {"73194d77ec2400624b79d0ad331c7d24", Kind::Single},
            {"7379ff5f6cbfbab17e7312f02ff7923f", Kind::Single},
            {"78c7a1e8c1d0292f904a611d9e215aee", Kind::Array},
            {"7ab1d89a4ee3d5e2faa3a92dcf5a71dd", Kind::Stream},
            {"7bf8a335fe3e2401f3afb9d8ac4d2ce7", Kind::Single},
            {"7f95f1f0c0d98c5f74c50179d2796bb5", Kind::Array, true},
            {"86350557fef58e2c5f9e7f574242d549", Kind::Single},
            {"8897efc37ab05d9903752c9e8315ea6f", Kind::Single},
            {"88a82c0a1fc0788fc83b7f01eed86a0e", Kind::Single},
            {"89b38e6cff88ca06b1b227742e82a8bd", Kind::Single, true},
            {"8c9ade300ff8a1a100206220494342ab", Kind::Single},
            {"8f589982d0f3266a8fa0cbbe05d70295", Kind::Array},
            {"8fa8bc6b19a1a02db2e09194f7b0cabb", Kind::Stream},
            {"925a64d15dee32b882f791bc3e08c159", Kind::Terrain},
            {"9afa7ad4c4752a378c758e0650440fa4", Kind::Single},
            {"9cd6aaeba040125a1f99fa8cd8fa1707", Kind::Single},
            {"9d0c06aae225781abf371dc0445826bf", Kind::Single},
            {"9fbf226f15cfaed2630aa39e9307f1fd", Kind::Terrain},
            {"b4a8775180b54c9a1aec238a95a5c913", Kind::Single},
            {"b9d92568ebd96f361476583e51ed0826", Kind::Array},
            {"c08e380dd7bb08fe91ed0f52a5721934", Kind::Single},
            {"c4676c33647e866c8175d75b51894d5f", Kind::Stream},
            {"c548ff524798251af10dc86bd5f399e0", Kind::Terrain},
            {"c568f497392cbaa4679ff6bf5026b047", Kind::Stream},
            {"cbd4ded3e3ed6558a2a78b0797c197e1", Kind::Array},
            {"ceb02df781dddfb23ec198101fb36663", Kind::Stream},
            {"d48ac04fcc9d5e15f9f19fdfcc116cdb", Kind::Array},
            {"d56214faaf9503c721bf815e0f28d753", Kind::Single},
            {"d7829614e4a1453eaa19aa1de5137db3", Kind::Array},
            {"d9c6394bddf0b41ed3ea2f79cddb6e84", Kind::Array},
            {"ea570991ad558abb721e19c2da1935a3", Kind::Stream},
            {"fa7a8beddc6282e6f064fb7217bd2bd7", Kind::Single},
            {"fb0b1fbd7c264c80b85cb4f21698e208", Kind::Single},
            {"fc03846954c3e0badbdce645be531acb", Kind::Single},
            {"ff847da7e762dabe2bbad3fc509e0a01", Kind::Array},
        };
        static_assert(std::ranges::is_sorted(shaders, {}, &RigidShader::hash));

        const RigidShader *lookup(const char *hexHash) {
            if (!hexHash)
                return nullptr;
            const std::string_view hash(hexHash);
            const auto it = std::ranges::lower_bound(shaders, hash, {}, &RigidShader::hash);
            return it != std::end(shaders) && it->hash == hash ? it : nullptr;
        }
    } // namespace

    Kind classify(const char *hexHash) {
        const auto *shader = lookup(hexHash);
        return shader ? shader->kind : Kind::None;
    }

    bool validated(const char *hexHash) {
        const auto *shader = lookup(hexHash);
        return shader && shader->validated;
    }

    namespace {
        constexpr size_t maxIndices = 3'000'000;

        UINT uint4Size(DXGI_FORMAT format) {
            switch (format) {
            case DXGI_FORMAT_R8G8B8A8_UINT: return 4;
            case DXGI_FORMAT_R16G16B16A16_UINT: return 8;
            case DXGI_FORMAT_R32G32B32A32_UINT: return 16;
            default: return 0;
            }
        }

        void unpack(const BYTE *src, DXGI_FORMAT format, UINT (&values)[4]) {
            const UINT width = uint4Size(format) / 4;
            for (UINT i = 0; i < 4; ++i)
                std::memcpy(&values[i], src + width * i, width);
        }

        struct Sector {
            float c[10][4];

            Vertex point(const BYTE *record, const TerrainLayout &layout, const Vertex &origin) const {
                UINT p[4]{}, s[4]{};
                unpack(record + layout.positionOffset, layout.position, p);
                unpack(record + layout.psizeOffset, layout.psize, s);
                const UINT i = (std::min)(p[2], 3u);
                const float blend = p[2] < 4 ? c[4 + i][0] : 0.f;
                const float a = float(s[0] + 256u * s[1]), b = float(s[2] + 256u * s[3]);
                float height = 0.f;
                for (UINT j = 0; j < 4; ++j) {
                    const float weight = c[8][j] + blend * (c[i][j] - c[8][j]);
                    height += (j < p[3] ? a : b) * weight;
                }
                return {float(p[0]) + c[9][0] - origin.x, float(p[1]) + c[9][1] - origin.y,
                        height / 64.f - origin.z};
            }
        };

        Transform stream_transform(const BYTE *record) {
            // TC2 holds translation. TC3..5 pack three consecutive half-float columns.
            float translation[3];
            std::uint16_t columns[9];
            std::memcpy(translation, record, sizeof(translation));
            std::memcpy(columns, record + 12, sizeof(columns));
            Transform t;
            for (UINT r = 0; r < 3; ++r) {
                for (UINT c = 0; c < 3; ++c)
                    t.m[r][c] = DirectX::PackedVector::XMConvertHalfToFloat(columns[3 * c + r]);
                t.m[r][3] = translation[r];
            }
            return t;
        }

        Vertex position(const BYTE *record, float bias, float scale, const Transform &t) {
            std::int16_t q[3];
            std::memcpy(q, record, sizeof(q));
            const float x = q[0] * scale + bias, y = q[1] * scale + bias, z = q[2] * scale + bias;
            const auto component = [&](const float *row) {
                return row[0] * x + row[1] * y + row[2] * z + row[3];
            };
            return {component(t.m[0]), component(t.m[1]), component(t.m[2])};
        }
    } // namespace

    bool TerrainLayout::valid() const {
        const UINT p = uint4Size(position), s = uint4Size(psize);
        return p && s && stride <= 64 && stride % 4 == 0 &&
               positionOffset <= stride && p <= stride - positionOffset &&
               psizeOffset <= stride && s <= stride - psizeOffset &&
               (positionOffset + p <= psizeOffset || psizeOffset + s <= positionOffset);
    }

    bool append(const Draw &draw, const Vertex &origin, std::vector<Vertex> &vertices, std::vector<UINT> &indices) {
        const size_t initial = indices.size();
        const bool terrain = draw.kind == Kind::Terrain;
        const UINT stride = terrain ? draw.terrain.stride : 32;
        if (!draw.instances || draw.ib.size() < 6 || draw.vb.size() < stride || initial > maxIndices - 3)
            return false;

        Sector sector;
        const BYTE *decode = nullptr;
        switch (draw.kind) {
        case Kind::Terrain:
            if (draw.instances != 1 || !draw.terrain.valid() || draw.b2.size() < sizeof(sector) ||
                draw.ib.size() % 6 || draw.vb.size() % stride)
                return false;
            std::memcpy(&sector, draw.b2.data(), sizeof(sector));
            break;
        case Kind::Stream:
            if (draw.b2.size() < 8 || draw.instances > draw.stream.size() / 36)
                return false;
            decode = draw.b2.data();
            break;
        case Kind::Array:
            // b3 has 19 registers: three rows per instance, spaced four registers apart.
            if (draw.b2.size() < 24 || draw.instances > 5 || draw.b3.size() < 64 * draw.instances - 16)
                return false;
            decode = draw.b2.data() + 16;
            break;
        case Kind::Single:
            if (draw.instances != 1 || draw.b3.size() < 24 || draw.b2.size() < 48)
                return false;
            decode = draw.b3.data() + 16;
            break;
        default:
            return false;
        }
        float bias{}, scale{};
        if (decode) {
            std::memcpy(&bias, decode, sizeof(float));
            std::memcpy(&scale, decode + 4, sizeof(float));
            if (!std::isfinite(bias) || !std::isfinite(scale) || scale == 0)
                return false;
        }

        std::vector<UINT> remap;
        for (size_t i = 0; i < draw.instances && indices.size() <= maxIndices - 3; ++i) {
            Transform t;
            if (draw.kind == Kind::Stream)
                t = stream_transform(draw.stream.data() + 36 * i);
            else if (!terrain)
                std::memcpy(t.m, draw.kind == Kind::Array ? draw.b3.data() + 64 * i : draw.b2.data(), sizeof(t.m));

            const float dx = t.m[0][3] -= origin.x;
            const float dy = t.m[1][3] -= origin.y;
            const float dz = t.m[2][3] -= origin.z;
            if (!terrain && !(dx * dx + dy * dy + dz * dz <= 80.f * 80.f))
                continue;

            // Each instance owns a new vertex range, so old remap entries expire without clearing.
            const size_t base = vertices.size();
            for (size_t offset = 0; offset <= draw.ib.size() - 6 && indices.size() <= maxIndices - 3; offset += 6) {
                std::uint16_t tri[3];
                std::memcpy(tri, draw.ib.data() + offset, sizeof(tri));
                if (tri[0] == tri[1] || tri[1] == tri[2] || tri[2] == tri[0])
                    continue;
                Vertex pending[3];
                UINT count = 0;
                for (const UINT index : tri) {
                    if (index >= draw.vb.size() / stride)
                        break;
                    if (index >= remap.size())
                        remap.resize(index + 1, UINT32_MAX);
                    const UINT slot = remap[index];
                    if (slot == UINT32_MAX || slot < base) {
                        const BYTE *record = draw.vb.data() + index * stride;
                        const Vertex v = terrain ? sector.point(record, draw.terrain, origin)
                                                 : position(record, bias, scale, t);
                        // Large sectors may straddle the camera even with a distant sector origin.
                        if (terrain && !(v.x * v.x + v.y * v.y + v.z * v.z <= 96.f * 96.f))
                            break;
                        if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z) ||
                            vertices.size() > UINT32_MAX - 3)
                            break;
                        pending[count] = v;
                    }
                    ++count;
                }
                if (count != 3)
                    continue;
                for (UINT j = 0; j < 3; ++j) {
                    UINT &slot = remap[tri[j]];
                    if (slot == UINT32_MAX || slot < base) {
                        slot = static_cast<UINT>(vertices.size());
                        vertices.push_back(pending[j]);
                    }
                    indices.push_back(slot);
                }
            }
        }
        return indices.size() != initial;
    }
} // namespace rt_scene
