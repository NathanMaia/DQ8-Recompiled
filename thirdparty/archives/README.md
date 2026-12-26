# Third-party source archives

Source archives of third-party dependencies, at the versions pinned by the project's CMake files and by `tools/launcher/payload.py` (SDL3). `index.json` lists one entry per archive:

- `name`, `version`, `file`, `sha256`: identity and SHA-256 of the file stored here.
- `url`: upstream location of the original archive.
- `git`, `tag`: repository and tag as declared in the CMake files (for SDL3, the upstream repository and the release tag in the `payload.py` URL).
- `license`: SPDX expression of what was found in the license files, headers and tags inside the archive, with the library's own license first. Archives with several licenses are listed in full; see their LICENSE or COPYING files.
- `modified`, `original_sha256`: only on the two repacks, `raylib-5.5-trimmed.tar.gz` and `SDL3-3.4.16-trimmed.tar.gz`, described below.

## Packages

The license column is the first id of each `license` expression in `index.json`; the next column lists the others found inside the archive. Paths are relative to the repository root.

| Package | Version | Archive | License | Other licenses in the archive | Used by |
| --- | --- | --- | --- | --- | --- |
| sse2neon | 1.9.1 | `sse2neon-1.9.1.tar.gz` | MIT | none | `cmake/Dq8HostSimd.cmake` (ARM64 only); `thirdparty/PS2Recomp/CMakeLists.txt` (ARM targets only) |
| toml11 | 4.4.0 | `toml11-4.4.0.tar.gz` | MIT | none | `cmake/Dq8Recompiler.cmake`; `thirdparty/PS2Recomp/ps2xRecomp/CMakeLists.txt` |
| ELFIO | 3.12 | `ELFIO-3.12.tar.gz` | MIT | none | `thirdparty/PS2Recomp/ps2xRecomp/CMakeLists.txt` |
| fmt | 12.1.0 | `fmt-12.1.0.tar.gz` | MIT | (MIT OR CC0-1.0), BSD-3-Clause, Python-2.0, LicenseRef-public-domain | `thirdparty/PS2Recomp/ps2xRecomp/CMakeLists.txt` |
| libdwarf | 2.2.0 | `libdwarf-2.2.0.tar.gz` | LGPL-2.1-only | GPL-2.0-only (dwarfdump), BSD-2-Clause, BSD-3-Clause, Apache-2.0, LicenseRef-public-domain | `thirdparty/PS2Recomp/ps2xRecomp/CMakeLists.txt` |
| Rabbitizer | 1.14.3 | `rabbitizer-1.14.3.tar.gz` | MIT | none | `thirdparty/PS2Recomp/ps2xRecomp/CMakeLists.txt` |
| nlohmann_json | 3.11.3 | `nlohmann-json-3.11.3.tar.gz` | MIT | Apache-2.0, CC0-1.0, BSD-3-Clause, GPL-3.0-only, LicenseRef-public-domain | `thirdparty/PS2Recomp/ps2xAnalyzer/CMakeLists.txt` |
| raylib | 5.5, trimmed and modified | `raylib-5.5-trimmed.tar.gz` | Zlib | MIT, (MIT OR Unlicense), (Unlicense OR MIT-0), (WTFPL OR CC0-1.0), WTFPL, (MIT OR CC0-1.0), Apache-2.0, BSD-3-Clause, LGPL-2.1-or-later, HPND, LicenseRef-public-domain | `thirdparty/PS2Recomp/ps2xRuntime/CMakeLists.txt` |
| glslang | 15.4.0 | `glslang-15.4.0.tar.gz` | BSD-3-Clause | BSD-2-Clause, MIT, Apache-2.0, GPL-3.0-or-later WITH Bison-exception-2.2, LicenseRef-NVIDIA-preprocessor | `cmake/Dq8Shaders.cmake`, only when no system glslc, glslangValidator or glslang is found |
| SPIRV-Cross | 1.4.321.0 | `SPIRV-Cross-vulkan-sdk-1.4.321.0.tar.gz` | Apache-2.0 | (Apache-2.0 OR MIT), MIT, CC-BY-4.0, LicenseRef-KhronosFreeUse | `cmake/Dq8Shaders.cmake`, on Apple only, and only when no system spirv-cross is found |
| SDL3 | 3.4.16, trimmed and modified | `SDL3-3.4.16-trimmed.tar.gz` | Zlib | MIT, Apache-2.0, BSD-3-Clause, (GPL-3.0-only OR BSD-3-Clause OR LicenseRef-HIDAPI), SunPro, HPND, Unlicense, BSL-1.0, Unicode-3.0, CC-BY-4.0, LicenseRef-public-domain | not fetched by CMake; built by `tools/launcher/payload.py` (see below) |

