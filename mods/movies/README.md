# HD Replacement Movies

The HD movies page makes replacement videos for the cutscenes from the game's own movie files
on your computer. It is in the launcher and in the game's settings, and it writes here, to
`mods/movies` in the game data folder. The game plays a video from here in place of the original
low-resolution `.MVI` cutscene at runtime. Nothing is distributed with this repository.

To make them, choose the screen shape (4:3 or 16:9) and the groups of movies, then press
**Make HD movies**. **Stop for now** keeps what is already made. **Continue** makes the rest of
the selection later and skips the movies that are ready. If some movies fail, **Try again** makes
only those. For now this works on Windows, on a processor with AVX2. After an update, build the
game again in the launcher, because the movie tools come with the build.

You can also put your own upscaled videos here (`.mp4`, `.mkv`, `.webm`, `.mov`, or `.avi`),
named after the cutscene they replace:

- `mods/movies/P01_W.mp4` (matches `MOVIE/P01_W.MVI`)
- `mods/movies/E904/904_A1_W.mp4` (or `mods/movies/904_A1_W.mp4`)

Matching is case-insensitive. The game keeps its original audio and timing;
only the video frames are replaced. A cutscene without a file here is played with the movie
filter set on the HD movies page: Off, Low (FSR1 2x), Medium (Restore CNN + FSR1 2x),
High (Neural 2x) or Ultra (Neural 4x). This filter is the former **Video quality** slider.

`hd-movies.txt` in this folder is the page's manifest. It lists the videos the page made, with
their sizes, and a video is the page's only if it is listed with the same size. Any other file
here, including one you put here yourself, is never overwritten and counts as ready. If the
manifest is lost, every file here counts as yours.

You can also point the game at another folder with `hd_movies_dir` in `settings.ini` or the
`DQ8_HD_MOVIES_DIR` environment variable. The HD movies page always writes to `mods/movies` in the
game data folder, even when `hd_movies_dir` is set.

No copyrighted movie data is distributed with this repository.
