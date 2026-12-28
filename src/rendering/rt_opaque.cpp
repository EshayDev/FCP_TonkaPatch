#include "rt_opaque.hpp"
#include "shader_code.h"

namespace rt_scene {
    bool opaqueShader(const void *dxbc, SIZE_T size) {
        const auto shader = shader_read(dxbc, size);
        if (shader.empty() || shader[5] != 1 || shader[6] != size || shader[7] > shader.size() - 8) return false;
        for (size_t i = 0; i < shader[7]; ++i) {
            const size_t offset = shader[8 + i];
            const size_t part = offset / 4;
            if (offset % 4 || part < 8 + shader[7] || part + 2 > shader.size() ||
                shader[part + 1] > size - offset - 8) return false;
        }
        const size_t code = shader_find_code(shader);
        if (!code || shader[code + 1] % 4) return false;
        const size_t end = shader_code_end(shader, code);
        if (end <= code + 4 || shader[code + 3] != end - code - 2) return false;
        const UINT version = shader[code + 2];
        if (version != 0x40 && version != 0x41 && version != 0x50) return false; // ps_4_0 through ps_5_0

        constexpr UINT discard = 13, ret = 62, declareOutput = 101, output = 2, coverage = 15;
        bool target0 = false, returns = false;
        for (size_t at = code + 4; at < end;) {
            const size_t length = shader_instruction_length(shader, at, end);
            const UINT op = kind_of(shader[at]);
            if (!length || op == discard || (op == CUSTOM_DATA && length < 2)) return false;
            if (op == declareOutput) {
                // SV_Coverage can mask samples without executing discard.
                if (length < 2 || (shader[at] & 0x80000000u)) return false;
                const UINT type = (shader[at + 1] >> 12) & 0xff;
                if (type == coverage) return false;
                if (type == output && length == 3 && shader[at + 2] == 0) target0 = true;
            }
            if (op == ret) returns = true;
            at += length;
        }
        return target0 && returns;
    }

    bool opaqueDraw(ID3D11DeviceContext *ctx) {
        if (!ctx) return false;
        ComPtr<ID3D11BlendState> blend;
        ctx->OMGetBlendState(&blend, nullptr, nullptr);
        if (blend) {
            D3D11_BLEND_DESC desc{};
            blend->GetDesc(&desc);
            if (desc.AlphaToCoverageEnable || desc.RenderTarget[0].BlendEnable) return false;
        }

        // A depth prepass can leave opaque MRT draws testing for equality without writing depth.
        ComPtr<ID3D11DepthStencilView> view;
        ctx->OMGetRenderTargets(0, nullptr, &view);
        if (!view) return false;
        ComPtr<ID3D11DepthStencilState> depth;
        ctx->OMGetDepthStencilState(&depth, nullptr);
        if (depth) {
            D3D11_DEPTH_STENCIL_DESC desc{};
            depth->GetDesc(&desc);
            if (!desc.DepthEnable || desc.DepthFunc == D3D11_COMPARISON_ALWAYS ||
                desc.DepthFunc == D3D11_COMPARISON_NEVER) return false;
        }

        ComPtr<ID3D11HullShader> hull;
        ComPtr<ID3D11DomainShader> domain;
        ComPtr<ID3D11GeometryShader> geometry;
        ctx->HSGetShader(&hull, nullptr, nullptr);
        ctx->DSGetShader(&domain, nullptr, nullptr);
        ctx->GSGetShader(&geometry, nullptr, nullptr);
        return !hull && !domain && !geometry;
    }
} // namespace rt_scene
