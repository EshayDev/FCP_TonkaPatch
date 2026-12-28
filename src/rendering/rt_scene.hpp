#pragma once

#include <cstdint>
#include <array>
#include <memory>
#include <vector>
#include <span>
#include <d3d12.h>
#include <wrl/client.h>

namespace rt_scene {
    struct Vertex {
        float x, y, z;
    };

    struct Transform {
        float m[3][4] {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
    };

    class Scene {
      public:
        struct View {
            Vertex origin{}, forward{};
        };
        struct MeshData {
            Vertex origin;
            std::vector<Vertex> vertices;
            std::vector<std::uint32_t> indices;
        };
        // Retain immutable rigid data, never a chain of previous scenes.
        struct Caster {
            Microsoft::WRL::ComPtr<ID3D12Resource> mesh;
            Microsoft::WRL::ComPtr<ID3D12Resource> colors;
            std::shared_ptr<const MeshData> data;
            View view{};
            ULONGLONG created{};
        };
        bool reusedMesh() const noexcept { return reused; }
        UINT retainedCount() const noexcept { return retained; }
        UINT viewMask(View camera, ULONGLONG now) const noexcept;
        // Record once on an open direct/compute list. Empty transforms place the world-space
        // mesh once; otherwise each row-major object-to-world transform places one copy.
        // CPU spans may expire on return. Failure records nothing and allows a retry.
        [[nodiscard]] HRESULT build(ID3D12Device5 *device, ID3D12GraphicsCommandList4 *list,
                                    std::span<const Vertex> vertices, std::span<const std::uint32_t> indices,
                                    std::span<const Transform> transforms = {}) noexcept;

        // Caller submits and fences the list. Keep this scene alive through the final trace.
        D3D12_GPU_VIRTUAL_ADDRESS address() const noexcept {
            return top ? top->GetGPUVirtualAddress() : 0;
        }

        // Optional, only after the build fence completes.
        void release_staging() noexcept {
            upload.Reset();
            scratch.Reset();
        }

      private:
        friend class Surface;
        friend class Bridge;
        bool sameSunGeometry(const Scene &other) const noexcept;
        void retain(const Scene &previous, View view, std::span<const Vertex> vertices,
                    std::span<const std::uint32_t> indices);
        Transform placement() const noexcept;
        bool reused{};
        void writeCasters(void *dest) const noexcept;
        Caster current;
        std::array<Caster,2> cached{};
        UINT retained{};
        Microsoft::WRL::ComPtr<ID3D12Resource> bottom, top, upload, scratch;
    };

    namespace detail {
        HRESULT buffer(ID3D12Device5 *device, UINT64 bytes, D3D12_RESOURCE_STATES state,
                       Microsoft::WRL::ComPtr<ID3D12Resource> &result) noexcept;
        void record(ID3D12GraphicsCommandList4 *list,
                    const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS &inputs,
                    ID3D12Resource *result, ID3D12Resource *scratch, bool reuseScratch) noexcept;
    }
} // namespace rt_scene