The PS2Recomp rows matter only when the recompiler is built: `DQ8_BUILD_PS2RECOMP` turns it on, and `DQ8_LINK_GENERATED` turns that on too. Inside PS2Recomp, `ps2xRecomp`, `ps2xRuntime` and `ps2xAnalyzer` are on by default (`PS2X_BUILD_RECOMP`, `PS2X_BUILD_RUNTIME`, `PS2X_BUILD_ANALYZER`).

## libdwarf

The library's source (`src/lib/libdwarf`) is LGPL version 2.1, and its text, `LGPL.txt`, is in the archive. The archive's GPL-2.0 code is the `dwarfdump` tool (`src/bin/dwarfdump`), as the archive's top-level `COPYING` states. PS2Recomp sets `BUILD_DWARFDUMP`, `BUILD_DWARFGEN` and `BUILD_DWARFEXAMPLE` to OFF, so the build compiles only the library. Keep `LGPL.txt` and `COPYING` with any copy of the library.

## raylib-5.5-trimmed.tar.gz

The `-trimmed` suffix marks this file as a repack of the upstream raylib 5.5 archive without its `raylib-5.5/examples/` and `raylib-5.5/projects/` folders (870 entries). Everything else is kept, including the root folder and `LICENSE`. The repack is deterministic: entries sorted by name, fixed mtime (1731932470), uid and gid 0, and gzip header mtime 0, so the same input always gives the same bytes. `original_sha256` is the SHA-256 of the upstream archive.

raylib's zlib license (`raylib-5.5/LICENSE`) requires that altered source versions be plainly marked as such and not be presented as the original software. This archive is marked by its file name, by `modified: true` and `original_sha256` in `index.json`, and by this section. Its SHA-256 differs from `original_sha256`, so it is not the upstream archive.

The build does not need the removed folders: PS2Recomp's raylib declaration turns `BUILD_EXAMPLES` and `BUILD_GAMES` off, and `payload.py` configures the game from the trimmed copies (`check_pruned`).

## SDL3-3.4.16-trimmed.tar.gz

The `-trimmed` suffix marks this file as a repack of the upstream SDL 3.4.16 release archive without two audio files in `SDL3-3.4.16/test/`: `sample.wav`, a sample from Will Provost's song *The Living Proof*, and `sword.wav`, sword04.wav by Erdie from freesound.org, under CC BY 4.0, which requires attribution. They are left out so that this archive carries no third-party recordings. Nothing in the build reads them: CMake adds `test/` and `examples/` only with `SDL_TESTS` and `SDL_EXAMPLES`, and the build below turns both off. Everything else is kept, including the root folder, `LICENSE.txt` and `test/LICENSE.txt`. `test/LICENSE.txt` is SDL's own text and still describes the two removed files; it is not changed.

The repack is deterministic: entries sorted by name, each keeping its upstream mtime, mode and content, uid and gid 0, and gzip header mtime 0, so the same input always gives the same bytes. It has 2181 entries, the upstream archive 2183. `original_sha256` is the SHA-256 of the upstream archive. Its SHA-256 differs from that, so it is not the upstream archive.

## Use in the build

`cmake/Dq8Archives.cmake` declares every package in `index.json` with FetchContent. The top-level `CMakeLists.txt` includes it before any other declaration of these names, and so do the modules that fetch them (`cmake/Dq8HostSimd.cmake`, `cmake/Dq8Recompiler.cmake`, `cmake/Dq8Shaders.cmake`). For each package:

- If its archive is in `DQ8_ARCHIVES_DIR` (a cache variable, default: this folder), FetchContent unpacks it with `URL_HASH SHA256=` taken from `index.json`, so a file with other bytes stops the configure.
- Otherwise the package is cloned from `git` at `tag`, shallow. toml11 is cloned without submodules, because its tests and docs carry submodules whose paths run past Windows' 260-character limit.
- `sdl3` is skipped: CMake does not fetch it.
- A `FETCHCONTENT_SOURCE_DIR_<NAME>` set by the caller still takes precedence, as in any FetchContent declaration.

Declaring a package downloads nothing; fetching runs when a module calls `FetchContent_MakeAvailable` for it.

`payload.py` configures the recompiler and the game with `-DDQ8_ARCHIVES_DIR` set to this folder, and copies the sources they fetch into the release's `fetch/` folder. A release's game build reads that folder through `FETCHCONTENT_SOURCE_DIR_*` (`tools/launcher/launcher_payload.cpp`), not this one. The source release (`DQ8Recomp-<version>-source.tar.gz`) includes this folder.

