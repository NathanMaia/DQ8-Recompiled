# MVI converter

Converts local MVI movies to MPEG program streams using a user-supplied XOR key.

```sh
python3 tools/mvi/mvi_decrypt.py --in /path/to/MOVIE --out /path/to/movies --key /path/to/key.bin
```

The output preserves the input directory structure and uses the `.pss` extension.
No key or movie data is distributed. This is an offline inspection tool; the game
runtime reads movies from the supplied disc image.

To play locally upscaled HD/4K replacement movies instead of the original `.MVI`
streams, place `.mp4`, `.mkv`, `.webm`, `.mov`, or `.avi` files under
`mods/movies/` matching the relative path under `MOVIE/` (or the bare filename),
for example `mods/movies/P01_W.mp4` or `mods/movies/E904/904_A1_W.mp4`. Any movie
without a replacement falls back automatically to the real-time video quality
filter (0–4 slider in the F1 menu and launcher).

See [File Formats](https://github.com/Sinan-Karakaya/DQ8-Recompiled/wiki/File-Formats)
for the container layout.
