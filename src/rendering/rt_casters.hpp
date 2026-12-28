#pragma once
#include "common.h"

namespace rt_casters {
    void prewarm(ID3D11Device* device);
    // Render thread: native deferred sun PS inputs must still be bound.
    void capture(ID3D11DeviceContext* ctx);
    // Consume at the next gather. Pass null output to discard a skipped gather.
    // The 256x512 RGBA16F UAV must be unbound elsewhere. origin is one float4.
    bool emit(ID3D11DeviceContext* ctx, ID3D11UnorderedAccessView* target, ID3D11Buffer* origin);
}
