# FCP_TonkaPatch

**TonkaPatch** is an ASI plugin for Far Cry Primal (2016) that can:

- Skip the startup videos, epilepsy warning and autosave notice.
- Reduce menu cursor latency while keeping the original animations.
- Reduce startup time and prevent hardware detection flicker.
- Limit worker threads to reduce CPU overhead on processors with many cores.
- Spread worker threads across separate physical cores.
- Restore Windows key shortcuts while playing.
- Preserve vertical field of view on displays wider than 16:9.
- Match the field of view of hands and weapons to the unzoomed camera.
- Restore impulse trigger vibration on compatible Xbox controllers.
- Keep the game running when switching to another window.
- Fix sounds that stay muffled after an obstruction clears.
- Sharpen textures at steep viewing angles with 16x anisotropic filtering.
- Improve ambient lighting and reflections with directional ambient occlusion.
- Add indirect lighting from nearby surfaces visible on screen.
- Keep sun shadows sharp at contact and soften them with distance.
- Enable ray-traced ambient occlusion, indirect lighting and sun shadows on DXR 1.1 GPUs.
- Disable depth of field during gameplay and in-engine cinematics.
- Enable flip-model borderless presentation for VRR and uncapped framerates.
- Upscale or apply native resolution anti-aliasing with NVIDIA DLSS, AMD FSR or Intel XeSS.
- Generate additional frames with NVIDIA DLSS, AMD FSR or Intel XeSS Frame Generation.
- Reduce input latency during frame generation with NVIDIA Reflex, AMD Anti-Lag 2 or Intel XeLL.
- Unlock Ubisoft Connect rewards when playing offline.

## Installation & Config

Place `FCP_TonkaPatch.asi`, `FCP_TonkaPatch.ini`, the `streamline` folder, and the included DLLs beside the game's executable.

Configure settings in `FCP_TonkaPatch.ini`. Set `Enabled=true` under `[Ray Tracing]` to start with all three RT effects enabled.

Use [TonkaTools](TonkaTools/) to load and reorder mod packs without replacing the game's archives.

## Building

Requires CMake 3.28 or newer, Git, and Visual Studio 2026 with the C++ tools, Windows SDK and Clang (ClangCL) components.

```powershell
cmake --preset windows-x64-release
cmake --build --preset windows-x64-release
cmake --install build/x64 --config Release --prefix out
```

## Acknowledgements

- [PlayDay](https://github.com/playday3008) for [PatchFix](https://github.com/playday3008/PatchFix).
- [RoseTheFlower](https://github.com/RoseTheFlower) for [FarCryPrimalUltrawide](https://github.com/RoseTheFlower/FarCryPrimalUltrawide)
- [s1910238061](https://github.com/s1910238061) for [FarCry4-DLSS](https://github.com/s1910238061/FarCry4-DLSS).
- [AMD](https://github.com/GPUOpen-LibrariesAndSDKs) for the [FidelityFX SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) and [Anti-Lag 2 SDK](https://github.com/GPUOpen-LibrariesAndSDKs/AntiLag2-SDK).
- [Intel](https://github.com/intel) for the [XeSS SDK](https://github.com/intel/xess) and [XeGTAO](https://github.com/GameTechDev/XeGTAO).
- [NVIDIA](https://github.com/NVIDIA) for the [DLSS SDK](https://github.com/NVIDIA/DLSS) and [Streamline](https://github.com/NVIDIA-RTX/Streamline).
- [ThirteenAG](https://github.com/ThirteenAG) for [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader)
- [cursey](https://github.com/cursey) for [safetyhook](https://github.com/cursey/safetyhook).
- [metayeti](https://github.com/metayeti) for [mINI](https://github.com/metayeti/mINI).
- [gabime](https://github.com/gabime) for [spdlog](https://github.com/gabime/spdlog).
