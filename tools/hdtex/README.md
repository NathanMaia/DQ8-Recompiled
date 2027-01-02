# HD texture upscaler

Offline helper that turns raw GS texture captures into 4x HD cell images for
the texture pack. It uses Pillow and `realesrgan-ncnn-vulkan`, with the models listed under
Models. The repository
stores no game data; captures and outputs stay outside it.

## Input and output

- Input: `<captura>/<grupo>/<chave>_<w>x<h>.png`, a raw RGBA region with
  alpha 0..255, as the game writes it. The game holds alpha on the GS scale,
  0..0x80, and writes it as 0..255 (0x80 becomes 255). A region with any texel
  above GS alpha 0x80 is not written at all: the game logs `hd texture capture:
  ... alpha above 0x80` once, and that region is missing from the capture, so it
  cannot reach the package. Every other region is written as before.
  A capture is always a whole cell. The game captures a region when a sprite reads
  all of it, or, for a cell marked `parcial`, when a sprite reads part of it (the
  capture then holds the whole cell). A cell without the mark is not captured for a
  part read, so a part of a cell never reaches the package.
- Output: `<saida>/<grupo>/<chave>.png`, RGBA 8-bit, `((w+2)*4) x ((h+2)*4)`.
  A 1-texel border replicates the region edge.

## Pipeline (per capture)

1. Colour bleed: alpha-0 texels take the alpha-weighted mean colour of their
   known neighbours, filled ring by ring. Transparent pixels cannot leave dark
   or bright halos.
2. Padding: 8 texels of replicated edge on every side, so the model has context.
3. Upscale: RGB only, one `realesrgan-ncnn-vulkan` call per group folder, except
   for recipe 2 (see below). Before
   the colour fix, the model's mean colour is compared with the source on every
   texel with alpha above 0, each weighted by its alpha, so alpha 0 is ignored. A
   mean error above 36 (per channel, 0..255) fails that item. A black or
   colour-shifted output over partial alpha fails as well.
4. Alpha: bicubic 4x, clamped to the local 5x5 min/max of the source alpha.
   Neighbourhoods that are fully transparent or fully opaque stay exactly 0 or 255.
   For a group named with `--model-alpha`, the model's grey 4x output replaces the
   bicubic result before the same clamp.
5. Colour fix: the model's mean colour per texel is moved onto the source texel
   colour. The model keeps its detail, and its low-frequency colour does not drift.
6. Crop: the padded result is cropped to the output size above.

Captures whose output already exists are skipped. `--force` redoes them.
Each output is written to a `.partial` file and renamed when complete. An item
that fails (unreadable or broken PNG, wrong size, colour check) is reported as an
error; the other items of the batch are still written.

## Recipe 2

Recipe 2 makes the item icons and the portraits: the groups `icones` and `retratos`.
For these groups the steps differ from the ones above: no colour bleed (step 1), no
alpha clamp (step 4) and no colour correction (step 5); the colour check limits are 33
for FSMangaV2 and 11 for Anime4K. The upscale step also differs from step 3:

- Each padded RGB input is upscaled by 4x-FSMangaV2 and by Anime4K. Anime4K's model is 2x,
  so it runs twice to reach 4x (see `thirdparty/anime4k/README.md`). Its result is sharpened
  lightly (PIL UnsharpMask: radius 2.5, percent 40, threshold 1), and then the two results are
  mixed 50/50. The sharpening is on the Anime4K branch only, not on the mix.

The other groups keep the Real-ESRGAN recipe of step 3.

Every PNG the generator saves carries a `tEXt` chunk `hdtex-receita` with the value
`2`. The PNGs of `icones` and `retratos`, and of the items with the key
`cb8874eb4e6866c8` (the syscmd2 sheet, group `paineis`), need it to count as
finished: one without the mark is made again, so a package made by recipe 1 is
redone for those items on the next run. The value is
`RECEITA_MARCA` in `receitas_comum.py`.

## Recipe of the package

