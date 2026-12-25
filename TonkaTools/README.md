# FCP_TonkaTools

Load Far Cry Primal mod packs in a configurable order without replacing the game's archives.

## Installation & Config

Place `FCP_TonkaTools.asi` and `FCP_TonkaTools.ini` beside `FCPrimal.exe` with Ultimate ASI Loader. TonkaPatch is not required.

Put each pack in its own folder under `data_win32\TonkaTools`. Use game-relative loose files or a FAT/DAT pair named after the folder. A matching archive takes precedence over loose files. Flat FAT/DAT pairs are also supported.

Launch once to discover packs. Move whole sections in `FCP_TonkaTools.ini` to change priority. The first enabled pack wins conflicting files or fields. Check `FCP_TonkaTools.log` for conflicts. Restart after changes.

An optional `pack.ini` can set the display name and suggest an initial position using folder IDs. Existing sections keep their order.

```ini
[Pack]
Name=Bloodier Combat
Description=Increase combat blood effects.
Before=combat_overhaul
Enabled=true
```

## Importing FCModInstaller mods

Use Python 3.11 or newer to import a standalone A3 or split a collection into individual packs. Run these examples from the game folder with the source files in the current directory.

```powershell
python tools/import_a3.py example.a3 -o data_win32/TonkaTools
python tools/import_a3.py _FCP_Wenja.bin --list
python tools/import_a3.py _FCP_Wenja.bin -o data_win32/TonkaTools --only "Free Skills.a3"
python tools/import_a3.py _FCP_Wenja.bin -o data_win32/TonkaTools --viewmodel-fov 90
```

Choose one import command. Use `--only` to enable a specific pack or omit it to keep the collection defaults. Existing packs are never overwritten. Omit `--viewmodel-fov` to skip that option or choose 75–120 in steps of 5.

For Wenja translations, import directly into `data_win32/TonkaTools` or pass `--data-dir "D:\Games\Far Cry Primal\data_win32"` when staging elsewhere. Keep each generated `.tonka-fcb` file with its pack.

Enable **Languages Wenja** for Script Loader, Spawner and Time Scale Changer. Selecting any of these with `--only` also imports Languages Wenja from the collection if missing. Each script works independently. Script Loader runs your game-folder `script.lua` on F7. Only enable scripts you trust.

## Building

From this directory with Visual Studio 2026 and ClangCL:

```powershell
cmake -S . -B ../build/tt -G "Visual Studio 18 2026" -A x64 -T ClangCL
cmake --build ../build/tt --config Release
ctest --test-dir ../build/tt -C Release
cmake --install ../build/tt --config Release --prefix ../out/FCP_TonkaTools
```

## Acknowledgements

- [ThirteenAG](https://github.com/ThirteenAG) for [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader).
- [metayeti](https://github.com/metayeti) for [mINI](https://github.com/metayeti/mINI).
- [gabime](https://github.com/gabime) for [spdlog](https://github.com/gabime/spdlog).
