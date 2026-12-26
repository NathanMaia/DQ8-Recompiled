Built from @COMMIT@ on `main`.

## What's New

- **Sharper game art (optional):** the launcher, or the F1 menu inside the game, can now make high definition versions of the text, menus, icons, portraits and maps on your own computer, from your own disc. It takes a few minutes, and a progress bar shows how far it got. It works on Windows and on Linux on x86-64, whose downloads already include the upscaler. Linux on ARM64 is experimental: its download includes the upscaler only when that build passed.
- **Sharper text on Linux:** the HD text no longer needs the Windows fonts; it uses a font included with the project.
- **HD art packs:** on any platform, the launcher's HD art page can export finished HD art as a .zip file and import one made on another computer, even without the upscaler. You can also unzip a pack into the `mods/textures` folder and press **Reload HD art** in the F1 menu. The project does not host or distribute packs; the images are Square Enix's art, enlarged.
- **Updating your HD art:** when a later version improves how it is made, press **Update HD art** to redo only what changed.
- **Controller buttons:** the game's prompts can show Xbox or Nintendo button icons, to match your controller.
- **Sharper textures at an angle:** a new anisotropic filtering setting, up to 16x.
- **Walking diagonally** with the left stick now works as expected.
- **Built to last:** copies of the libraries the game is built from are now kept inside the project, so it does not depend on those libraries' websites staying online. Some downloads, such as FFmpeg and the build tools, are still fetched from their own sites.
- **No Mac download in this release:** GitHub had no macOS machine, Apple silicon or Intel, to build it on. On a Mac, use release `aa84ff2` (Apple silicon or Intel) or `4c101fc` (Intel only), or build from source.

The full list is in [CHANGELOG.md](https://github.com/NathanMaia/DQ8-Recompiled/blob/main/CHANGELOG.md).

This is a modified fork of [Sinan-Karakaya/DQ8-Recompiled](https://github.com/Sinan-Karakaya/DQ8-Recompiled); the original work is theirs. Free and non-commercial. Not affiliated with Square Enix or Level-5.

---

These downloads build Dragon Quest VIII from your own disc: the launcher translates and compiles the game on your computer, and nothing from the game is in them. You need a disc image of the North American release (SLUS-21207).

| Your computer | Download |
| --- | --- |
| Windows | `DQ8Recomp-@VERSION@-Windows-x86_64.zip` |
| Linux on x86-64 (AppImage) | `DQ8Recomp-@VERSION@-Linux-x86_64.AppImage` |
| Linux on ARM64 (AppImage) | `DQ8Recomp-@VERSION@-Linux-arm64.AppImage` |
| Linux on x86-64 (tar.gz) | `DQ8Recomp-@VERSION@-Linux-x86_64.tar.gz` |
| Linux on ARM64 (tar.gz) | `DQ8Recomp-@VERSION@-Linux-arm64.tar.gz` |

1. Unpack it (on Windows, right-click it and choose **Extract All**) and open **DQ8Recomp Launcher**, or `dq8-launcher` on Windows and Linux. The Linux AppImage needs no unpacking: mark it executable (`chmod +x`) and open it. The `.tar.gz` is still available as an alternative.
2. Drop your disc image on its window and go through its pages with **Continue**. If something is missing, such as a C++ compiler, **Install for me** installs it.
3. Press **Start building**. The first build takes about ten minutes on a recent computer, longer with fewer cores; later ones only redo what changed.
4. Press Play.

**Windows** may warn about an unrecognized app: choose **More info**, then **Run anyway**. The build downloads FFmpeg once, so it needs an internet connection.

Also attached:

- `DQ8Recomp-@VERSION@-source.tar.gz`: the source with its submodules, which GitHub's own source archives leave out. It also has the source archives of the libraries it builds from (`thirdparty/archives`) and the upscaler's files (`tools/upscaler`), so these need no download. The HD art upscaler is the exception: the Windows build still takes `vcomp140.dll` from the official Real-ESRGAN download, and the Linux x86-64 download takes the upscaler itself from the official Real-ESRGAN Ubuntu download.
- `@FFMPEG_SOURCE@`: the source of the FFmpeg libraries in the Linux downloads, under the LGPL 2.1.
- `SHA256SUMS.txt`: the SHA-256 of every file.

Each download lists the other projects it carries, with their licenses, in `payload/licenses`.
