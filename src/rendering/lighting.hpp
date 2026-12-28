#pragma once

struct ID3D11DeviceContext;

namespace fcp::rendering {
    void install_lighting(bool ambientOcclusion, bool softShadows, bool diffuseGI, bool rayTracing);
    void refresh_lighting_hooks(ID3D11DeviceContext*);
    void finish_lighting(ID3D11DeviceContext*);
}
