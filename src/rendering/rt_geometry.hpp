#pragma once

struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;
struct ID3D11Texture2D;
struct ID3D11PixelShader;

namespace fcp::rendering::rt_geometry {
    // Opt in before game shader creation. Call gather with native SSBC bindings.
    void install();
    void hookDraws(ID3D11DeviceContext*);
    void tagSun(ID3D11PixelShader*);
    void gather(ID3D11DeviceContext*);
    void finish();
    void light(ID3D11DeviceContext*, ID3D11Texture2D*);
    ID3D11ShaderResourceView* lighting();
    ID3D11ShaderResourceView* positions();
    ID3D11ShaderResourceView* sun();
    bool hasRadiance();
}
