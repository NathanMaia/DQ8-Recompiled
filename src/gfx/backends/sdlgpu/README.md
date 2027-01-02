# SDL GPU renderer

Implements the GS backend with SDL3 GPU. The game selects it with `--gs=sdlgpu`;
`--scale=N` controls internal resolution.

| File | Responsibility |
| --- | --- |
| `sdlgpu_backend` | Draw dispatch, pipelines, and render-pass management |
| `sdlgpu_device` | SDL device, window, and GPU resource lifetime |
| `sdlgpu_targets` | Render targets, page ownership, feedback, and readback |
| `sdlgpu_textures` | Texture decoding, caching, and invalidation |
| `sdlgpu_display` | Display composition, and how the picture is fitted into the window |
| `sdlgpu_window` | Display options and the overlay hook the in-game menu (`src/ui`) draws through |
| `sdlgpu_input` | Keyboard and gamepad input, with remappable bindings and controller selection |
| `shaders` | GS drawing, reinterpretation, 8-bit texture expansion, and display shaders |

See the [graphics guide](https://github.com/Sinan-Karakaya/DQ8-Recompiled/wiki/Graphics)
for synchronization rules and limitations, and the
[testing guide](https://github.com/Sinan-Karakaya/DQ8-Recompiled/wiki/Testing)
for the standalone renderer harness.

## 2D smoothing and video enhancement

Both are host-only and never change guest memory.

`smooth_2d` (F1 menu, "Smooth text and portraits") applies to paletted,
point-sampled SPRITE draws from the texture cache: `off`, `bicubic`, `sharp`
(steeper bicubic, the default), `mmpx` and `scalefx`. The first four run in
`gs_draw.frag`. ScaleFX also needs `sdlgpu_scalefx.cpp`, which runs passes 0-3
at texture resolution and redoes them only when the cache entry's serial
changes; `gs_draw.frag` applies the last pass. Partial texture updates compare
16x16 tile hashes so that identical re-uploads keep the serial.

`video_enhance` deblocks and upscales (FSR1 EASU + RCAS) frames that
`GsVideoDetector` recognises as video.

## HD text

`hd_font` (F1 menu, "HD text", or `hdfont on|off` in a `DQ8_UI_SCRIPT`) re-renders
the game's 4-bit text atlas at 4x texel density. The glyphs come from a font rasterised at
run time, so no game font or art is embedded. On Windows, the first usable one of
`cambriab.ttf`, `timesbd.ttf`, `palab.ttf`, `cambria.ttc` or `times.ttf` in
`%SystemRoot%\Fonts` is used, with `seguisym.ttf` for symbols. `DQ8_HD_FONT_FILE` names a
font to use instead of that search. Linux has no such fonts, so when the search finds
nothing and `DQ8_HD_FONT_FILE` is unset, the text and Titles use Liberation Serif Bold
(SIL OFL 1.1), compiled in from `thirdparty/liberation-fonts`. The built-in font has no glyph
for ⇒ ☆ ★ ※ △ ▽, and Linux has no symbol font, so those six keep the original art; the other
symbols are redrawn. Only known atlases are replaced, and only for sprites drawn at 2x or more;
the 2D filter and ScaleFX never apply to them. Off by default.

For trace replays, `DQ8_GFX_REPLAY_HD_FONT=1` turns it on, and
`DQ8_GFX_REPLAY_SMOOTH2D` (`off`, `sharp` or `scalefx`) sets the 2D filter.

The same option also re-renders the menu HUD atlas (256 x 256, 8-bit, at its own
address, recognised by a hash of its declared cells in `gs_hd_hud.cpp`). The digits and
labels of those cells are drawn at 4x in the same system font search, with
`DQ8_HD_HUD_FONT_FILE` as the override. Without a system font (Linux), it uses Liberation
Sans Bold, compiled in from `thirdparty/liberation-fonts`. Only sprites whose texels lie
inside a declared cell, with REPEAT or CLAMP wrap, take the HUD texture. It is filtered
bilinearly over its HD texels, the taps clamped to the sprite's own texel rectangle. The reserved
regions, the button icons and the windows keep the PS2 art because only the declared
cells receive the HD texture, not because of the filter. The HUD texture is built at
most once per frame and kept for each content; without a usable font the PS2 art is kept.

## Hide edge border

`hide_edge_border` in `[display]` (F1 menu, "Hide edge border", or `edgeborder on|off` in a
`DQ8_UI_SCRIPT`) cuts the game's one-pixel black frame from each side of the picture
and stretches the rest over the same rectangle. The cut is `slot.scale` texels per side, so
one native pixel at any internal scale. It applies in the window to the picture for native,
GPU-composed and CPU-composed frames alike, before the filters. A window capture without the
overlay copies that same picture rectangle, so it shows the cut too. The menu overlay, VRAM,
and the headless replay and memory frames are not cut. Off by default.

## CRT filters

`crt_filter` in `[display]` (F1 menu, Display, "CRT filter", or `crt <name>` in a `DQ8_UI_SCRIPT`)
draws the picture as a CRT would show it: `off`, `scanlines`, `mattias`, `hyllian`, `newpixie` or
`consumer`. Off by default; off takes the same path as before and holds no textures.

The filter is the last step before the overlay: the picture is scaled to its rectangle as usual,
then `SdlGpuCrt` (`sdlgpu_crt.h`) writes the filtered one. The menu is never filtered, and a window
capture shows the filter. The number of scan lines is a setting, not a property of the screen or
of the internal scale. Mattias' blur and the mask are sized from the picture's height against 1080,
Consumer's glow and NewPixie's blur from the line count, so the look is the same at any resolution. Below 3 pixels per line the lines fade, and at 2 they are
gone, since they could only show as moire. The HD picture is kept under the lines.

| Key | Script | Range | Default |
| --- | --- | --- | --- |
| `crt_scanlines` | `crtscanlines` | 0 to 200 % | 100 |
| `crt_brightness` | `crtbrightness` | 50 to 150 % | 100 |
| `crt_curvature` | `crtcurvature` | 0 to 100 % | 50 |
| `crt_lines` | `crtlines` | 144 to 480 | 224 |
| `crt_animation` | `crtanimation on\|off` | | off |

Animation runs on the clock, not on frames, and only Scanlines, Mattias and NewPixie use it. When a
filter cannot be made, the plain picture is shown and stderr says so once.

`dq8-crt-tests <filter>` counts the lines and compares the look across resolutions.
`dq8-crt-preview` writes PNGs of a filter over a picture, and times it with `--bench`.

## HD interface art

`hd_textures` (F1 menu, "HD interface art", or `hdtextures on|off` in a `DQ8_UI_SCRIPT`)
draws the regions that an HD texture pack declares at a higher texel density
(`sdlgpu_texpack.h`). Only sprites drawn at 2x or more take a replacement, and only a
sprite that reads a whole region: a sprite that reads part of one keeps the PS2 texels, unless
the region is marked `parcial` and its texture is indexed (T4 or T8). Then the part is drawn from
the replacement, sampled only at the texels it reads (the taps clamp to them, as the HD HUD's do).
The 2D filter and ScaleFX never apply to them, and HD text and the HD HUD keep their precedence.
Off by default.

The pack is a folder with `regioes.txt`, the list of declared regions, and one PNG per region,
`<group>/<key>.png`. The list's origin is `tools/hdtex/regioes.txt`, the copy the upscaler
writes; the same text is built into the code as `kTexturePackBuiltinRegions` (`gs_texture_pack.h`).
The folder is `hd_textures_dir` in `[display]` of `settings.ini`. When that is empty, it is
`mods/textures` beside the game data: `cd_root`, or the ELF's folder when `cd_root` is empty. The
folder is set whatever the option says, so turning the option on in the menu takes effect without
a restart.

A folder with no `regioes.txt` (a clean install) declares the built-in regions, and the log says
so with `[hdtex] regioes.txt not found in ...`. A `regioes.txt` that is there but refused draws
the PS2 textures, and the log reports `[hdtex] texture pack not loaded`; turning the option on
again loads the file once more. `DQ8_HD_TEXTURES_REGIONS` names a regions file instead. When it is
set, a missing file is that error, and the built-in regions are not used.

A region whose PNG is missing when it is first looked for keeps the PS2 texels, and the PNG is not
looked for again until a refresh. `SdlGpuBackend::requestHdTexturePackRefresh()` asks for one, with
no restart. The refresh is taken when the next frame starts. The PNGs that were missing or refused
are looked for again, and the textures already on the GPU stay, so frames that draw them do not
change. When `regioes.txt` has changed since it was read, or was refused, the pack is dropped and
made anew, so the index is read again. A sprite's replacement is chosen when the game submits the
sprite, so a sprite submitted before the refresh is taken keeps its choice, and the refreshed pack
shows from the frame after.

`SdlGpuBackend::requestHdTexturePackReload()` reads the whole pack again, with no restart, for PNGs
that were replaced on disk, which a refresh cannot show while their textures stay on the GPU. The
reload is taken when the next frame starts: the pack is dropped with its textures, and each PNG is
read anew when a sprite next asks for it, so each replacement is uploaded again. A sprite submitted
before the reload keeps the replacement it was given.

`hd_textures_capture = 1` writes each declared region a sprite reads whole, or reads part of
when the region is `parcial`, as RGBA8 (always the whole region), to
`<folder>/_captura/<group>/<key>_<w>x<h>.png`, at any internal resolution. Capture takes its
regions from the same file, or from the built-in ones when the folder has none. The setting sets
the capture folder only when it is on, and then it wins over `DQ8_HD_TEXTURES_CAPTURE`; with it
off, `DQ8_HD_TEXTURES_CAPTURE` still sets it. `tools/hdtex` turns those captures into the pack's
PNGs.

A button style (Xbox or Nintendo, `requestButtonIcons`) also swaps the map regions, group `mapas`, for
their own art: `mapas_xbox/<key>.png` or `mapas_nintendo/<key>.png` in the pack replaces the region that
`mapas/<key>.png` replaces, under the same key. The variant takes over once it is on the GPU. Until then
the base shows only if it is already there, and nothing is asked of it. A missing or refused variant
keeps the base, and Original draws the base alone. The style takes effect at the next presentation, with
no restart, and a refresh looks for the missing variants again, as it does for the base.

## Button icons

`requestButtonIcons` swaps the art of the controller button atlas: the PS2 face
and shoulder cells of its 256x256 texture are overwritten with Xbox- or
Nintendo-style buttons from `gs_button_icons.cpp`, and `Original` restores the
game's own cells. The next presentation applies the request and resets the
texture cache, so the atlas is rebuilt with the new cells. The menu sends it
from the Interface page's button icons setting. Auto follows the controller in
use: the last one that pressed a button or moved past its dead zone, or else the
first one playing the game. PlayStation and GameCube keep the original art,
Switch gets Nintendo's, and every other type gets Xbox's. Auto with no
controller playing the game (none connected, or the chosen one unplugged) keeps
the original art.

The HD pack's map regions (`mapas`) follow the same choice, through their variant folders (see HD
interface art).

## Anisotropic filter

`anisotropic_filter` in `[display]` (F1 menu, "Anisotropic filtering": Off, 2x, 4x, 8x or
16x, or `anisotropic off|2x|4x|8x|16x` in a `DQ8_UI_SCRIPT`) takes more bilinear samples along
the steep axis of a texture's footprint, so a texture seen at a grazing angle stays sharp. Off
by default.

It applies only to 3D triangles, triangle strips and fans with STQ coordinates (PRIM.FST off),
linear filtering and texture mapping on, and an indexed texture (T8, T4, T8H, T4HL or T4HH)
from the texture cache, not a video. The draw must also have the depth test on, with ZTST not
ALWAYS, and draw into a CT32 or CT24 frame buffer. It does not work with mipmaps.

It is off on the framebuffer-fetch path (Apple ARM64 with Metal), which is built without the
anisotropic shader.

Limitation: the texture cache uploads only the texels each triangle reads, so with CLAMP on both
axes the taps are cut to that triangle's own texel rectangle. Near a triangle edge the filter
therefore takes fewer samples than on an unbroken surface, and a plane split into strips shows
less filtering along the seams. REPEAT draws refresh the whole texture and are not cut.

For trace replays, `DQ8_GFX_REPLAY_ANISO=2`, `4`, `8` or `16` sets the level
(`backend_trace_replay.cpp`). Unset, `0` or `off` keeps it off.
