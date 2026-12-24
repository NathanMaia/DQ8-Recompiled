Built from @COMMIT@ on `main`.

## What's New

- **No Apple silicon download in this release:** GitHub had no macOS ARM64 machine to build it on. On a Mac with Apple silicon, use release `aa84ff2`, which has it.
- **Easy setup in Quiver and RecompLauncher:** pick your disc image and the launcher builds the game, then starts it from the game's page. Saves, settings and mods stay in the `recompdata` folder.
- **No more console windows on Windows:** opening the launcher, checking the tools, building, cancelling and starting the game no longer flash or leave a command prompt window.
- **Linux AppImage:** Linux gets an AppImage download that runs without unpacking.
- **Build fix for long folder paths on Windows:** one translated function's name is shorter, so the build fits Windows' path limit inside a launcher's folder.

---

These downloads build Dragon Quest VIII from your own disc: the launcher translates and compiles the game on your computer, and nothing from the game is in them. You need a disc image of the North American release (SLUS-21207).

| Your computer | Download |
| --- | --- |
| Mac with an Intel processor | `DQ8Recomp-@VERSION@-macOS-x86_64.zip` |
| Windows | `DQ8Recomp-@VERSION@-Windows-x86_64.zip` |
| Linux on x86-64 (AppImage) | `DQ8Recomp-@VERSION@-Linux-x86_64.AppImage` |
| Linux on ARM64 (AppImage) | `DQ8Recomp-@VERSION@-Linux-arm64.AppImage` |
| Linux on x86-64 (tar.gz) | `DQ8Recomp-@VERSION@-Linux-x86_64.tar.gz` |
| Linux on ARM64 (tar.gz) | `DQ8Recomp-@VERSION@-Linux-arm64.tar.gz` |

1. Unpack it (on Windows, right-click it and choose **Extract All**) and open **DQ8Recomp Launcher**, or `dq8-launcher` on Windows and Linux. The Linux AppImage needs no unpacking: mark it executable (`chmod +x`) and open it. The `.tar.gz` is still available as an alternative.
2. Drop your disc image on its window and go through its pages with **Continue**. If something is missing, such as a C++ compiler, **Install for me** installs it.
3. Press **Start building**. The first build takes about ten minutes on a recent computer, longer with fewer cores; later ones only redo what changed.
4. Press Play.

**macOS** blocks the app the first time, because it isn't signed yet. Open Terminal, type `xattr -dr com.apple.quarantine ` (with the space at the end), drag **DQ8Recomp Launcher** onto the Terminal window, and press Return. That unblocks the app and the tools inside it. Then double-click the app.

**Windows** may warn about an unrecognized app: choose **More info**, then **Run anyway**. The build downloads FFmpeg once, so it needs an internet connection.

Also attached:

- `DQ8Recomp-@VERSION@-source.tar.gz`: the source with its submodules, which GitHub's own source archives leave out.
- `@FFMPEG_SOURCE@`: the source of the FFmpeg libraries in the macOS and Linux downloads, under the LGPL 2.1.
- `SHA256SUMS.txt`: the SHA-256 of every file.

Each download lists the other projects it carries, with their licenses, in `payload/licenses`. On macOS that folder is inside the app.
