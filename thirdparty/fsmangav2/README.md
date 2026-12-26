# 4x-FSMangaV2 (third-party model)

A copy of the **4x-FSMangaV2** upscaling model, converted to the ncnn format used by
`realesrgan-ncnn-vulkan`. It is kept in the repository so the project does not depend
on the original download staying available. The game does not load it at runtime. The HD texture
generator (`tools/hdtex/gerar_pacote.py`) uses it for the icon and portrait images (recipe 2,
`tools/hdtex/receitas_icones.py`). It can also be used offline with `realesrgan-ncnn-vulkan`, for
example `-n 4x-FSMangaV2 -m thirdparty/fsmangav2/models`.

## Credits

- **Model:** 4x-FSMangaV2
- **Author:** Jacob (name as listed on OpenModelDB)
- **Source page:** https://openmodeldb.info/models/4x-FSMangaV2
- **Original download:** Google Drive file ID `1uraeNuUPx46HKZ77xUI1PCBBoH-LhikY`
- **License:** Creative Commons Attribution-NonCommercial-ShareAlike 4.0 International
  (CC BY-NC-SA 4.0). See [LICENSE.txt](LICENSE.txt).

The network topology (`models/4x-FSMangaV2.param`) is a copy of `realesrgan-x4plus.param`
from Real-ESRGAN, by Xintao Wang and contributors, under the BSD 3-Clause license
(https://github.com/xinntao/Real-ESRGAN). The license text is in
[Real-ESRGAN-LICENSE.txt](Real-ESRGAN-LICENSE.txt), and the project's
[NOTICE](../../NOTICE) lists it.

## Files

- `models/4x-FSMangaV2.param`: network topology (Real-ESRGAN x4plus: ESRGAN, 64 features, 23 RRDB blocks).
- `models/4x-FSMangaV2.bin`: converted weights, float16.
- `LICENSE.txt`: license name, link and summary of the terms.
- `Real-ESRGAN-LICENSE.txt`: BSD 3-Clause license of Real-ESRGAN, which covers the topology file (a copy of `realesrgan-x4plus.param`).

## Modifications

The only change is the file format. The original PyTorch weights (`fsm.pth`) were converted
to the ncnn format with `tools/hdtex/converter_fsmangav2.py`:

- Each convolution weight is stored as float16, rounded to the nearest float16 value of the original float32 value.
- Each bias stays float32.
- No other change: no retraining, pruning or change to the values beyond the rounding above.

The converter reads the original file with a restricted unpickler and needs no PyTorch.

## Checksums (SHA-256)

| File | SHA-256 |
|------|---------|
| `fsm.pth`, original PyTorch weights (not stored in this repository) | `1058ebd0ef063cb51b89b32a5d4c9b5da81e8bb37d2adcc49f95c32dc348fe79` |
| `models/4x-FSMangaV2.bin`, converted weights | `7bbea58e471c93ff0ed853bf6862ec960ba8d7d3b76dd6a272678912a5dd049b` |
| `models/4x-FSMangaV2.param`, topology | `35330ececcea33b6c397a72548e788d5d53becee4734c50b7fada36e89f10a86` |

The original `fsm.pth` is not in this repository; only the converted files are. Its SHA-256 is the first row of the table, so a copy obtained from the original download can be checked against it.

## Reproducing the conversion

From the repository root, with the original `fsm.pth` at hand:

```
python -B tools/hdtex/converter_fsmangav2.py --pth <fsm.pth> --topologia thirdparty/fsmangav2/models/4x-FSMangaV2.param --saida thirdparty/fsmangav2/models
```

The converter needs only the Python standard library.

## Use and redistribution

The project is non-profit. Under CC BY-NC-SA 4.0, anyone who uses or redistributes this model
or its converted weights must keep the attribution above, must not use it for commercial
advantage or monetary compensation, and must distribute any adaptation under the same license.
