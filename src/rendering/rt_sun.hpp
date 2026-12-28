#pragma once
#include "common.h"
#include "rt_pipeline.hpp"

namespace rt_sun {
    void prewarm(ID3D11Device* device);
    void configure(ID3D11DeviceContext* ctx, rt_scene::Parameters& params);
    // Returns the native t5 to restore after dispatch, or null if nothing was changed.
    ComPtr<ID3D11ShaderResourceView> bind(ID3D11DeviceContext* ctx, ID3D11ComputeShader* original,
                                         ID3D11ShaderResourceView* rays, UINT groupsX, UINT groupsY);
}
