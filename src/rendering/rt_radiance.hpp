#pragma once

#include "rt_scene.hpp"
#include <d3d11.h>
#include <vector>

namespace rt_scene {
    // One capture per scene. Keep both copies on the same immediate context.
    class Radiance {
      public:
        using Texture = Microsoft::WRL::ComPtr<ID3D11Texture2D>;
        bool depth(ID3D11DeviceContext* ctx, Texture* pool = nullptr);
        bool light(ID3D11DeviceContext* ctx, ID3D11Texture2D* hdr, Texture* pool = nullptr,
                   Texture* localPool = nullptr);
        // With a local snapshot, each poll stages one band. Retry S_FALSE next frame.
        HRESULT map(ID3D11DeviceContext* ctx, bool meshBusy = false);
        void unmap();
        // One HDR sample per triangle. Alpha: 1 measured, 0.5 adjacent estimate, 0 missing.
        HRESULT decode(const float camera[64][4], const std::vector<Vertex>& vertices,
                     const std::vector<UINT>& indices, std::vector<float>& rgba);

      private:
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> owner;
        Texture linearDepth, lighting, snapshot;
        UINT nextRow{};
        D3D11_MAPPED_SUBRESOURCE color{}, zBuffer{};
        UINT width{}, height{};
    };
}
