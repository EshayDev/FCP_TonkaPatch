#pragma once

#include "rt_rigid.hpp"

#include <d3d11_1.h>
#include <map>
#include <tuple>

namespace rt_scene {
    class Capture {
      public:
        using Buffer = Microsoft::WRL::ComPtr<ID3D11Buffer>;
        bool begin(ID3D11DeviceContext *ctx, Buffer* pool = nullptr, Buffer* localPool = nullptr);
        void draw(ID3D11DeviceContext *ctx, Kind kind, UINT count, UINT instances, UINT first, INT base, UINT start);
        void terrain(ID3D11DeviceContext *ctx, UINT count, UINT instances, UINT first, INT base,
                     DXGI_FORMAT position, UINT positionOffset, DXGI_FORMAT psize, UINT psizeOffset);
        void finish(ID3D11DeviceContext *ctx);
        HRESULT map(ID3D11DeviceContext *ctx);
        void unmap(ID3D11DeviceContext *ctx);
        HRESULT decode(Vertex &origin, std::vector<Vertex> &vertices, std::vector<UINT> &indices);

        float camera[64][4]{};

      private:
        void snapshot(ID3D11DeviceContext *ctx, Kind kind, UINT count, UINT instances, UINT first, INT base,
                      UINT start, TerrainLayout layout);
        struct Slice {
            UINT offset{}, size{};
            std::span<const BYTE> view(const BYTE *data) const { return {data + offset, size}; }
        };
        struct Record {
            Kind kind;
            UINT instances;
            Slice vb, ib, stream, b2, b3;
            TerrainLayout terrain;
        };
        using Key = std::tuple<ID3D11Buffer *, UINT, UINT>;
        std::map<Key, Slice> meshes;
        struct MeshCopy { Buffer source; UINT first; Slice destination; };
        std::vector<MeshCopy> copies;
        size_t nextCopy{};
        std::vector<Record> records;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext1> extended;
        Buffer staging, local;
        UINT transferred{};
        const BYTE* data{};
        UINT used{};
        UINT terrainStored{}, terrainBytes{}, terrainIndices{};
        HRESULT status = E_UNEXPECTED;
    };
} // namespace rt_scene
