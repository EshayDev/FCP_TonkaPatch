#pragma once

#include "common.h"

namespace rt_scene {
    bool opaqueShader(const void *dxbc, SIZE_T size);
    bool opaqueDraw(ID3D11DeviceContext *ctx);
} // namespace rt_scene
