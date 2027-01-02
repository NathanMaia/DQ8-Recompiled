"""Makes the HD movies of the game from the game's own movie files.

    python -I -X utf8 gerar_filmes.py --dados <dados> --saida <dados>\\mods\\movies
        --filmes P01=3390,E904/904_A1=180 --ms-quadro 173 --bytes-quadro 29500
        --upscaler <exe> --modelos <pasta> --ffmpeg <exe> --limpador <exe> --id <n>

Each movie is made in blocks (blocos.py). Blocks already made are kept, and a video already in the
folder, whoever made it, is not made again. Progress goes to <saida>\\_trabalho\\status.txt (see
tools/hdtex/trabalho.py; the extra fields are in TrabalhoFilmes.extra_fields).

Exit codes: 0 ready; 1 finished with failed movies; 2 fatal error, or the disk ran short (the message is
in status.txt); 3 another run already works on this folder (nothing was touched); 4 cancelled by the client.
"""

from __future__ import annotations

import argparse
import collections
import concurrent.futures
import contextlib
import errno
import os
import queue
import re
import shutil
import subprocess
import sys
import threading
import time
import traceback
from collections.abc import Callable
from dataclasses import dataclass, field
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.dont_write_bytecode = True  # no __pycache__ inside the source tree
sys.path.insert(0, str(HERE))  # -I leaves the script's own folder off sys.path
sys.path.insert(0, str(HERE.parent / "hdtex"))
sys.path.insert(0, str(HERE.parent / "mvi"))

try:
    import blocos
    import chave
    import hdtex_upscale as hu
    import pasta_filmes
    import trabalho
except ImportError as error:  # no work folder yet, so no status to write
    print(f"error: the generator's modules do not load: {error}", file=sys.stderr, flush=True)
    raise SystemExit(2)

MB = 1024 * 1024
# Room kept for the temporary files of the blocks: the cleaner's frames, the PNGs of the blocks in flight,
# and the block being encoded. The largest peak measured on the development machine was about 940 MB
# (P01, five blocks and a cancel, temporaries only); the reserve is about twice that.
MOVIE_RESERVE = 2 * 1024 * MB
# The disk watch of trabalho.py stops the run below this much free space.
MIN_FREE_MOVIES = 512 * MB
# A frame count below this does not change the pace that the next run starts from.
PACE_MIN_FRAMES = 300
MOVIE_PATTERN = re.compile(r"^[A-Z0-9_]+(/[A-Z0-9_]+)?$")
POLL_SECONDS = 0.2
# How long a movie waits for its stages to stop before the run stops (see Pipeline.run).
JOIN_SECONDS = 30
# Block and movie work are kept apart from the movies: everything the run needs sits in _trabalho.
MOVIE_WORK = "filmes"

EXIT_READY = 0
EXIT_FAILURES = 1
EXIT_FATAL = 2
EXIT_BUSY = 3
EXIT_CANCELLED = 4


_JOB = None  # the Job Object of this process; see main


class Fatal(Exception):
    """A fatal error: the run ends with exit code 2 and this message in status.txt."""


class _Stopped(Exception):
    """A stage of a movie stops because another stage failed. The first failure is the one reported."""


def free_bytes(path: Path) -> int:
    """Free bytes on the volume of path. path may not exist yet: its nearest parent is asked."""
    where = Path(os.path.abspath(path))
    while not where.exists() and where.parent != where:
        where = where.parent
    return shutil.disk_usage(where).free


def is_disk_full(error: OSError) -> bool:
    return error.errno == errno.ENOSPC or getattr(error, "winerror", None) == 112


def parse_movies(text: str) -> list[tuple[str, int]]:
    """'P01=3390,E904/904_A1=180' -> [('P01', 3390), ('E904/904_A1', 180)]. Raises ValueError on a bad item."""
    movies: list[tuple[str, int]] = []
    seen: set[str] = set()
    for item in text.split(","):
        rel, separator, frames = item.partition("=")
        if not separator or not MOVIE_PATTERN.match(rel) or not frames.isdigit() or int(frames) <= 0:
            raise ValueError(f"a movie must be NAME=frames, with NAME of capitals, digits and '_' (got '{item}')")
        if rel in seen:
            raise ValueError(f"the movie {rel} is listed twice")
        seen.add(rel)
        movies.append((rel, int(frames)))
    if not movies:
        raise ValueError("no movies were given")
    return movies


