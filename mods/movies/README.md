# HD Replacement Movies

Place locally upscaled replacement videos here (`.mp4`, `.mkv`, `.webm`, `.mov`, or `.avi`)
to override the original low-resolution `.MVI` cutscenes at runtime:

- `mods/movies/P01_W.mp4` (matches `MOVIE/P01_W.MVI`)
- `mods/movies/E904/904_A1_W.mp4` (or `mods/movies/904_A1_W.mp4`)

Matching is case-insensitive. The game keeps its original audio and timing;
only the video frames are replaced. Any cutscene without a file here falls back
automatically to the real-time GPU video enhancer configured by the **Video quality**
slider (0 = Off, 1 = FSR1 2x, 2 = Restore CNN + FSR1 2x, 3 = Neural 2x, 4 = Neural 4x).

You can also override this directory via `hd_movies_dir` in `settings.ini` or the
`DQ8_HD_MOVIES_DIR` environment variable.

No copyrighted movie data is distributed with this repository.
