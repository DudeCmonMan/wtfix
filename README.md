# wtfix

Performance and quality-of-life fixes for Wartales (Windows, DirectX 11), applied in memory at launch: no game file is
changed.

- NVIDIA DLSS or AMD FSR 3.1 (anti-aliasing or upscaling) in place of the game's TAA, with motion vectors.
- Faster frames: the main render pass drawn with worker threads, cached battle shadows, prop culling, skin joints in
  C.
- Less stutter, and much shorter loads from a hard disk: small game files come from a cache, and textures and models
  stream in, a moment late at times, instead of stopping the game. Streamed images are decoded and the shader list is
  saved on other threads, and windows no longer rebuild the inventory panel beside them.
- Short garbage collections: the search for what is still in use runs on background threads while you play, so
  collections while you play stop the game for a few milliseconds instead of tens; fewer collections while loading.
- Battle camera, HUD and save-list fixes, an optional frame rate cap, and an in-game settings panel (`Insert`).

## Install

- Download the zip from the latest release.
- Drag and drop its contents into your Wartales folder (in Steam: right-click Wartales > Manage > Browse local files).
- `winmm.dll` and `wtfix-README.txt` go next to `Wartales.exe`; everything else goes in a `wtfix` folder there.

Reinstalling or updating: delete the `wtfix` folder first (keep a copy of `wtfix/wtfix.ini` if you changed settings).

## Settings

- Press `Insert` in game to open the settings panel.
- `wtfix/wtfix.ini` switches each fix on or off and holds its settings.
- Logs go to `wtfix/logs`.

## File cache

- At the first start, wtfix offers to build its cache of small game files. It takes a few seconds on an SSD and could
  take up to a few minutes on a hard drive. Skip it and the cache fills as you play; wtfix offers again at the next
  start unless you tick "Do not ask again".
- It takes about 370 MB of memory and of disk space (`wtfix/cache`). `memory_cap` under `[cache]` in
  `wtfix/wtfix.ini` limits it: 512 MB or more is recommended, 400 is the least, -1 turns it off.
- After a game update that changes many files the offer comes back; a build reads only new or changed files. You can
  build the cache at any time from the settings panel, as after updating wtfix with the offer turned off.

## Uninstall

- Delete `winmm.dll`, `wtfix-README.txt` and the `wtfix` folder.

## Requirements

- DirectX 11 only: launched with Steam's "Wartales (OpenGL)" option, the game closes with a message saying so.
- Upscaling needs the game's anti-aliasing on. NVIDIA RTX GPUs get NVIDIA DLSS or AMD FSR 3.1 (DLSS by default);
  other GPUs get FSR.

## Credits

AMD FSR 3.1 on DirectX 11 is AMD's FidelityFX SDK with metarutaiga's DirectX 11 backend
([FidelityFX-SDK-DX11](https://github.com/metarutaiga/FidelityFX-SDK-DX11)) and MapleHinata's fixes
([FidelityFX-SDK](https://github.com/MapleHinata/FidelityFX-SDK)), the port
[OptiScaler](https://github.com/optiscaler/OptiScaler) uses.

## License

GPL-3.0 (`LICENSE`), with an additional permission for NVIDIA's DLSS libraries (`LICENSE-EXCEPTION`). Dear ImGui and
AMD's FidelityFX SDK are MIT. Not affiliated with Shiro Games, NVIDIA or AMD.
