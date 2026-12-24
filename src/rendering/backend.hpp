#pragma once

namespace fcp::rendering {
    struct Options {
        int method = 0;           // 0 = off, 1 = DLSS, 2 = FSR, 3 = XeSS
        int frame_method = 0;     // independent of the upscaler
        int quality = -1;         // -1 = native, 0..5 follow the INI order
        int sharpness = 0;
        int model = 11;           // E, F, J or K
        bool sharper_textures = true;
    };

    // Call once from InitializeASI. GPU support is checked later.
    bool start(const Options &options);
    // Process exit only, before DLL detach. The D3D hooks are process-lifetime.
    void stop();
}
