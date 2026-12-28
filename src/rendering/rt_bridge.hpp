#pragma once
#include "rt_pipeline.hpp"
#include "rt_surface.hpp"
#include <d3d11_4.h>
#include <mutex>

namespace rt_scene {
    // Publish only after initialization. Join workers before destruction.
    // Except where noted, call on the immediate-context thread.
    class Bridge {
      public:
        HRESULT initialize(ID3D11DeviceContext* context, UINT width, UINT height,
                           std::span<const Vertex> vertices, std::span<const UINT> indices,
                           std::span<const float> radianceRGBA);
        // Worker initialization for a multithread-capable D3D11 device.
        HRESULT initializeDevice(ID3D11Device* device11, ID3D11DeviceContext* context,
                                 UINT width, UINT height, std::span<const Vertex> vertices,
                                 std::span<const UINT> indices, std::span<const float> radianceRGBA,
                                 Scene::View view = {});
        // Worker: record one pending scene independently of submit. Spans may expire on return.
        HRESULT prepareScene(std::span<const Vertex> vertices, std::span<const UINT> indices,
                             std::span<const float> radianceRGBA, Scene::View view = {});
        UINT retainedViews() const { return active.scene.retainedCount(); }
        UINT viewMask(Scene::View camera, ULONGLONG now) const { return active.scene.viewMask(camera, now); }
        bool reusedMesh() const { return active.scene.reusedMesh(); }
        // Render thread: S_FALSE if not prepared or busy. Retry without re-preparing.
        HRESULT activateScene(Vertex previousOffset = {}, UINT transitionMs = 0);
        // S_OK records a replacement for the next submit. Spans may expire on return.
        // S_FALSE leaves the current scene intact; submit normally and retry later.
        HRESULT replaceScene(std::span<const Vertex> vertices, std::span<const UINT> indices,
                             std::span<const float> radianceRGBA);
        // Shared RGBA16F: use the same nearby origin for vertices and positions
        // to preserve contact precision. Position W = 0 skips the receiver.
        ID3D11Texture2D* positions() const { return shared[0].Get(); }
        ID3D11Texture2D* normals() const { return shared[1].Get(); }
        ID3D11Texture2D* lighting() const { return shared[2].Get(); }
        ID3D11Texture2D* sun() const { return shared[3].Get(); }
        // Optional 256x512 RGBA16F: 256² relative positions and a 4x4 cutout per cell.
        ID3D11Texture2D* casters() const { return casterShared.Get(); }
        // S_FALSE means busy. Consume lighting only on S_OK, on the same context.
        HRESULT submit(const Parameters& params);
        ~Bridge();
        Bridge() = default;
        Bridge(const Bridge&) = delete;
        Bridge& operator=(const Bridge&) = delete;
      private:
        template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;
        Ptr<ID3D11DeviceContext> immediate;
        Ptr<ID3D11DeviceContext4> ctx;
        Ptr<ID3D12Device5> device;
        Ptr<ID3D12CommandQueue> queue;
        Ptr<ID3D12CommandQueue> builder;
        Ptr<ID3D12Fence> built;
        UINT64 buildSerial{};
        Ptr<ID3D12CommandAllocator> alloc[3];
        Ptr<ID3D12GraphicsCommandList4> list;
        Ptr<ID3D11Fence> fence11;
        Ptr<ID3D12Fence> fence;
        Ptr<ID3D11Texture2D> shared[4];
        Ptr<ID3D12Resource> textures[4];
        Ptr<ID3D12Resource> casterTexture;
        Ptr<ID3D11Texture2D> casterShared;
        Surface surface;
        struct SceneResources {
            Scene scene;
            Ptr<ID3D12Resource> instances;
            Ptr<ID3D12Resource> colors;
            Ptr<ID3D12DescriptorHeap> views;
            Ptr<ID3D12CommandAllocator> buildAlloc;
            Ptr<ID3D12GraphicsCommandList4> buildList;
        } active, retired, pending;
        HRESULT buildOnWorker(SceneResources& next);
        std::mutex pendingMutex;
        HRESULT recordScene(SceneResources& next, std::span<const Vertex> vertices,
                            std::span<const UINT> indices, std::span<const float> radianceRGBA);
        void installScene(SceneResources&& next);
        UINT64 buildFence{}, retireFence{};
        Vertex previousOffset{};
        ULONGLONG transitionStart{};
        UINT transitionDuration{};
        HRESULT beginFrame(bool replacing);
        Pipeline pipeline;
        UINT64 submitted{};
        UINT w{}, h{};
        bool ready{}, recording{};
    };
}