`status.txt` holds the recipe of the package, `RECEITA_PACOTE` in `receitas_comum.py`, which
is 3. Recipe 3 added images (the Battle Records backgrounds, the monster portraits, the 17
full screens of `telas` and a few more) and changed no finished one, so the mark stayed at 2.
The four control screens of `telas` (opm01, opm02, opm03, torisetsu) also carry their PS2 pad,
composed from the PS2 layers of `controles/` by `com_ps2` (receitas_controles.py) before
receitas_mapas saves them. They are new in recipe 3 too, so the mark stays at 2.
The game and the launcher offer "Update HD art" for a finished package with a lower number
(`kRecipe` in `src/ui/hdart_job.h`),
and the run then makes only what is missing. The mark is the package recipe that last changed
the marked art: the next time that art changes, both numbers become the same one, 4 or more.

## Models

The recipes use these models. Each one is kept with its license:

| Model | Folder | License |
| --- | --- | --- |
| `realesrgan-x4plus`, `realesrgan-x4plus-anime` | the `--modelos` folder | BSD 3-Clause |
| `4x-FSMangaV2` (recipe 2) | `thirdparty/fsmangav2/models` | CC BY-NC-SA 4.0, non-commercial |
| `anime4k-x2-vl` (recipe 2) | `thirdparty/anime4k/models` | MIT |

`4x-FSMangaV2` is not covered by the project's GPL 3 and may be used only
non-commercially; a commercial distribution must remove `thirdparty/fsmangav2`.
Each model folder has a README with its origin, its checksums and how to run it
with `realesrgan-ncnn-vulkan`.

The converters run from the repository root:

```
python -B tools/hdtex/converter_fsmangav2.py --pth <fsm.pth> --topologia thirdparty/fsmangav2/models/4x-FSMangaV2.param --saida thirdparty/fsmangav2/models
python -B tools/hdtex/converter_anime4k.py
```

`converter_fsmangav2.py` needs the original `fsm.pth`, which is not in the
repository, and only the Python standard library. `converter_anime4k.py` reads
`thirdparty/anime4k/Anime4K_Upscale_CNN_x2_VL.glsl` and writes
`thirdparty/anime4k/models`, unless `--glsl` or `--saida` says otherwise. Their tests:

```
python -B -m unittest discover -s tools/hdtex -p "test_converter_*.py"
```

## Usage

```
python hdtex_upscale.py <captura> <saida> --upscaler <realesrgan-ncnn-vulkan.exe> [--model realesrgan-x4plus-anime] [-m <pasta models>] [--force] [--regions regioes.txt] [--model-alpha GRUPO ...]
```

`-m` defaults to a `models` folder next to the executable. All paths are made
absolute before the upscaler runs.

`--model-alpha GRUPO` may be repeated. For each group it names, the alpha is also
upscaled by the model: the padded alpha is written into the same batch as a grey
RGB image, `<nome>_a.png`, and the model's grey answer replaces the bicubic alpha
(step 4). The 5x5 min/max clamp still applies, so a fully transparent neighbourhood
stays 0 and a fully opaque one stays 255. Without the option the batch holds only
the RGB inputs, and the output is the same as before. A group that `regioes.txt`
does not declare is reported as a warning.

## regioes.txt

Line 1 is `version 1`; a UTF-8 BOM before it is allowed. Every other line that
has fields declares one grid of regions, with 10 fields and an optional eleventh:

```
<grupo> <texW> <texH> <x> <y> <w> <h> <cellW> <cellH> <linear|nearest> [parcial]
```

The eleventh field, when present, must be `parcial` (any other value skips the line).
It marks every cell of its line: a sprite that reads part of such a cell, in an indexed
texture, is drawn from the replacement, sampled only at the texels it reads. Its key is
still the whole cell's, and a capture of such a part read is the whole cell.

A `#` starts a comment, anywhere on a line. Empty lines are ignored. The rules
are those of the C++ loader in `src/gfx/gs/gs_texture_pack.cpp`:

- `<grupo>` holds only letters, digits, `_` and `-`, and is not a Windows device
  name (CON, PRN, AUX, NUL, COM1 to COM9, LPT1 to LPT9, in any case).
- Numbers are unsigned decimal integers that fit in 32 bits. No sign.
- `texW` and `texH` are at most 1024. The pack declares at most 4096 regions in
  all; a line that would take it past that is skipped.
- `x`, `y`, `w`, `h`, `cellW` and `cellH` may take any value, e.g. 22 x 24 cells.
  The cells tile `w` x `h` exactly, and the rectangle lies inside the texture.
- A region is one whole cell. It is replaced or captured for a sprite that reads all
  of it (see Input and output).

