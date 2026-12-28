#pragma once

#include "rt_scene.hpp"

namespace rt_scene {
    struct Parameters {
        UINT width, height, frame, samples;
        float aoRadius, giRadius, bias, pad{};
        float sunX{}, sunY{}, sunZ{}, sunRadius{};
        Vertex previousOffset{};
        float previousWeight{};
        UINT sunSources{7}; // rigid, light grid, camera contacts
        UINT cachedAO{};
        UINT viewMask{1}; // exactly one rigid instance and its corresponding HDR buffer
    };
    static_assert(sizeof(Parameters) == 76);

    class Pipeline {
      public:
        HRESULT initialize(ID3D12Device5 *device);
        // Dedicated command list. Keep the descriptors and scene alive through its fence.
        // Heap order: position, normal, radiance, caster SRVs, lighting and sun UAVs.
        HRESULT trace(ID3D12GraphicsCommandList4 *list, const Scene &scene,
                      ID3D12DescriptorHeap *heap, const Parameters &params,
                      D3D12_GPU_VIRTUAL_ADDRESS previous = 0) const;
      private:
        Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> state;
    };
}
