Built from @COMMIT@ on `main`.

## What's New

- **RecompLauncher support and Linux AppImage:** The game can run through [RecompLauncher](https://recomplauncher.com), which keeps its game files, saves and settings in the `recompdata` folder. Linux also gets an **AppImage** download that runs without unpacking.
- **Much sharper videos with a quality slider:** Cutscenes and opening videos now look significantly clearer and cleaner, with less blockiness and better colors. You can pick how strong the enhancement is (from **Off** up to **Ultra**) using the new **Video quality** slider in both the launcher and the in-game menu (**F1 → Display → Picture**).
- **Optional HD video replacements:** If you have upscaled versions of the game's movies, you can drop them into `mods/movies/` and turn on **HD replacement videos** to play them automatically. If a video is missing or the option is off, the game seamlessly falls back to the original disc movie.
- **No more audio static during drops or pauses:** Fixed an issue that could cause loud static noise in videos or menus when the game paused, loaded, or briefly slowed down.
- **Sky and sun visual fix:** Fixed a visual seam/line artifact around the sun glow in the sky.
- **Smoother effects and menus:** Improved performance during heavy battle effects and when 3D character previews appear on top of 2D menus (such as equipping items in the inventory).
- **Safer debug tools:** Debug shortcuts (quick savestates and capture tools) are now hidden behind the **Debug mode** checkbox in the settings menu and ask before restarting the game so they don't interfere with normal play.
- **Faster builds & reliability fixes:** Fixed a build step that could hang when preparing video shaders, and fixed graphics test checks so the full test suite passes cleanly.

---

These downloads build Dragon Quest VIII from your own disc: the launcher translates and compiles the game on your computer, and nothing from the game is in them. You need a disc image of the North American release (SLUS-21207).

| Your computer | Download |
| --- | --- |
| Mac with Apple silicon | `DQ8Recomp-@VERSION@-macOS-arm64.zip` |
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