A line that breaks any rule is skipped with a warning, and the rest of the file
still loads. A first line other than `version 1` stops the tool with an error.
A missing file stops it too, because the package needs the file.

Current entries:

- `retratos`: 256x128 texture, the 2x2 portrait cells of 48x48 at (0,0)-(96,96),
  nearest. The other 48-px cells in that texture (the sack, the party
  silhouettes, the panels) are not portraits, so they are left out. Also a 512x512 texture,
  6x6 monster portraits of 48x48 in (0,0)-(288,288), nearest, parcial: the sheet is 288x288,
  the game draws it as a 512x512 texture, and its layout data gives the portrait 44x44 texels.
- `icones`: 256x256 texture, the full 8x8 sheet of 32x32 item icons, linear. Also the
  same icons as loose 32x32 textures; they have the same keys, so they need no images of their own.
- `moedas`: 256x256 texture, 2 coin cells of 16x20 in the block (80,68)-(96,108), linear.
- `glifos`: 256x256 texture, two blocks of 22x24 glyph cells, linear: 14 cells in
  (0,112)-(154,160) and 44 cells in (0,160)-(242,256).
- `botoes`: 256x256 texture, 4 button cells of 22x22 in the block (0,20)-(88,42), linear.
- `mapas`: 512x512 texture, one 512x448 cell at (0,0), linear, parcial. Its part reads are
  replaced only in an indexed texture; a direct-colour (CT32) texture of that size keeps the
  PS2 texels for them. Town maps, the world map sheets, the dungeon maps and the 17 full
  screens (`telas`, recipe 3) share this line: a 512x448 record sits in this 512x512 texture.
- `paineis`: windows, labels, bars and backgrounds of the menu, battle, shop, church and
  alchemy screens. Window frames are cut into their 32x32 tiles and some pieces have a cell
  of their own. The lines whose cell is the whole sheet (256x128, 256x256, 256x384 of the
  256x512 one, and the left lower quarter of the 512x256 one) are parcial: they cover the
  pieces with no cell of their own.
- `mapaicones`: map symbols. 128x128 texture, the town icons (one cell of 40x32 and nine of
  32x32) and, as one whole cell, the dungeon symbols; 128x64 and 512x256 textures, one whole
  cell each, for the other dungeon and world map symbols. All parcial.
- `marcador`: 64x64 texture, 2x2 cells of 32x32 with the map's star marker, linear, parcial.

A sprite that reads exactly one declared cell never falls back to a larger parcial cell that
contains it. So a tile covered by a grid line needs its own PNG, even when the whole sheet has
one.

The file is CRLF, like the rest of the project. The tool checks the format and
warns about capture groups without an entry. It copies the file into the output
folder as `regioes.txt`, so the package carries its own region list. It does not
use the cell grid to process images.

A region line names no texture address. Several textures share a size (for
example 256x128), so whatever reads this file must also match by texture key.

## Package generator

`gerar_pacote.py` builds the whole HD package on a machine that has the extracted
game. The recipe modules read the game files (`DATA.HD6`, `DATA.DAT`) and
`contextos_paineis.tsv`; no capture folder is needed.

```
python -I -X utf8 gerar_pacote.py --dados <Extracted_Usa> --saida <pacote> --upscaler <realesrgan-ncnn-vulkan.exe> --modelos <models> --id <n>
```

- `--dados`: extracted game folder, with `DATA.DAT` and `DATA.HD6`.
- `--saida`: package folder. `regioes.txt` is copied into it.
- `--upscaler`: the `realesrgan-ncnn-vulkan` executable (`.exe` on Windows, no extension on Linux).
- `--modelos`: its models folder. It must hold `realesrgan-x4plus` and `realesrgan-x4plus-anime`, each as `.param` and `.bin`.
- `--id`: id of the run, chosen by the client. `status.txt` repeats it.

The same generator runs on Windows and on Linux. On Linux ARM64 it needs an upscaler built
for that system, so it is available there only when that build passed.

Before any image, the run checks the inputs, the four model files of `thirdparty/`
(each present, with its registered SHA-256; the message names a file that is missing or
corrupted), the free space (the larger of 128 MB and 800 MB minus what is
already made), and that the upscaler runs a 4x4 test image (a Vulkan failure stops the run). During the run it stops if the volume has less than
64 MB free. Images already complete are skipped. Each image is written as `.partial`
and renamed when done.