def parse_args(argv: list[str] | None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Make the HD movies of the game from its own movie files.")
    parser.add_argument("--dados", required=True, help="extracted game folder, with MOVIE")
    parser.add_argument("--saida", required=True, help="movies folder, normally <dados>\\mods\\movies")
    parser.add_argument("--filmes", required=True, help="the movies to have, as NAME=frames, comma separated")
    parser.add_argument("--ms-quadro", required=True, type=int, help="ms per frame of the last run, for the first estimate")
    parser.add_argument("--bytes-quadro", required=True, type=int, help="bytes per frame of the output, for the space")
    parser.add_argument("--upscaler", required=True, help="realesrgan-ncnn-vulkan executable")
    parser.add_argument("--modelos", required=True, help="models folder of the upscaler")
    parser.add_argument("--ffmpeg", required=True, help="ffmpeg executable")
    parser.add_argument("--limpador", required=True, help="dq8-movie-cleaner executable")
    parser.add_argument("--id", required=True, type=int, help="id of this run, chosen by the client")
    args = parser.parse_args(argv)
    try:
        args.movies = parse_movies(args.filmes)
    except ValueError as error:
        parser.error(str(error))
    if args.ms_quadro <= 0 or args.bytes_quadro <= 0:
        parser.error("--ms-quadro and --bytes-quadro must be positive")
    return args


class TrabalhoFilmes(trabalho.Trabalho):
    """The work folder of a movie run: the counts of trabalho.Trabalho, and the movies, the pace and the disk."""

    recipe = pasta_filmes.RECEITA_FILMES
    kept = "the movies already made are kept."
    min_free = MIN_FREE_MOVIES

    def __init__(self, package: Path, job_id: int, *, free_space, movies: list[tuple[str, int]],
                 ms_per_frame: int, bytes_per_frame: int, clock=time.monotonic) -> None:
        super().__init__(package, job_id, free_space=free_space, clock=clock)
        self.bytes_per_frame = bytes_per_frame
        self.order = [rel for rel, _ in movies]
        self.movie = ""
        self.movie_frames = 0
        self.movie_frame = 0  # frames of the current movie that are settled
        self.made: list[str] = []
        self.failed_movies: list[str] = []
        self.blocks_run = 0
        self.frames_run = 0  # frames made by this run; the pace is only kept from PACE_MIN_FRAMES up
        self.disk_free = 0
        self.disk_needed = 0
        # The pace: (frames, ms) of the last blocks. It starts from the reference pace, and the first
        # five blocks replace it.
        self._rates: collections.deque = collections.deque(
            [(blocos.BLOCK_FRAMES, blocos.BLOCK_FRAMES * ms_per_frame)], maxlen=5)
        self._last_block = clock()
        # The ETA is worked from the last change of the remaining frames (see _eta_locked).
        self._mark_time = clock()
        self._mark_remaining = 0

    def begin(self, *, total: int, total_units: int, stage_count: int, disk_path: Path) -> None:
        with self._data:
            self._mark_time = self._clock()
            self._mark_remaining = total_units
            self._last_block = self._mark_time
        super().begin(total=total, total_units=total_units, stage_count=stage_count, disk_path=disk_path)

    def _remark_locked(self) -> None:
        self._mark_time = self._clock()
        self._mark_remaining = max(0, self.total_units - self.units_done)

    def _rate_locked(self) -> float:
        frames = sum(count for count, _ in self._rates)
        return sum(ms for _, ms in self._rates) / frames

    def _current_block_locked(self) -> int:
        """Frames of the block in progress: the next block of the movie being made."""
        if not self.movie:
            return 0
        return min(blocos.BLOCK_FRAMES, max(0, self.movie_frames - self.movie_frame))

    def _eta_locked(self, now: float) -> int:
        """Time left in ms. The remaining frames at the last mark, at the pace, less the time since the mark;
        never less than the work after the block in progress, so the count goes down without jumps."""
        if self.total_units <= 0:
            return 0
        rate = self._rate_locked()
        elapsed_ms = max(0.0, now - self._mark_time) * 1000
        eta = self._mark_remaining * rate - elapsed_ms
        floor = max(0, self._mark_remaining - self._current_block_locked()) * rate
        return int(max(eta, floor, 0))

    def pace(self) -> int:
        with self._data:
            return int(round(self._rate_locked()))

    def start_movie(self, rel: str, frames: int) -> None:
        with self._data:
            self.movie = rel
            self.movie_frames = frames
            self.movie_frame = 0

    def ready_already(self, rel: str, frames: int) -> None:
        """A video that was there before this run: it counts as done, and its frames are settled."""
        with self._data:
            self.done += 1
            self.units_done += frames
            self.made.append(rel)
            self._remark_locked()

    def credit(self, frames: int) -> None:
        """Frames of a block that was made before this run: settled, but not part of the pace."""
        with self._data:
            self.units_done += frames
            self.movie_frame += frames
            self._remark_locked()

    def block_done(self, frames: int) -> int:
        """A block made by this run. Returns the ms it took since the previous block."""
        with self._data:
            now = self._clock()
            ms = max(0.0, now - self._last_block) * 1000
            self._rates.append((frames, ms))
            self._last_block = now
            self.units_done += frames
            self.units_run += frames
            self.movie_frame += frames
            self.frames_run += frames
            self.blocks_run += 1
            self._remark_locked()
            return int(round(ms))

    def movie_made(self, rel: str) -> None:
        with self._data:
            self.done += 1
            self.made.append(rel)
            self.movie = ""

    def movie_failed(self, rel: str) -> None:
        """The movie could not be made. Its frames not yet settled count as settled, without work."""
        with self._data:
            self.failed_movies.append(rel)
            self.failed += 1
            self.units_done += max(0, self.movie_frames - self.movie_frame)
            self.movie_frame = self.movie_frames
            self.movie = ""
            self._remark_locked()

    def space_needed(self) -> int:
        with self._data:
            remaining = max(0, self.total_units - self.units_done)
        return remaining * self.bytes_per_frame + MOVIE_RESERVE

    def stop_for_disk(self, free: int, needed: int) -> None:
        """Stops the run: not enough free space on the volume. The movies already made are kept."""
        where = Path(os.path.abspath(self._disk_path)).anchor or str(self._disk_path)
        self.disk_problem = (f"Not enough disk space on {where}: {free // MB} MB free, {needed // MB} MB "
                             f"are needed. The run stopped; {self.kept}")
        self.disk_free = free
        self.disk_needed = needed
        self.cancel.set()
        self._safe_write()

    def check_disk(self) -> None:
        """The watch of trabalho.py: stops the run below min_free."""
        if self._disk_path is None or self.disk_problem:
            return
        try:
            free = self._free_space(self._disk_path)
        except OSError:
            return
        if free < self.min_free:
            self.stop_for_disk(free, self.space_needed())

    def extra_fields(self) -> list[tuple[str, str]]:
        """Called by render with the lock held: the movie fields of status.txt."""
        rate = self._rate_locked()
        fields = [
            ("movie", self.movie),
            ("movie_frame", str(self.movie_frame)),
            ("movie_frames", str(self.movie_frames)),
            ("movie_eta_ms", str(int(max(0, self.movie_frames - self.movie_frame) * rate))),
        ]
        if self.blocks_run:
            fields.append(("ms_per_frame", str(int(round(rate)))))
        fields += [
            ("movies", ",".join(self.order)),
            ("movies_made", ",".join(self.made)),
            ("movies_failed", ",".join(self.failed_movies)),
            ("disk_used", str(self.units_done * self.bytes_per_frame)),
            ("disk_total", str(self.total_units * self.bytes_per_frame)),
        ]
        if self.disk_problem:
            fields += [("stop", "disk"), ("disk_free", str(self.disk_free)),
                       ("disk_needed", str(self.disk_needed))]
        return fields


@dataclass
class Tools:
    """What a movie needs from the run: paths, the key, the encoder, the pool, the status and the manifest.
    make_upscale(cancel) gives the upscaler of one movie, which stops when cancel is set."""
    dados: Path
    saida: Path
    ffmpeg: str
    limpador: str
    make_upscale: Callable[[threading.Event], Callable[[str, str], None]]
    key: bytes
    encoder: str
    pool: concurrent.futures.ProcessPoolExecutor
    trab: TrabalhoFilmes
    manifest: pasta_filmes.Manifest


@dataclass
class Item:
    """A block on its way through the stages."""
    start: int
    end: int
    done: bool  # made by an earlier run: only its frames are settled
    source: list[bytes] | None = None  # the block's source frames
    folder: Path | None = None  # its PNGs: i (the cleaner's) and o (the upscaler's)

    @property
    def n(self) -> int:
        return self.end - self.start


class Pipeline:
    """The stages of one movie. The decoder's frames are read in order (prepare); each block is cleaned and
    its PNGs written there, upscaled (upscale), then encoded here (the main thread). At most two blocks have
    PNGs on disk at once: the slots."""

    def __init__(self, tools: Tools, rel: str, frames: int, mvi: Path, work: Path, info: dict[str, str], ms: int):
        self.tools = tools
        self.trab = tools.trab
        self.rel = rel
        self.frames = frames
        self.mvi = mvi
        self.work = work
        self.info = info
        self.ms = ms
        self.plan = blocos.plan(frames)
        self.slots = threading.BoundedSemaphore(2)
        self.to_upscale: queue.Queue = queue.Queue(1)
        self.to_encode: queue.Queue = queue.Queue(1)
        # One event for the stages: a failure sets it, and so does a cancel of the run (see _forward_cancel).
        self.stop = threading.Event()
        self.upscale: Callable[[str, str], None] | None = None
        self.error: BaseException | None = None
        self._live: set[Path] = set()
        self._live_lock = threading.Lock()

    def run(self) -> int:
        """Makes the blocks of the movie. Returns its total ms. Raises blocos.Failed or hu.Cancelled.
        When this returns or raises, every stage has stopped: the next movie starts with no thread left over."""
        # Made before the decoder, so that a failure here leaves no process running.
        self.upscale = self.tools.make_upscale(self.stop)
        decoder, feeder = blocos.start_decoder(self.tools.ffmpeg, self.mvi, self.tools.key, self.work / "decoder.log")
        threads = [
            threading.Thread(target=self._guard, args=(self._prepare, decoder), name="hdmovies-prepare", daemon=True),
            threading.Thread(target=self._guard, args=(self._upscale,), name="hdmovies-upscale", daemon=True),
            threading.Thread(target=self._forward_cancel, name="hdmovies-cancel", daemon=True),
        ]
        main_error: BaseException | None = None
        try:
            for thread in threads:
                thread.start()
            self._encode_all()
        except _Stopped:
            pass  # a stage failed first, and its error is the one reported
        except BaseException as error:  # this stage's own failure, or a stop seen here
            main_error = error
        finally:
            self.stop.set()
            blocos.stop_process(decoder)
            for thread in threads:
                thread.join(timeout=JOIN_SECONDS)
            feeder.join(timeout=JOIN_SECONDS)
            with contextlib.suppress(OSError):
                decoder.stdout.close()
            # One attempt only: a stop must not wait for a file that a killed tool is still releasing. What is
            # left is removed by the next run (prepare_work).
            for folder in self._live_snapshot():
                shutil.rmtree(folder, ignore_errors=True)
            for leftover in self.work.glob("*.tmp.mp4*"):  # a block cut short by a stop or a failure, and its log
                blocos.remove_file(leftover)
        stuck = [thread.name for thread in threads if thread.is_alive()]
        if stuck:
            raise Fatal(f"the stages of {self.rel} did not stop ({', '.join(stuck)}); run the generator again")
        if self.trab.cancel.is_set():
            raise hu.Cancelled()
        if self.error is not None:
            raise self.error
        if main_error is not None:
            raise main_error
        return self.ms

    def _guard(self, stage: Callable, *args) -> None:
        try:
            stage(*args)
        except _Stopped:
            pass
        except BaseException as error:  # the first failure is kept; the others follow from it
            if self.error is None and not self.stop.is_set():
                self.error = error
            self.stop.set()

    def _forward_cancel(self) -> None:
        """Sets stop when the run is cancelled, so that the upscaler and the other stages stop too."""
        while not self.stop.wait(POLL_SECONDS):
            if self.trab.cancel.is_set():
                self.stop.set()
                return

    def _check(self) -> None:
        if self.stop.is_set():
            raise _Stopped()
        if self.trab.cancel.is_set():
            raise hu.Cancelled()

    def _put(self, channel: queue.Queue, item) -> None:
        while True:
            self._check()
            try:
                channel.put(item, timeout=POLL_SECONDS)
                return
            except queue.Full:
                pass

    def _get(self, channel: queue.Queue):
        while True:
            self._check()
            try:
                return channel.get(timeout=POLL_SECONDS)
            except queue.Empty:
                pass

    def _acquire(self) -> None:
        while not self.slots.acquire(timeout=POLL_SECONDS):
            self._check()

    def _live_add(self, folder: Path) -> None:
        with self._live_lock:
            self._live.add(folder)

    def _live_snapshot(self) -> list[Path]:
        with self._live_lock:
            return list(self._live)

    def _release(self, item: Item) -> None:
        if item.folder is not None:
            blocos.remove_tree(item.folder)
            with self._live_lock:
                self._live.discard(item.folder)
        item.source = None
        self.slots.release()

    def _made(self, start: int, end: int) -> bool:
        """A block of an earlier run is kept only when it is whole: its frames are counted (packets, no
        decoding). A block that is short or damaged is removed, and made again."""
        path = self.work / f"b{start:05d}.mp4"
        if not path.is_file():
            return False
        if blocos.frame_count(self.tools.ffmpeg, path, self.stop) == end - start:
            return True
        blocos.remove_file(path)
        return False

    def _prepare(self, decoder: subprocess.Popen) -> None:
        reader = blocos.FrameReader(decoder.stdout, self.frames)
        for start, end in self.plan:
            first, last = blocos.window(start, end, self.frames)
            reader.read_to(last)
            if self._made(start, end):
                reader.drop_before(max(0, end - blocos.OVERLAP))
                self._put(self.to_upscale, Item(start, end, done=True))
                continue
            self._acquire()
            try:
                ensure_space(self.tools)
                window_frames = reader.frames_between(first, last)
                reader.drop_before(max(0, end - blocos.OVERLAP))
                source = window_frames[start - first:end - first]
                folder = self.work / f"t{start:05d}"
                self._live_add(folder)
                reason = blocos.clean_block(self.tools.limpador, window_frames, first, start, end, folder,
                                            self.stop)
                del window_frames
                if reason:
                    raise blocos.Failed(f"block {start}: {reason}")
            except BaseException:
                self.slots.release()
                raise
            self._put(self.to_upscale, Item(start, end, done=False, source=source, folder=folder))
        reader.check_end()
        self._put(self.to_upscale, None)

    def _upscale(self) -> None:
        while True:
            item = self._get(self.to_upscale)
            if item is None:
                self._put(self.to_encode, None)
                return
            if not item.done:
                source = item.folder / "i"
                target = item.folder / "o"
                target.mkdir(exist_ok=True)
                try:
                    self.upscale(str(source), str(target))
                except hu.UpscaleFailed as error:
                    raise blocos.Failed(f"block {item.start}: the upscaler failed: {error}") from None
                made = blocos.upscaled_count(target)
                if made != item.n:
                    raise blocos.Failed(f"block {item.start}: the upscaler made {made} of {item.n} frames")
                shutil.rmtree(source, ignore_errors=True)
            self._put(self.to_encode, item)

    def _encode_all(self) -> None:
        while True:
            item = self._get(self.to_encode)
            if item is None:
                return
            if item.done:
                self.trab.credit(item.n)
                continue
            self._encode(item)

    def _encode(self, item: Item) -> None:
        trab = self.trab
        final = self.work / f"b{item.start:05d}.mp4"
        temporary = self.work / f"b{item.start:05d}.tmp.mp4"
        reason = ""
        for step in range(blocos.STEPS):
            reason = blocos.encode(self.tools.pool, self.tools.ffmpeg, self.tools.encoder, step, item.source,
                                   item.folder / "o", temporary, self.stop)
            if not reason:
                break
            print(f"{self.rel} block {item.start}: attempt {step + 1} failed: {reason}", flush=True)
        else:
            temporary.unlink(missing_ok=True)
            self._release(item)
            raise blocos.Failed(f"block {item.start} could not be encoded: {reason}")
        pasta_filmes.replace_with_retries(temporary, final)
        ms = trab.block_done(item.n)
        self.ms += ms
        self.info["ms"] = str(self.ms)
        blocos.write_info(self.work, self.info)
        self._release(item)
        print(f"{self.rel} {item.end}/{self.frames} frames, {ms / item.n:.0f} ms per frame", flush=True)


def ensure_space(tools: Tools) -> None:
    """Stops the run when the free space does not cover the frames still to make and the temporary files."""
    needed = tools.trab.space_needed()
    free = free_bytes(tools.saida)
    if free < needed:
        tools.trab.stop_for_disk(free, needed)
        raise hu.Cancelled()


def make_movie(tools: Tools, rel: str, frames: int) -> None:
    """Makes one movie from its blocks and puts it in the folder. Raises blocos.Failed when it cannot be made."""
    mvi = tools.dados / "MOVIE" / f"{rel}.MVI"
    if not mvi.is_file():
        raise blocos.Failed(f"the game data has no {rel}.MVI")
    if not chave.starts_with_pack(mvi, tools.key):
        raise blocos.Failed(f"the key does not open {rel}.MVI")
    ensure_space(tools)
    work = tools.trab.folder / MOVIE_WORK / rel.replace("/", "-")
    info = {
        "recipe": str(pasta_filmes.RECEITA_FILMES),
        "mvi_bytes": str(mvi.stat().st_size),
        "encoder": tools.encoder,
        "frames": str(frames),
    }
    ms = prepare_work(work, info)
    pipeline = Pipeline(tools, rel, frames, mvi, work, {**info, "ms": str(ms)}, ms)
    total_ms = pipeline.run()
    finalize(tools, rel, frames, work, total_ms)


def prepare_work(work: Path, info: dict[str, str]) -> int:
    """Readies the work folder of a movie. The blocks of an earlier run are kept only when its info.txt
    names the same movie, recipe and encoder; otherwise they are removed. Returns the ms already spent."""
    previous = blocos.read_info(work)
    if any(previous.get(key) != value for key, value in info.items()):
        shutil.rmtree(work, ignore_errors=True)
        previous = {}
    ms = int(previous["ms"]) if previous.get("ms", "").isdigit() else 0
    work.mkdir(parents=True, exist_ok=True)
    for stale in work.glob("t[0-9]*"):
        blocos.remove_tree(stale)
    for stale in work.glob("*.tmp.mp4*"):
        blocos.remove_file(stale)
    blocos.write_info(work, {**info, "ms": str(ms)})
    return ms


def finalize(tools: Tools, rel: str, frames: int, work: Path, ms: int) -> None:
    """Joins the blocks into one movie, checks its frame count, and puts it in the folder as <rel>.mp4."""
    listing = work / "lista.txt"
    listing.write_text("".join(f"file 'b{start:05d}.mp4'\n" for start, _ in blocos.plan(frames)), encoding="utf-8")
    joined = work / "filme.tmp.mp4"
    try:
        try:
            code, _, err = blocos.run_tool(
                [tools.ffmpeg, "-v", "error", "-y", "-f", "concat", "-safe", "0", "-i", str(listing), "-c", "copy",
                 str(joined)], tools.trab.cancel)
            if code:
                raise blocos.Failed(f"joining the blocks failed: {err.decode('utf-8', 'replace').strip()[-200:]}")
            counted = blocos.frame_count(tools.ffmpeg, joined, tools.trab.cancel)
            if counted is None:
                raise blocos.Failed("the joined movie cannot be read")
            if counted != frames:
                raise blocos.Failed(f"the joined movie has {counted} frames, {frames} expected")
        except blocos.Failed:
            ensure_space(tools)  # a full disk is not the blocks' fault: the run stops and they are kept
            blocos.remove_tree(work)  # the next attempt makes the blocks again, from nothing
            raise
        if pasta_filmes.existing_video(tools.saida, rel) is None:
            target = tools.saida / f"{rel}.mp4"
            target.parent.mkdir(parents=True, exist_ok=True)
            try:
                pasta_filmes.replace_with_retries(joined, target)
            except PermissionError:
                raise blocos.Failed(f"{rel}.mp4 is open in another program: close it, then make the movie again") from None
            tools.manifest.movies[rel] = pasta_filmes.Entry(pasta_filmes.RECEITA_FILMES, target.stat().st_size, ms)
            if tools.trab.frames_run >= PACE_MIN_FRAMES:
                tools.manifest.ms_per_frame = tools.trab.pace()
            pasta_filmes.write_manifest(tools.saida, tools.manifest)
        # else: a video of this name appeared while this one was made; the user's file is kept as it is.
        shutil.rmtree(work, ignore_errors=True)
    finally:
        blocos.remove_file(joined)


def check_inputs(dados: Path, ffmpeg: Path, limpador: Path, upscaler: Path, models: Path) -> None:
    if not (dados / "MOVIE").is_dir():
        raise Fatal(f"The game data folder has no MOVIE folder: {dados}")
    if not ffmpeg.is_file():
        raise Fatal(f"ffmpeg is missing: {ffmpeg}")
    if not limpador.is_file():
        raise Fatal(f"The movie cleaner is missing: {limpador}")
    if not upscaler.is_file():
        raise Fatal(f"The upscaler is missing: {upscaler}")
    if not models.is_dir():
        raise Fatal(f"The upscaler's models folder is missing: {models}")
    for name in blocos.MODEL_FILES:
        if not (models / name).is_file():
            raise Fatal(f"The upscaler's model {name} is missing from {models}. Reinstall the upscaler files.")


def credit_ready(trab: TrabalhoFilmes, saida: Path, movies: list[tuple[str, int]],
                 manifest: pasta_filmes.Manifest) -> list[tuple[str, int]]:
    """Before the first video is made: every video already in the folder, the generator's or the user's,
    is counted as done, so the time left is not inflated by it. Returns the movies still to make, in order.
    A video that disappears later in the run is not handled here: the next run makes it."""
    missing = []
    for rel, frames in movies:
        if pasta_filmes.presence(saida, rel, manifest) == pasta_filmes.MISSING:
            missing.append((rel, frames))
        else:
            trab.ready_already(rel, frames)
    return missing


def _generate(args: argparse.Namespace, saida: Path, trab: TrabalhoFilmes) -> tuple[int, str]:
    """Makes the movies. Returns the exit code and, when movies failed, the message for status.txt."""
    dados = Path(os.path.abspath(args.dados))
    ffmpeg = Path(os.path.abspath(args.ffmpeg))
    limpador = Path(os.path.abspath(args.limpador))
    upscaler = Path(os.path.abspath(args.upscaler))
    models = Path(os.path.abspath(args.modelos))
    movies = args.movies
    trab.begin(total=len(movies), total_units=sum(frames for _, frames in movies), stage_count=2, disk_path=saida)
    if trab.cancel.is_set():  # a cancel request was already waiting
        raise hu.Cancelled()
    check_inputs(dados, ffmpeg, limpador, upscaler, models)
    manifest = pasta_filmes.read_manifest(saida)
    missing = credit_ready(trab, saida, movies, manifest)
    pool = None
    tools = None
    try:
        if missing:
            trab.set_stage("Reading the movies", 1)
            try:
                key = chave.elect_key(chave.movie_paths(dados))
            except chave.KeyNotFound as error:
                raise Fatal(f"The movies' key cannot be found: {error}") from None
            probe = trab.folder / "probe"
            try:
                encoder = blocos.choose_encoder(str(ffmpeg), probe, trab.cancel, report=print)
            except blocos.NoEncoder:
                raise Fatal("No video encoder works on this computer.") from None
            shutil.rmtree(probe, ignore_errors=True)
            print(f"encoder: {encoder}", flush=True)
            pool = concurrent.futures.ProcessPoolExecutor(max_workers=max(1, min(6, os.cpu_count() or 1)))

            def make_upscale(cancel: threading.Event) -> Callable[[str, str], None]:
                return hu.realesrgan_upscaler(str(upscaler), blocos.MODEL, str(models), profile=blocos.PROFILE,
                                              cancel=cancel, scale=blocos.SCALE)

            tools = Tools(dados=dados, saida=saida, ffmpeg=str(ffmpeg), limpador=str(limpador),
                          make_upscale=make_upscale, key=key, encoder=encoder, pool=pool, trab=trab,
                          manifest=manifest)
        trab.set_running()
        trab.set_stage("Making the movies", 2)
        failures: list[str] = []
        for rel, frames in missing:
            trab.start_movie(rel, frames)
            print(f"making {rel} ({frames} frames)", flush=True)
            try:
                make_movie(tools, rel, frames)
            except blocos.Failed as error:
                print(f"error: {rel}: {error}", flush=True)
                ensure_space(tools)  # a tool may have failed for lack of space: then the run stops instead
                trab.movie_failed(rel)
                failures.append(f"{rel}: {error}")
                continue
            trab.movie_made(rel)
        print(f"finished: {len(trab.made)} movies ready, {len(failures)} failed", flush=True)
        if failures:
            return EXIT_FAILURES, (f"{len(failures)} of {len(movies)} movies could not be made: {failures[0]}. "
                                   "Try again to make only the missing ones.")
        return EXIT_READY, ""
    finally:
        if pool is not None:
            pool.shutdown(wait=True, cancel_futures=True)
        shutil.rmtree(trab.folder / "probe", ignore_errors=True)


def _fatal(trab: TrabalhoFilmes, message: str) -> int:
    print(f"error: {message}", file=sys.stderr, flush=True)
    trab.finish("error", message)
    return EXIT_FATAL


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    saida = Path(os.path.abspath(args.saida))
    trab = TrabalhoFilmes(saida, args.id, free_space=free_bytes, movies=args.movies,
                          ms_per_frame=args.ms_quadro, bytes_per_frame=args.bytes_quadro)
    # This process joins a Job Object: when it is killed by force, the ffmpeg, cleaner, upscaler and pool
    # processes it started end with it. The reference is kept in _JOB until the process ends.
    global _JOB
    try:
        _JOB = hu._KillWithParent._join_job(os.getpid())
    except Exception:  # best effort, as in hdtex_upscale
        _JOB = None
    try:
        owned = trab.acquire()
    except OSError as error:  # no work folder, so no status can be written either
        print(f"error: the work folder of {saida} cannot be opened: {error}", file=sys.stderr, flush=True)
        return EXIT_FATAL
    if not owned:
        # Another run owns this folder. Its status is not touched.
        print(f"error: another run already works on {saida}; this run stopped and changed nothing.",
              file=sys.stderr, flush=True)
        return EXIT_BUSY
    try:
        code, message = _generate(args, saida, trab)
    except hu.Cancelled:
        if trab.reason():
            return _fatal(trab, trab.reason())
        print("cancelled", flush=True)
        trab.finish("cancelled")
        return EXIT_CANCELLED
    except Fatal as error:
        return _fatal(trab, str(error))
    except OSError as error:
        if is_disk_full(error):  # the disk ran out inside a stage: the same stop as a short disk
            trab.stop_for_disk(free_bytes(saida), trab.space_needed())
            return _fatal(trab, trab.disk_problem)
        return _fatal(trab, f"{type(error).__name__}: {error}")
    except Exception as error:
        traceback.print_exc()
        return _fatal(trab, f"Unexpected error: {type(error).__name__}: {error}. See gerador.log.")
    trab.finish("error" if code == EXIT_FAILURES else "done", message)
    return code


if __name__ == "__main__":
    sys.exit(main())
