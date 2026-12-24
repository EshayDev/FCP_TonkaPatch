#pragma once

struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct Matrix;

namespace vendor_sr {
    struct Inputs {
        ID3D11Texture2D *color, *depth, *motion, *output;
        float            jitter_x, jitter_y; // Render pixels, as for DLSS.
        bool             reset, hdr, xess;
        int           quality; // 0..5: Quality, Balanced, Performance, Ultra Performance, UQ, UQ+.
        const Matrix *projection = nullptr;
    };

    // On the immediate context. Equal render/output dimensions select native AA.
    bool evaluate(ID3D11DeviceContext *context, const Inputs &inputs);
    void shutdown();
} // namespace vendor_sr