### Work folder: `<saida>/_trabalho/`

- `trava.lock`: held for the whole run. A second run on the same package exits with 3
  and leaves `status.txt` untouched. The OS frees the lock when the process ends.
- `status.txt`: UTF-8 `key=value` lines, rewritten every second and at each change of
  state. Keys: `version`, `id`, `recipe` (3, see Recipe of the package), `pid` (the process id of this python run), `state`, `stage`,
  `stage_index`, `stage_count`, `done`, `total`, `units_done`, `units_total`, `elapsed_ms`,
  `eta_ms` (once this run has made progress, see below), `beat`, `failed`, `error` (when set).
  `state` is `starting`, `running`, `cancelling`, then `done`, `error` or `cancelled`.
- `eta_ms` is the work left (`units_total` less `units_done`) at the speed of this run:
  `(elapsed + 30000) / (units made by this run + 30000)` ms per unit. The prior of 30000 makes the
  first estimate assume that the weights are real milliseconds, and the speed of the run takes
  over as it goes on. Images found complete at the start are not work of this run.
- On Windows the upscaler is held in a Job Object set to end its processes when the job closes, so
  it ends with this python process even when that process is killed by force. Elsewhere the run
  goes on without it.
- `cancelar`: created by the client to stop the run. The run checks for it every 0.2 s
  and removes it at the end. If it exists when the run starts, no image is made.
- `cache/`: intermediate results the recipes may keep from one run to the next.

The generator does not write `gerador.log`; the client redirects stdout and stderr there.

### Exit codes

- `0`: ready.
- `1`: finished with failed images. `state` is `error`; run again to make only the missing ones.
- `2`: fatal error, with the message in `status.txt`. This covers missing or corrupted
  inputs or models, too little disk space, a full disk, and an upscaler that cannot run on the GPU.
  Bad arguments and errors in the generator's own modules also exit 2, but then there
  is no `status.txt`.
- `3`: another run already works on this package. `status.txt` is untouched.
- `4`: cancelled by the client (`state` is `cancelled`). A stop caused by the disk or by
  a problem no image can get round is 2, not 4.

### Recipe modules

The generator runs these modules in this order. Each one makes the images that it
declares; the number is how many images of `pacote.json` it makes.

- `receitas_basicas.py` (150): cells of botoes, moedas and glifos, and the painel cells
  of the old grid.
- `receitas_janelas.py` (64): 32x32 window cells of the painel frames.
- `receitas_mapas.py` (232): the mapas group, the 17 full screens, the navimark02 icons and marcador.
- `receitas_controles.py` (8): the Xbox Series and Switch 2 Pro variants (groups `mapas_xbox` and
  `mapas_nintendo`) of four full screens, composed from the finished mapas pictures with the layers of
  `controles/`. No GPU. It runs right after receitas_mapas, in the same stage. Its `com_ps2` gives the
  PS2 pictures of the same four keys in the group mapas: receitas_mapas calls it before each save.
- `receitas_icones.py` (434): cells of icones (359) and retratos (75), made with
  4x-FSMangaV2 and anime4k-x2-vl (Recipe 2).
- `receitas_folhas.py` (68): whole folhas, the repeating backgrounds, the mapaicones folhas
  and the window cells of the folhas. It runs after receitas_icones, because it pastes
  the icones and retratos cells into its sheets.

`receitas_comum.py` holds the contract they share: `Env` (paths, `done`, `save`,
`progress`, `upscaler`, `abort`). A module declares its images with `atende`, `serve`
or `pertence(item)`, with a list `ITENS`, `ATENDE` or `ITEMS`, or with `GRUPOS`. The
first module that declares an image makes it. The weights were measured per item in a full
generation from scratch (on 2026-12-25, the time of each item from the completion time of its
output); the progress bar follows the real time within a few points that way. Those measurements are of recipe 1; recipe 2
(`icones`, `retratos`) is not in them. An optional `peso(item)` gives the
estimated work for progress, and an optional `DEPENDE` lists modules that run first;
no module sets it now. Except for a full disk, an exception in a module fails only its
own images.

