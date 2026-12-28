#pragma once

#include "common.h"

namespace diffuse_gi {
    void prewarm(ID3D11Device* device);
    bool matches(const void *data, SIZE_T size);
    void apply(ID3D11DeviceContext *context, ID3D11ComputeShader *original, UINT x, UINT y, UINT z);
}