## SDL3 in build/deps

SDL3 is not a FetchContent package. `tools/launcher/payload.py` builds it into the payload's `deps/` folder, which a release unpacks as `build/deps`. A checkout's game build reads `build/deps` when that folder exists: the launcher passes it as `CMAKE_PREFIX_PATH` (`tools/launcher/launcher_pipeline.cpp`), and `src/gfx/CMakeLists.txt` looks for SDL3 3.2 or later as a CMake config package, then through pkg-config. Without SDL3 the game builds without the hardware GS backend.

`payload.py` takes the trimmed copy above when its bytes match `SDL3_COPY`; otherwise it downloads the upstream archive from the URL pinned as `SDL3`. The commands are those of `build_sdl3` in `tools/launcher/payload.py`. Run them from the repository root, in bash, after checking the archive's SHA-256 (`sha256sum`; `shasum -a 256` on macOS):

```sh
mkdir -p build
echo "d613bac91d02b98b5a89b083cd6463f69757634aa1a8cdd4f754058dff5bfd76  thirdparty/archives/SDL3-3.4.16-trimmed.tar.gz" | sha256sum -c -
tar -xzf thirdparty/archives/SDL3-3.4.16-trimmed.tar.gz -C build
mv build/SDL3-3.4.16 build/SDL3-src
cmake -S build/SDL3-src -B build/SDL3-build -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$PWD/build/deps" -DSDL_SHARED=OFF -DSDL_STATIC=ON \
    -DSDL_TESTS=OFF -DSDL_TEST_LIBRARY=OFF -DSDL_EXAMPLES=OFF \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON
cmake --build build/SDL3-build --parallel
cmake --install build/SDL3-build
```

The CI jobs in `.github/workflows/build.yml` build SDL into `$RUNNER_TEMP/sdl` with other options, and do not use `build/deps`.

## Not kept in this folder

- **Real-ESRGAN for Linux.** `payload.py` downloads the official Ubuntu release zip, pinned by SHA-256, for the Linux x86-64 payload (`tools/upscaler` keeps only the Windows program and the models). The Linux ARM64 build compiles it from pinned source (`tools/upscaler/build-linux.sh`).
- **FFmpeg.** `tools/launcher/payload.py` pins FFmpeg 7.1.5 by SHA-256, downloads it from ffmpeg.org, and builds it for Linux and macOS payloads as a shared library whose only codecs are the MPEG-2 decoder and parser. Release sources also publish FFmpeg's source tarball (`.github/workflows/release.yml`). Windows payloads carry no FFmpeg: PS2Recomp's `ps2xRuntime` CMake downloads a prebuilt FFmpeg from GitHub, pinned by SHA-256, when the Windows build runs.
- **Microsoft tools.** The Visual Studio Build Tools (compiler and Windows SDK), which the launcher installs with winget (`tools/launcher/launcher_tools.cpp`), and the Visual C++ runtime that `release.yml` copies beside the Windows launcher from the runner. The exception is `vcomp140.dll`, the OpenMP runtime of the upscaler. It is Microsoft's file, so the repository does not keep it: `payload.py` takes it from the upscaler's release zip, pinned whole.
- **Python and Pillow.** `payload.py` downloads python-build-standalone 3.12.15 (macOS and Linux), python.org's NuGet package of Python 3.12.10 (Windows), the Pillow 13.0.0 wheels from PyPI (Windows and Linux x86-64, and Linux ARM64 when its upscaler is built), and CMake 4.4.4, Ninja 1.13.2 and pkgconf 3.0.7 wheels from PyPI.
- **AppImage runtime.** `tools/appimage/build-appimage.sh` downloads type2-runtime (release 20251108) from GitHub and checks it against the pins in `tools/appimage/runtime.lock`.
- **Git submodules.** `thirdparty/PS2Recomp`, `thirdparty/simde` and `thirdparty/imgui` are declared in `.gitmodules`, not kept as archives.

## Rules that apply here

- `.gitattributes` marks `*.tar.gz` here as binary, so Git stores the bytes unchanged.
- `tools/check_source_distribution.py` rejects archives as game payloads, except the exact paths and SHA-256 values listed in its `ALLOWED_PAYLOADS`. Each archive here has an entry.
- `tools/tests/test_archives.py` checks the hashes, the 50 MB size limit, the allowlist, the SDL3 hash against `payload.py`, `git` and `tag` against the CMake files, the license of each archive against the members and text that show each id, and the two repacks (raylib and SDL3).
- `payload.py` leaves these archives out of the player's copy of `source/`; the source release keeps them.
