#pragma once

#include "rt_scene.hpp"

#include <vector>

namespace rt_scene {
    enum class Kind { None, Stream, Array, Single, Terrain };

    struct TerrainLayout {
        UINT stride{};
        DXGI_FORMAT position{};
        UINT positionOffset{};
        DXGI_FORMAT psize{};
        UINT psizeOffset{};
        bool valid() const;
    };

    Kind classify(const char *hexHash);
    // Only the original six shaders. Other position matches need separate material and layout checks.
    bool validated(const char *hexHash);

    struct Draw {
        Kind kind;
        UINT instances;
        // Already adjusted for base vertex, first index, start instance and CB ranges.
        std::span<const BYTE> vb, ib, stream, b2, b3;
        TerrainLayout terrain{};
    };

    // Returns true only if at least one triangle was added.
    bool append(const Draw &draw, const Vertex &origin, std::vector<Vertex> &vertices, std::vector<UINT> &indices);
} // namespace rt_scene