The `controles/` folder holds the nine PNG layers of the PS2, Xbox Series and Switch 2 Pro pads (the
controls screen, and the face buttons of the action and flight screens), and `controles/controles.py`,
which draws their SVG sources. The SVG files are not kept; the docstring of the script says how to
rasterise them. A finished picture is not made again. So when a layer changes, delete the base
(`mapas`) and the variants of its key (the same key in `mapas_xbox` and `mapas_nintendo`), then run
the generator: both are made again.

### Manifest and sheet files

- `pacote.json`: the package list, 956 images in three stages (`etapa` 1 Icons: 439;
  2 Text and panels: 268; 3 Maps: 249). The last 8 are the control variants: the keys of four mapas
  items, in the groups `mapas_xbox` and `mapas_nintendo`. Each entry has `grupo`, `chave`, `etapa` and
  `tamanho`, and `total` must equal the count. `excluidas` lists 6 images that the
  approved package leaves out. In `fonte`, `entrada` is the name of an IM3 record, or `tim2`
  for a loose TIM2 file at `deslocamento`. The optional `alfa` with the value `metade` halves
  the alpha, as the game does when it loads the monster portraits (`menu/mticon.pac`);
  without it their keys would not match what the game draws.
- `folhas.json`: the sheet layout read by `receitas_folhas.py`: 27 `folhas`, 40
  `celulas`, 9 `fundo` and 11 `pecas` entries.

### comparar_pacote.py

```
python -I -X utf8 comparar_pacote.py --gerado <pacote> --aprovado <approved folder> [--pacote pacote.json]
```

Compares each `<grupo>/<chave>.png` of the approved folder, less `excluidas`, with the
generated package, by the mean and largest RGB and alpha difference (0..255). An image
is an exception when its mean RGB difference is above 1.0 or its mean alpha difference
is above 0.5. Missing or extra images, different sizes and a different `regioes.txt`
also fail. Exit codes: `0` equal within the limits, `1` differences found, `2` an input
cannot be read.

### pacote_zip.py

Moves a finished package as one `.zip` file: the pack. It uses only the standard library, so
Pillow is not needed.

```
python -I -X utf8 pacote_zip.py exportar --pacote <pacote> --zip <arquivo.zip>
python -I -X utf8 pacote_zip.py examinar --pacote <pacote> --zip <arquivo.zip>
python -I -X utf8 pacote_zip.py importar --pacote <pacote> --zip <arquivo.zip> --modo completar|substituir
```

- `exportar` writes the images of the package that are listed under `imagens` in `pacote.json`
  into the zip, with a `dq8-hd-pack.json` manifest.
- `examinar` reads the zip and says what importing it would do. It writes nothing.
- `importar` checks the zip, extracts it into a temporary `importar-*` folder in `_trabalho`, and
  copies the images into the package. `completar` adds only missing images; `substituir` also
  replaces images that differ. Image names come from `pacote.json`, never from the zip.
  The `recipe` written to `status.txt` is the oldest mark among the marked images left in the folder,
  or the recipe of the package when every image is there and the marks are current; the
  `recipe` printed in the output is the zip's.

A zip that fails any check is refused as a whole, and a refused zip changes nothing in the
package. Output is `key=value` lines, flushed as they are written: `progress=n/total` while it
works, then `result=ok` with the counts (`images`, `recipe`, `recipe_state`, `new`, `same`,
`different`, `skipped`, `missing`), or one `error=` line. Exit codes: `0` ok, `1` zip refused,
`2` disk or permission failure, `3` package in use by another run, `4` cancelled.

Importing obeys a `cancelar-pacote` file in `_trabalho`, not the generator's `cancelar`. After
`stage=publish` a cancel request is no longer heeded, because the images are being written.

An import killed while writing is undone by the next run: replaced files are put back (`recovered=n`), whatever stood in their place is moved to `_trabalho/recuperados`, and added images stay.

## Tests

```
python -B -m unittest discover -s tools/hdtex -p "test_*.py"
```

Run it from the repository root, the folder that holds `tools/`. The tests use
synthetic images and stand-in upscalers, and need neither `realesrgan-ncnn-vulkan`,
a GPU nor game data. The exception is `test_dq8_textures.py`: it checks `pacote.json`
against `gamedata/Extracted_Usa` when that folder exists, and skips otherwise. The
Vulkan upscaler itself is not covered; run it by hand on a few captures.
