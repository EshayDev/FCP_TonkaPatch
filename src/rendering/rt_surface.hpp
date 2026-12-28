#pragma once

#include "rt_pipeline.hpp"

namespace rt_scene {
    // One reusable mesh per bridge. Only the immutable instance pair varies by rigid scene.
    class Surface {
      public:
        HRESULT initialize(ID3D12Device5 *device, ID3D12Resource *positions, ID3D12Resource *casters);
        HRESULT prepare(ID3D12Device5 *device, const Scene &rigid,
                        Microsoft::WRL::ComPtr<ID3D12Resource> &instances) const;
        const Scene &record(ID3D12GraphicsCommandList4 *list, ID3D12Resource *instances,
                            const Parameters &params) const;

      private:
        Scene combined;
        Microsoft::WRL::ComPtr<ID3D12Resource> vertices;
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> views;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> state;
        D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
        UINT columns{}, rows{};
    };
}
