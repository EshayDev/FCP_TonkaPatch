#pragma once

struct ID3D12Device;
struct IDXGISwapChain;

namespace antilag
{
    bool init(ID3D12Device* device);
    void before_input(bool enabled = true);
    void mark_end_of_frame_rendering(IDXGISwapChain* chain);
    // Destroy the FSR swap chain first: its presentation thread uses the context.
    void shutdown();
}
