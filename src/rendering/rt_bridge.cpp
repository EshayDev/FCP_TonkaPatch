#include "rt_bridge.hpp"
#include <bit>
#include <cstring>
#include <utility>

namespace rt_scene {
#define RT_CHECK(expr) do { const HRESULT result_ = (expr); if (FAILED(result_)) return result_; } while (false)
    Bridge::~Bridge() {
        if (submitted && fence->GetCompletedValue() < submitted) {
            // Each D3D11 signal was already flushed before the D3D12 wait.
            fence->SetEventOnCompletion(submitted, nullptr);
        }
    }

    HRESULT Bridge::initialize(ID3D11DeviceContext* context, UINT width, UINT height,
                               std::span<const Vertex> vertices, std::span<const UINT> indices,
                               std::span<const float> radianceRGBA) {
        if (!context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return E_INVALIDARG;
        Ptr<ID3D11Device> base;
        context->GetDevice(&base);
        return initializeDevice(base.Get(), context, width, height, vertices, indices, radianceRGBA);
    }

    HRESULT Bridge::initializeDevice(ID3D11Device* device11, ID3D11DeviceContext* context,
                                     UINT width, UINT height, std::span<const Vertex> vertices,
                                     std::span<const UINT> indices, std::span<const float> radianceRGBA,
                                     Scene::View view) {
        if (immediate || !device11 || !context ||
            !width || !height || width > 16384 || height > 16384 || indices.empty() ||
            indices.size() % 3 || radianceRGBA.size() != indices.size()/3*4) return E_INVALIDARG;
        static auto module = LoadLibraryW(L"d3d12.dll");
        static auto create = module ? std::bit_cast<PFN_D3D12_CREATE_DEVICE>(
            GetProcAddress(module, "D3D12CreateDevice")) : nullptr;
        if (!create) return E_NOINTERFACE;
        Ptr<ID3D11Device5> d11;
        Ptr<IDXGIDevice> dxgi;
        Ptr<IDXGIAdapter> adapter;
        // Acquire the reference from the device. Even context QI waits for first submit.
        device11->GetImmediateContext(&immediate);
        if (immediate.Get() != context) return E_INVALIDARG;
        RT_CHECK(device11->QueryInterface(IID_PPV_ARGS(&d11)));
        RT_CHECK(device11->QueryInterface(IID_PPV_ARGS(&dxgi)));
        RT_CHECK(dxgi->GetAdapter(&adapter));
        RT_CHECK(create(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)));
        RT_CHECK(pipeline.initialize(device.Get()));
        const D3D12_COMMAND_QUEUE_DESC q{};
        RT_CHECK(device->CreateCommandQueue(&q, IID_PPV_ARGS(&queue)));
        RT_CHECK(device->CreateCommandQueue(&q, IID_PPV_ARGS(&builder)));
        RT_CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&built)));
        for (auto& a : alloc) RT_CHECK(device->CreateCommandAllocator(q.Type, IID_PPV_ARGS(&a)));
        RT_CHECK(device->CreateCommandList(0, q.Type, alloc[0].Get(), nullptr, IID_PPV_ARGS(&list)));
        RT_CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence)));
        HANDLE handle{};
        RT_CHECK(device->CreateSharedHandle(fence.Get(), nullptr, GENERIC_ALL, nullptr, &handle));
        auto hr = d11->OpenSharedFence(handle, IID_PPV_ARGS(&fence11));
        CloseHandle(handle);
        RT_CHECK(hr);
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        const D3D12_RESOURCE_DESC tex{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1,
            DXGI_FORMAT_R16G16B16A16_FLOAT, {1,0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
            D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS};
        for (UINT i = 0; i < 4; ++i) {
            RT_CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &tex,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&textures[i])));
            RT_CHECK(device->CreateSharedHandle(textures[i].Get(), nullptr, GENERIC_ALL, nullptr, &handle));
            hr = d11->OpenSharedResource1(handle, IID_PPV_ARGS(&shared[i]));
            CloseHandle(handle);
            RT_CHECK(hr);
        }
        w = width;
        h = height;
        // Optional: don't let surface allocation or shader failure disable rigid tracing.
        auto casterDesc = tex;
        casterDesc.Width = 256;
        casterDesc.Height = 512; // lower half stores the per-cell cutout bits
        if (SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &casterDesc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&casterTexture))) &&
            SUCCEEDED(device->CreateSharedHandle(casterTexture.Get(), nullptr, GENERIC_ALL, nullptr, &handle))) {
            d11->OpenSharedResource1(handle, IID_PPV_ARGS(&casterShared));
            CloseHandle(handle);
        }
        if (!casterShared || FAILED(surface.initialize(device.Get(), textures[0].Get(), casterTexture.Get()))) {
            surface = {};
            casterShared.Reset();
            casterTexture.Reset();
            if (FAILED(surface.initialize(device.Get(), textures[0].Get(), nullptr))) surface = {};
        }
        active.scene.retain(Scene{}, view, vertices, indices);
        RT_CHECK(recordScene(active, vertices, indices, radianceRGBA));
        if (!active.instances) {
            surface = {};
            casterShared.Reset();
        }
        RT_CHECK(buildOnWorker(active));
        buildFence = 2;
        ready = recording = true;
        return S_OK;
    }

    HRESULT Bridge::beginFrame(bool replacing) {
        const auto completed = fence->GetCompletedValue();
        if (completed == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
        // Each frame signals twice. Only reset the allocator used three frames ago.
        if (completed + 4 < submitted) return S_FALSE;
        if (transitionDuration && GetTickCount64()-transitionStart >= transitionDuration)
            transitionDuration = 0;
        if (replacing && (transitionDuration || buildFence > submitted || completed < retireFence)) return S_FALSE;
        if (recording) return S_OK;
        if (!transitionDuration && retireFence && completed >= retireFence) {
            retired = {};
            retireFence = 0;
        }
        if (buildFence && completed >= buildFence) {
            active.scene.release_staging();
            active.buildList.Reset();
            active.buildAlloc.Reset();
            buildFence = 0;
        }
        auto& next = alloc[(submitted / 2) % 3];
        RT_CHECK(next->Reset());
        RT_CHECK(list->Reset(next.Get(), nullptr));
        recording = true;
        return S_OK;
    }

    HRESULT Bridge::replaceScene(std::span<const Vertex> vertices, std::span<const UINT> indices,
                                 std::span<const float> radianceRGBA) {
        if (!ready) return E_INVALIDARG;
        std::unique_lock lock(pendingMutex, std::try_to_lock);
        if (!lock || pending.views) return S_FALSE;
        const auto hr = beginFrame(true);
        if (hr != S_OK) return hr;
        SceneResources next;
        RT_CHECK(recordScene(next, vertices, indices, radianceRGBA));
        installScene(std::move(next));
        return S_OK;
    }

    HRESULT Bridge::prepareScene(std::span<const Vertex> vertices, std::span<const UINT> indices,
                                 std::span<const float> radianceRGBA, Scene::View view) {
        // Never read render-thread state (including ready, which changes during submit).
        if (!device || !textures[3]) return E_INVALIDARG;
        std::unique_lock lock(pendingMutex, std::try_to_lock);
        if (!lock || pending.views) return S_FALSE;
        SceneResources next;
        next.scene.retain(active.scene, view, vertices, indices);
        RT_CHECK(recordScene(next, vertices, indices, radianceRGBA));
        RT_CHECK(buildOnWorker(next));
        pending = std::move(next);
        return S_OK;
    }

    HRESULT Bridge::activateScene(Vertex offset, UINT transitionMs) {
        if (!ready) return E_INVALIDARG;
        std::unique_lock lock(pendingMutex, std::try_to_lock);
        if (!lock || !pending.views) return S_FALSE;
        const auto hr = beginFrame(true);
        if (hr != S_OK) return hr;
        // No second traversal or transition delay when only radiance or
        // the primary view changed. The old resources still retire by fence.
        if (pending.scene.sameSunGeometry(active.scene)) transitionMs = 0;
        installScene(std::move(pending));
        previousOffset = offset;
        transitionDuration = transitionMs;
        transitionStart = GetTickCount64();
        return S_OK;
    }

    HRESULT Bridge::recordScene(SceneResources& next, std::span<const Vertex> vertices,
                                std::span<const UINT> indices, std::span<const float> radianceRGBA) {
        if (vertices.empty() || indices.empty() || indices.size() % 3 ||
            indices.size()/3 > D3D12_RAYTRACING_MAX_PRIMITIVES_PER_BOTTOM_LEVEL_ACCELERATION_STRUCTURE ||
            radianceRGBA.size() != indices.size()/3*4) return E_INVALIDARG;
        const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8,
                                           D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        RT_CHECK(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&next.views)));
        auto cpu = next.views->GetCPUDescriptorHandleForHeapStart();
        const auto stride = device->GetDescriptorHandleIncrementSize(hd.Type);
        for (UINT i = 0; i < 2; ++i) {
            device->CreateShaderResourceView(textures[i].Get(), nullptr, cpu);
            cpu.ptr += stride;
        }
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        const D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER, 0, radianceRGBA.size_bytes(),
            1, 1, 1, DXGI_FORMAT_UNKNOWN, {1,0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        RT_CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&next.colors)));
        void* data{};
        RT_CHECK(next.colors->Map(0, nullptr, &data));
        std::memcpy(data, radianceRGBA.data(), radianceRGBA.size_bytes());
        next.colors->Unmap(0, nullptr);
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer = {0, static_cast<UINT>(indices.size()/3), 16, D3D12_BUFFER_SRV_FLAG_NONE};
        device->CreateShaderResourceView(next.colors.Get(), &srv, cpu);
        cpu.ptr += stride;
        device->CreateShaderResourceView(casterTexture ? casterTexture.Get() : textures[0].Get(), nullptr, cpu);
        cpu.ptr += stride;
        device->CreateUnorderedAccessView(textures[2].Get(), nullptr, nullptr, cpu);
        cpu.ptr += stride;
        device->CreateUnorderedAccessView(textures[3].Get(), nullptr, nullptr, cpu);
        // Each resident mesh owns its original triangle ordering and lighting.
        // Share the upload resource, not the previous scene or descriptor heap.
        next.scene.current.colors = next.colors;
        for (const auto& caster : next.scene.cached) {
            cpu.ptr += stride;
            auto* source = caster.colors ? caster.colors.Get() : next.colors.Get();
            srv.Buffer.NumElements = static_cast<UINT>(source->GetDesc().Width / 16);
            device->CreateShaderResourceView(source, &srv, cpu);
        }
        RT_CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&next.buildAlloc)));
        RT_CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, next.buildAlloc.Get(),
                                           nullptr, IID_PPV_ARGS(&next.buildList)));
        RT_CHECK(next.scene.build(device.Get(), next.buildList.Get(), vertices, indices));
        // Worker-safe: only reads immutable surface resources. Failure leaves this scene rigid-only.
        surface.prepare(device.Get(), next.scene, next.instances);
        return next.buildList->Close();
    }

    HRESULT Bridge::buildOnWorker(SceneResources& next) {
        // A separate queue keeps the mesh build out of the D3D11 -> DXR ->
        // D3D11 frame dependency. Only the preparation worker waits for it.
        ID3D12CommandList* commands[] = {next.buildList.Get()};
        builder->ExecuteCommandLists(1, commands);
        RT_CHECK(builder->Signal(built.Get(), ++buildSerial));
        RT_CHECK(built->SetEventOnCompletion(buildSerial, nullptr));
        if (built->GetCompletedValue() == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
        next.scene.release_staging();
        next.buildList.Reset();
        next.buildAlloc.Reset();
        return S_OK;
    }

    void Bridge::installScene(SceneResources&& next) {
        retired = std::move(active);
        retireFence = submitted;
        active = std::move(next);
        buildFence = submitted + 2;
    }

    HRESULT Bridge::submit(const Parameters& params) {
        if (!ready || params.width != w || params.height != h || !params.samples) return E_INVALIDARG;
        if (!ctx) RT_CHECK(immediate.As(&ctx));
        const auto hr = beginFrame(false);
        if (hr != S_OK) return hr;
        ready = false;
        // Simultaneous-access textures promote from COMMON and decay at the
        // end of ExecuteCommandLists. The shared fence orders both APIs.
        auto trace = params;
        if (!active.instances || (trace.pad != 1 && trace.pad != 2)) trace.pad = 0;
        if (trace.pad == 2 && !casterShared) trace.pad = 1;
        const auto& scene = trace.pad ? surface.record(list.Get(), active.instances.Get(), trace)
                                      : active.scene;
        // Re-trace the same world-space ray, never a historical screen pixel.
        // Only the rigid TLAS survives a swap. The dynamic surface is reused.
        trace.previousWeight = 0;
        trace.cachedAO = active.scene.retainedCount() != 0;
        if (!(trace.viewMask == 4 && active.scene.retainedCount() >= 1) &&
            !(trace.viewMask == 8 && active.scene.retainedCount() >= 2)) trace.viewMask = 1;
        if (transitionDuration && trace.sunRadius>0 && retired.scene.address()) {
            const float age = float(GetTickCount64()-transitionStart)/float(transitionDuration);
            if (age < 1) {
                trace.previousOffset = previousOffset;
                trace.previousWeight = 1-age*age*(3-2*age);
            }
        }
        RT_CHECK(pipeline.trace(list.Get(), scene, active.views.Get(), trace,
                                trace.previousWeight > 0 ? retired.scene.address() : 0));
        RT_CHECK(list->Close());
        recording = false;
        RT_CHECK(ctx->Signal(fence11.Get(), submitted + 1));
        ctx->Flush();
        RT_CHECK(queue->Wait(fence.Get(), submitted + 1));
        // Execute the build once, before its first trace. Both share the trace fence.
        ID3D12CommandList* lists[]{active.buildList.Get(), list.Get()};
        const UINT first = active.buildList && buildFence > submitted ? 0 : 1;
        queue->ExecuteCommandLists(2 - first, lists + first);
        RT_CHECK(queue->Signal(fence.Get(), submitted + 2));
        submitted += 2;
        if (trace.previousWeight > 0) retireFence = submitted;
        RT_CHECK(ctx->Wait(fence11.Get(), submitted));
        ready = true;
        return S_OK;
    }
#undef RT_CHECK
}
