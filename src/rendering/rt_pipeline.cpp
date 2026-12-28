#include "rt_pipeline.hpp"
#ifdef FCP_HAVE_DXR
#include "rt_trace_dxil.h"
#endif

namespace rt_scene {
    HRESULT Pipeline::initialize(ID3D12Device5 *device) {
#ifdef FCP_HAVE_DXR
        if (!device || state) return E_INVALIDARG;
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
        D3D12_FEATURE_DATA_SHADER_MODEL model{D3D_SHADER_MODEL_6_5};
        if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof options)) ||
            options.RaytracingTier < D3D12_RAYTRACING_TIER_1_1 ||
            FAILED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof model)) ||
            model.HighestShaderModel < D3D_SHADER_MODEL_6_5) return DXGI_ERROR_UNSUPPORTED;
        const auto dll = GetModuleHandleW(L"d3d12.dll");
        const auto serialize = dll ? reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(
            GetProcAddress(dll, "D3D12SerializeRootSignature")) : nullptr;
        if (!serialize) return E_NOINTERFACE;
        const D3D12_DESCRIPTOR_RANGE ranges[]{
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 1, 0, 0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 4},
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 6, 0, 6}};
        D3D12_ROOT_PARAMETER p[4]{};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[0].Constants = {0, 0, sizeof(Parameters)/sizeof(UINT)};
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        p[1].Descriptor = {0, 0};
        p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[2].DescriptorTable = {3, ranges};
        p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        p[3].Descriptor = {5, 0};
        D3D12_ROOT_SIGNATURE_DESC desc{4, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        Microsoft::WRL::ComPtr<ID3DBlob> blob;
        HRESULT hr = serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr);
        if (FAILED(hr)) return hr;
        hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
        if (FAILED(hr)) return hr;
        D3D12_COMPUTE_PIPELINE_STATE_DESC cs{};
        cs.pRootSignature = root.Get();
        cs.CS = {fcpTraceDXIL, sizeof fcpTraceDXIL};
        return device->CreateComputePipelineState(&cs, IID_PPV_ARGS(&state));
#else
        (void)device;
        return E_NOTIMPL;
#endif
    }

    HRESULT Pipeline::trace(ID3D12GraphicsCommandList4 *list, const Scene &scene,
                            ID3D12DescriptorHeap *heap, const Parameters &params,
                            D3D12_GPU_VIRTUAL_ADDRESS previous) const {
        if (!state || !list || !scene.address() || !heap || !params.width || !params.height ||
            !params.samples || params.width > 16384 || params.height > 16384) return E_INVALIDARG;
        const auto desc = heap->GetDesc();
        if (desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || desc.NumDescriptors < 8 ||
            !(desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) return E_INVALIDARG;
        list->SetDescriptorHeaps(1, &heap);
        list->SetPipelineState(state.Get());
        list->SetComputeRootSignature(root.Get());
        list->SetComputeRoot32BitConstants(0, sizeof(Parameters)/sizeof(UINT), &params, 0);
        list->SetComputeRootShaderResourceView(3, previous ? previous : scene.address());
        list->SetComputeRootShaderResourceView(1, scene.address());
        list->SetComputeRootDescriptorTable(2, heap->GetGPUDescriptorHandleForHeapStart());
        list->Dispatch((params.width + 7) / 8, (params.height + 7) / 8, 1);
        return S_OK;
    }
}
