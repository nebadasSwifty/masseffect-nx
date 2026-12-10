**The project is closed for family reasons. This is the last release. Thank you all for your kind words and support!**
Anyone is welcome to continue the development in forks: the code stays here under its licences.

**Проект закрыт по семейным обстоятельствам. Это последний релиз. Спасибо всем за добрые слова и поддержку!**
Разработку можно свободно продолжать в форках: код остаётся здесь под своими лицензиями.

Native port of Mass Effect (Xbox 360) for Nintendo Switch and Nintendo Switch 2 (experimental, kaiHEN).

| File | Console | Disc | Run on a console |
|---|---|---|---|
| `masseffect-nx.nro` | Switch 1 | English | no |
| `masseffect-nx-rus.nro` | Switch 1 | Russian (1C) | no |
| `masseffect-nx-switch2.nro` | Switch 2 | English | no |
| `masseffect-nx-rus-switch2.nro` | Switch 2 | Russian (1C) | yes |

The Switch 1 builds that were tested on a console are in [v0.2.1](https://github.com/nebadasSwifty/masseffect-nx/releases/tag/v0.2.1).
Get your package from [the installer](https://nebadasSwifty.github.io/masseffect-nx/): choose your console there.

### What's Changed in v0.3.0

This release merges [Mass Effect Cinnamon](https://github.com/jvankooo/masseffect-cinnamon) by jvankooo (details:
[docs/optimisation.md](docs/optimisation.md)). On stock clocks in handheld mode it measured a mean of 28.9 FPS, 79 % of
10-second blocks at 29-30 FPS and none below 20 (English edition).

**Performance**
- The scene renders at 720x400 (was 960x544), with FXAA before the FSR upscale.
- The game's own 2x MSAA and predicated tiling are off: the scene is drawn once per frame instead of twice.
- The game no longer builds its depth prepass; small static meshes get a size-based draw distance; texture updates are
  recorded inside the frame instead of splitting it.
- Cheaper character shadows, fewer simultaneous combat effects, less frequent garbage collection (game config values).
- Handheld: the official GPU 460.8 MHz profile with the memory at 1600 MHz (not an overclock).
- Shaders are prepared before play behind a "PREPARING SHADERS" screen (a minute or two after a shader package update,
  seconds afterwards) instead of compiling in the background while you play.

**Fixes**
- Lens flares and light glows no longer shine through rocks and characters.

**New**
- Gyro aiming while ZL is held (`input_gyro`; sensitivity on L + R + X / Y).
- `achievements/names.toml` next to the unlock file, with every achievement's name, description and gamerscore in the
  game's languages, for store front-ends such as PortZone (#9).
- The NRO and the shader tools build on Windows (`tools/build_nro.ps1`, docs/building.md).

**Switch 2** (new, experimental): built with the ounce devkit, 1080p output, up to 60 FPS, its own settings
(`masseffect-switch2.toml`). Details: [docs/switch2.md](docs/switch2.md).

**How to update:** build the package again in [the installer](https://nebadasSwifty.github.io/masseffect-nx/) and replace
the files on the SD card, **including `masseffect.toml`** (the old one keeps 960x544 and the old settings).


### What's Changed in v0.2.1

**Please rebuild your shader package.** Packages made with the browser installer before this release missed shaders:
the values in the settings menu and the bar under its title did not draw, and two other game shaders were missing.

- **Installer:** builds every shader of your discs (31,128 of 31,128 on the Russian release with both DLC). It no longer
  skips shaders it cannot make: it retries once and otherwise stops with an error instead of writing an incomplete
  package. Fixed the browser shader translator crashing after many shaders on computers with few CPU cores.
- **Installer:** can install the full NSP straight to the console over USB from Chrome or Edge (Sphaira, Install ->
  USB); nothing is saved on the computer.
- **New companion app for macOS:** [Switch USB Installer](https://github.com/nebadasSwifty/switch-usb-installer) - drag
  an NSP onto it to install it over USB with Sphaira.
- The game itself is the same as v0.2.0.

**How to update:** open [the installer](https://nebadasSwifty.github.io/masseffect-nx/) again and build the package from
your discs, then replace the files on the SD card (at least `masseffect_shaders.mesp` and `masseffect_shaders.mesp.idx`),
or install the new full NSP.

### What's Changed in v0.2.0

**Performance**
- The scene renders at 960x544 and is upscaled to 720p with AMD FSR 1 (sharper than plain scaling at the same cost).
  Most locations now hold 30 fps; the heaviest scenes (Eden Prime after the opening cutscene, large fights) run at 20-26 fps.
- Large CPU and GPU savings in the renderer and the game code: native audio mixing and resampling (NEON), shader constants
  updated per changed vector, vertex data reused across frames, texture sign handling folded into shaders, much cheaper
  EDRAM emulation, fewer per-draw allocations, lighter kernel waits.
- Per-edition shader prewarm list: the game's pipelines are compiled in the background (from 25 s after launch), so the
  0.5-1 s stalls on the first visit of a place are gone.

**Stability**
- Fixed hangs and crashes at start: "Disc Read Error", a frozen intro / BioWare logo, a black screen. Cause: the first
  launch (no shader cache yet) compiled thousands of shaders while the game was loading, and the console ran out of
  system resources. The game now also leaves 64 MB more memory to the system.
- The screen no longer freezes on the intro when the console briefly refuses a frame.
- Long sessions no longer crash on memory fragmentation (shader cache saving, texture uploads); the shader memory use
  is about 200 MB lower.

**Image**
- Fixed missing letters in terminals, dialogues and the autosave label; characters "vanishing" on fast camera turns;
  the black start screen; Shepard rendered black.

**Controls and audio**
- Nintendo Switch button names in the game texts and the Switch layout in the decryption mini-game.
- Rumble on both Joy-Cons, scaled to the game's motor speeds.
- Experimental touch screen (handheld): drag to turn the camera, tap a dialogue option to pick it.
- Fixed a constant buzz that could replace music (XMA loops).

**Installation**
- Installable full NSP per edition (Russian and English install side by side, separate saves): the browser installer
  can build it from your own discs.
- Russian two-disc merge verified on real discs. The unused, broken `GlobalTlk_ES.xxx` of the Russian discs is now a
  short note instead of a "re-dump your discs" warning.

**Known issues**
- Pressing HOME during the first ~30 seconds after launch, while the game is loading, can freeze the console. Wait until
  the main menu.
- Rarely (about 1 launch in 10) the game can stop at the intro. Close it and start it again.
- Sysmodules and overlays use the same system memory the game's display and file access need; with many of them
  installed, the risk of the issues above grows.

### What's Changed in v0.1.3
- **Russian Edition Support**: Added full support for the Russian release (1C) with complete Russian voiceover and translated text.
- **Multi-Disc ISO Support**: The web installer now supports multi-disc ISO dumps (Disc 1 + Disc 2) and automatically combines packages.
- **Bilingual Interface**: Added an English / Russian language toggle to the web installer.

- `masseffect-nx.nro`: application for `/switch/masseffect-nx/` (English edition).
- `masseffect-nx-rus.nro`: the same for the Russian edition (1C); rename it to `masseffect-nx.nro` in its folder, or let the installer do it.
- `masseffect_prewarm_list-en.bin`, `masseffect_prewarm_list-ru.bin`: per-edition shader prewarm lists (the installer adds the right one as `masseffect_prewarm_list.bin`).
- `masseffect-nx-forwarder.nsp`: installable HOME menu launcher, 39-bit full application mode. Requires the NRO, game files and shaders on SD.
- `masseffect-nx-starter.zip`: extract into the SD card root; contains the NRO, default settings and NSP launcher.
- `SHA256SUMS`: checksums of the release downloads.

Create the game and shader package from your own supported Xbox 360 disc at [the browser installer](https://nebadasSwifty.github.io/masseffect-nx/), then extract its ZIP into `sdmc:/switch/`.

Supported editions: **Mass Effect (USA, Europe) (En,Es,Pl) (Rev 1)** and **Mass Effect (Russian Edition - 1C)**. The port needs custom firmware. No Xbox game data or prebuilt game shaders are included. Performance and remaining issues are documented in the repository.
