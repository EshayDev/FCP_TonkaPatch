# FCP_TonkaPatch

**TonkaPatch** is an ASI plugin for Far Cry Primal (2016) that can:

- Skip the startup videos, epilepsy warning and autosave notice.
- Reduce menu cursor latency while keeping the original animations.
- Reduce startup time and prevent hardware detection flicker.
- Limit worker threads to reduce CPU overhead on processors with many cores.
- Spread worker threads across separate physical cores.
- Restore Windows key shortcuts while playing.
- Keep the game running when switching to another window.
- Sharpen textures at steep viewing angles with 16x anisotropic filtering.
- Enable flip-model borderless presentation for VRR and uncapped framerates.
- Unlock Ubisoft Connect rewards when playing offline.

## Installation & Config

Place `FCP_TonkaPatch.asi`, `FCP_TonkaPatch.ini` and `version.dll` beside `FCPrimal.exe` in the game's `bin` folder.

Configure settings in `FCP_TonkaPatch.ini`.

## Building

Requires CMake 3.28 or newer, Git, and Visual Studio 2026 with the C++ tools, Windows SDK and Clang (ClangCL) components.

```powershell
cmake --preset windows-x64-release
cmake --build --preset windows-x64-release
cmake --install build/x64 --config Release --prefix out
```

## Acknowledgements

- [PlayDay](https://github.com/playday3008) for [PatchFix](https://github.com/playday3008/PatchFix).
- [ThirteenAG](https://github.com/ThirteenAG) for [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader)
- [cursey](https://github.com/cursey) for [safetyhook](https://github.com/cursey/safetyhook).
- [metayeti](https://github.com/metayeti) for [mINI](https://github.com/metayeti/mINI).
- [gabime](https://github.com/gabime) for [spdlog](https://github.com/gabime/spdlog).
