Built from @COMMIT@ on `main`.

## What's New

- **Faster on Windows:** the game now uses AVX2 when your processor has it. A heavy scene went from 21–25 to about 30 fps on a test PC.
- **Fixed** characters vanishing in some cutscenes.
- **Fixed** a rare gap in the background of the game's windows.
- **Better bug reports:** `dq8.log` now records hardware and performance. It stays on your computer.
- **Updating:** open the new launcher and press **Build again**. It takes about as long as the first build.
- **No Mac download:** use release `aa84ff2` or `4c101fc` (Intel only), or build from source.

Full list in [CHANGELOG.md](https://github.com/NathanMaia/DQ8-Recompiled/blob/main/CHANGELOG.md).

## Download and play

You need your own disc image of the North American release (SLUS-21207); nothing from the game is in these files.

| Your computer | Download |
| --- | --- |
| Windows | `DQ8Recomp-@VERSION@-Windows-x86_64.zip` |
| Linux x86-64 | `DQ8Recomp-@VERSION@-Linux-x86_64.AppImage` or `.tar.gz` |
| Linux ARM64 | `DQ8Recomp-@VERSION@-Linux-arm64.AppImage` or `.tar.gz` |

1. Extract the archive and open **DQ8Recomp Launcher** (`dq8-launcher`). For the AppImage, just `chmod +x` it and open it.
2. Drop your disc image on the window and press **Continue**; **Install for me** adds anything missing.
3. Press **Start building** (about ten minutes the first time, internet needed), then **Play**.

If Windows warns about an unrecognized app, choose **More info**, then **Run anyway**.

---

A free, non-commercial fork of [Sinan-Karakaya/DQ8-Recompiled](https://github.com/Sinan-Karakaya/DQ8-Recompiled); the original work is theirs. Not affiliated with Square Enix or Level-5.

Also attached: the full source (`DQ8Recomp-@VERSION@-source.tar.gz`), FFmpeg's source under the LGPL 2.1 (`@FFMPEG_SOURCE@`) and checksums (`SHA256SUMS.txt`). Third-party licenses are in `payload/licenses`.
