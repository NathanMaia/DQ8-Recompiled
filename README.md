# DQ8Recomp

> **This is a modified fork** of [Sinan-Karakaya/DQ8-Recompiled](https://github.com/Sinan-Karakaya/DQ8-Recompiled),
> the original recompilation project by [Sinan Karakaya](https://github.com/Sinan-Karakaya). All credit
> for the original work goes to its author. This fork is maintained at
> [NathanMaia/DQ8-Recompiled](https://github.com/NathanMaia/DQ8-Recompiled); the download, clone and
> release links below point there.

<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

An experimental native port of **Dragon Quest VIII: Journey of the Cursed King**
for PlayStation 2, built with [PS2Recomp](https://github.com/ran-j/PS2Recomp).
The game's MIPS code is translated to C++ locally and linked to a runtime that
implements the PS2 services it uses. Graphics use SDL3 GPU or a software reference
renderer.

**This is a development project, not a finished port.** The NTSC-U version
(`SLUS_212.07`) boots, loads saves, and reaches field gameplay, with sound from
the game's own drivers. Sustained playable performance and full-game
compatibility are still in progress. The PAL configuration is incomplete.

## Play it

You need:

- a computer running Windows, macOS or Linux, with about 8 GB of free space;
- a disc image (an `.iso` file) made from your own copy of the North American
  release of the game (SLUS-21207).

Nothing from the game is downloaded: the launcher builds the game on your
computer, from your disc.

1. Open the [latest release](https://github.com/NathanMaia/DQ8-Recompiled/releases/latest),
   scroll down to **Assets**, and click the file for your computer to download it:

   | Your computer | File to download |
   | --- | --- |
   | Windows | `DQ8Recomp-…-Windows-x86_64.zip` |
   | Mac with Apple silicon (M1 or newer) | `DQ8Recomp-…-macOS-arm64.zip` (not in recent releases; see the release notes) |
   | Mac with an Intel processor | `DQ8Recomp-…-macOS-x86_64.zip` (not in recent releases; see the release notes) |
   | Linux on a PC | `DQ8Recomp-…-Linux-x86_64.AppImage` (alternative: `DQ8Recomp-…-Linux-x86_64.tar.gz`) |
   | Linux on ARM | `DQ8Recomp-…-Linux-arm64.AppImage` (alternative: `DQ8Recomp-…-Linux-arm64.tar.gz`) |

   Not sure which Mac you have? In the Apple menu, choose **About This Mac**: "Apple
   M1" or later means Apple silicon, and "Intel" means Intel. The other files in
   the list are for developers.

2. Unpack it, unless it is the Linux AppImage: that one runs as downloaded. On
   Windows, right-click the file and choose **Extract All**: the launcher can't
   run from inside the zip. On macOS, double-click it. On Linux, use your file
   manager's **Extract** (for the `.tar.gz`).

3. Open the launcher.
   - **Windows:** open `dq8-launcher` in the `DQ8Recomp` folder. If Windows says it
     protected your PC, choose **More info**, then **Run anyway**.
   - **macOS:** the app isn't signed yet, so macOS blocks it. The first time, open
     Terminal, type `xattr -dr com.apple.quarantine ` (with the space at the end),
     drag **DQ8Recomp Launcher** onto the Terminal window, and press Return. That
     unblocks the app and the tools inside it. Then double-click the app.
   - **Linux:** open `dq8-launcher` in the `DQ8Recomp` folder.
   - **Linux AppImage:** mark the file as executable (`chmod +x`), then open it.

4. Drag your disc image onto the launcher's window, and go through its pages with
   **Continue**. If something is missing, such as a C++ compiler, press **Install
   for me**; your computer may ask for your permission.

5. Press **Start building**. The first build takes about ten minutes on a recent
   computer, longer on an older one. Then press **Play**.

Your game files and saves are kept in a `DQ8Recomp` folder in your home folder;
the launcher's **Game folder** page can choose another before you build. To update,
download the latest release again and open it, then build again: your saves,
settings and HD art stay. In the game, **F1** opens the menu for controls,
display and sound. [Running and controls](https://github.com/Sinan-Karakaya/DQ8-Recompiled/wiki/Running)
lists the keyboard and gamepad buttons.

When you run the game through [RecompLauncher](https://recomplauncher.com), the
game, its saves and its settings are kept in the game's `recompdata` folder.
Quiver uses the same folder.

| In the game folder | What it is |
| --- | --- |
| `Extracted_Usa` | The game's data from your disc. Your saves are in `mc0` and `mc1`. |
| `Extracted_Usa/mods` | HD art (`textures`) and HD movies (`movies`), made for you or added by you. |
| `DQ8Recomp-source` | The built game. The files only needed to compile it are deleted after each build. |
| `logs` | `dq8.log` and `launcher.log`, for bug reports. |
| `settings.ini` | The game's settings. |

Movies you put in the older `mods/movies` folder, beside `Extracted_Usa`, still play.

## HD art (optional)

HD art replaces the game's images with versions upscaled by
[Real-ESRGAN](https://github.com/xinntao/Real-ESRGAN). Item icons and portraits
are upscaled by a 50/50 mix of [4x-FSMangaV2](https://openmodeldb.info/models/4x-FSMangaV2)
and [Anime4K](https://github.com/bloc97/Anime4K), with light sharpening. It is made
on your own computer, from your own disc. **Making HD art works on Windows and on
Linux on x86-64.** On Linux on ARM it is experimental: its download includes the
upscaler only when that build passed. The Windows and Linux x86-64 downloads include
the upscaler, so nothing else needs installing; the upscaler runs on your graphics
card through Vulkan, so the card needs working Vulkan drivers.

Start it from the launcher's **HD art** page, or press **F1** in the game and open
the **HD art** page. Both show its progress. Making the art takes a long time, so let
it finish.

HD text, the sharper letters of menus and the HUD, works on Windows and on Linux. On
Linux it uses fonts that come with the project (Liberation Sans and Liberation Serif),
so no system fonts are needed.

You can also move finished HD art between computers as a `.zip` pack: export it and
import it on the launcher's **HD art** page, on any system. Or unzip a pack into the
`mods/textures` folder and press **Reload HD art** in the F1 menu; **Open folder** on
that page shows the folder. The project does not host or distribute packs. The images
are Square Enix's art, enlarged.

Making it from the in-game menu while the game is running can cause stutters.
For smooth play, make it from the launcher with the game closed.

## HD movies (optional)

On Windows, on a processor with AVX2, the **HD movies** page of the launcher and of
the **F1** menu remakes the game's videos in high definition, on your own computer and
from your own disc. Choose the screen shape and the groups of movies, then press
**Make HD movies**. You can stop and continue later. More in
[mods/movies/README.md](mods/movies/README.md).

## Old TV look (optional)

**F1** > **Settings** > **Display** > **CRT filter** draws the picture as an old tube TV
would, in one of five styles that adjust to your screen size. It is off by default.

## Build from source

This repository provides tools, runtime code, and configuration; it does not
provide the game, a BIOS, or a prebuilt game executable. You need your own
lawfully obtained game dump.

```sh
git clone --recurse-submodules https://github.com/NathanMaia/DQ8-Recompiled.git
cd DQ8-Recompiled
```

The submodules `thirdparty/PS2Recomp`, `thirdparty/simde` and `thirdparty/imgui` are declared in `.gitmodules` and point to forks under https://github.com/NathanMaia. The third-party source archives are in `thirdparty/archives`; its README.md lists them with their versions and licenses, and describes the SDL3 build into `build/deps`.

Follow the [build guide](https://github.com/Sinan-Karakaya/DQ8-Recompiled/wiki/Building)
to generate the game code and build the runtime. A default CMake build produces a
stub executable, not the game.

- [Running and controls](https://github.com/Sinan-Karakaya/DQ8-Recompiled/wiki/Running)
- [Architecture](https://github.com/Sinan-Karakaya/DQ8-Recompiled/wiki/Architecture)
- [Tests and debugging](https://github.com/Sinan-Karakaya/DQ8-Recompiled/wiki/Testing)
- [Status and priorities](https://github.com/Sinan-Karakaya/DQ8-Recompiled/wiki/Project-Status)

### The launcher from a checkout

The launcher checks the disc, copies its files, translates and compiles the game,
and starts it. From a checkout, it uses the tools on your machine, and can
install what is missing:

```sh
cmake -S tools/launcher -B build/launcher -G Ninja
cmake --build build/launcher
```

Then open `build/launcher/DQ8Recomp Launcher.app` on macOS, or run
`build/launcher/dq8-launcher` on Linux and Windows. `dq8-launcher --build --disc
<image.iso>` runs the same build without the window.

Each push to `main` is published to
[Releases](https://github.com/NathanMaia/DQ8-Recompiled/releases), named by
its commit's short hash. A release download carries everything the build needs
(the source, CMake, Ninja, Python, SDL3, FFmpeg and the libraries the build
would fetch) except a C++ compiler, which no release may include; the launcher
installs that through the system: Apple's Command Line Tools on macOS, Visual
Studio Build Tools on Windows, the distribution's packages on Linux.
`python3 tools/launcher/payload.py --out build/payload` assembles a release's
payload, as the Release workflow does for each platform: Windows on x86-64, Linux on x86-64 and ARM64.

## Contributing

See [CONTRIBUTE.md](CONTRIBUTE.md) for the workflow, testing expectations, and rules
for handling game data. Performance, compatibility, tooling, and documentation
contributions are welcome.

| Directory | Contents |
| --- | --- |
| `src/runtime` | Entry point, overlay dispatch, and game-specific integration |
| `src/gfx` | GS state, memory, trace replay, and SDL GPU renderer |
| `src/ui` | In-game menu (F1): display, sound, controls and quality-of-life settings |
| `config` | Version-specific function maps and recompiler settings |
| `tools` | The launcher, extraction, analysis, code generation, and tests |
| `thirdparty` | Pinned PS2Recomp, SIMDe and Dear ImGui submodules; FidelityFX FSR 1, Anime4K, 4x-FSMangaV2 and Liberation Fonts files kept in the repository; source archives of the fetched dependencies in `thirdparty/archives` |

Documentation is maintained in the
[wiki](https://github.com/Sinan-Karakaya/DQ8-Recompiled/wiki).

## Credits

- **Dragon Quest VIII: Journey of the Cursed King** was developed by Level-5 and
  published by Square Enix. © 2004 Armor Project/Bird Studio/Level-5/Square Enix.
- The original recompilation project is by
  [Sinan Karakaya](https://github.com/Sinan-Karakaya/DQ8-Recompiled).
- It is built on [PS2Recomp](https://github.com/ran-j/PS2Recomp) by ran-j and
  contributors.
- The optional HD art is upscaled with
  [Real-ESRGAN](https://github.com/xinntao/Real-ESRGAN) by Xintao Wang and
  contributors, running on [ncnn](https://github.com/Tencent/ncnn) by Tencent.
- Item icons and portraits are upscaled with 4x-FSMangaV2, by Jacob (as listed on
  [OpenModelDB](https://openmodeldb.info/models/4x-FSMangaV2)), and with
  [Anime4K](https://github.com/bloc97/Anime4K), by bloc97. Both models are kept in
  `thirdparty/` so the project does not depend on their sites staying online.
- The HD text on Linux uses [Liberation Sans and Liberation Serif](https://github.com/liberationfonts/liberation-fonts), by Red Hat, Inc. and contributors, under the SIL Open Font License 1.1.
- The optional CRT filters, apart from Scanlines, are adapted from
  [libretro's slang-shaders](https://github.com/libretro/slang-shaders): Mattias, by
  [Mattias](https://www.shadertoy.com/view/lsB3DV), Hyllian, by Hyllian, NewPixie, by
  Mattias Gustavsson, and CRT-Consumer.
- Scalers, filters and other libraries are credited in [NOTICE](NOTICE).

This is a non-commercial fan project.

## License and attribution

Project code is available under [GNU GPL version 3](LICENSE). Dependencies retain
their own licenses; see [NOTICE](NOTICE). The 4x-FSMangaV2 model in
`thirdparty/fsmangav2` is not under the GPL: it is licensed CC BY-NC-SA 4.0, so it
may be used only non-commercially, and a commercial distribution must remove it.
The Mattias CRT filter is not under the GPL either: its source states no license, and
[NOTICE](NOTICE) says what is assumed.

This is an independent project, unaffiliated with Square Enix, Level-5, or Sony.
Dragon Quest and PlayStation names belong to their respective owners. The project
license grants no rights to the game or its assets.
