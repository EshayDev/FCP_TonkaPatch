#pragma once
#include "frame_generation.h"

// Unlike Streamline, these runtimes create their own swap chain on a native queue.
namespace vendor_fg
{
    inline bool selected() { return settings.frame_method == 2 || settings.frame_method == 3; }
    bool load();
    bool create(ID3D12Device* device, IDXGIFactory5* factory, ID3D12CommandQueue* queue,
                HWND window, const DXGI_SWAP_CHAIN_DESC1& desc, IDXGISwapChain3** chain);
    void abandon();
    void release_fsr();
    bool prepare(ID3D12GraphicsCommandList* commands, const GenerationInput* input);
    void begin_frame();
    void refresh_cap(ID3D12Fence* finished, UINT64 frame);
    void before_present();
    void after_present();
    void pause(Size next);
}
