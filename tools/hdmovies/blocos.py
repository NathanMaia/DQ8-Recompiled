"""The blocks of a movie: decoding, cleaning, upscaling, correction, encoding and the conference.

A block is BLOCK_FRAMES frames of the movie, made the way _temp/cinematics/scripts/remaster.py made
them, with these differences:
  - the decrypted movie goes to the decoder through a pipe, and its frames are read back from the
    decoder's output in order, so the raw movie never lies whole on disk;
  - each block is encoded to its own file, and renamed only when the conference passes;
  - the encoder is chosen once per run by probe_encoder, and each block gets up to STEPS attempts.

Nothing here reads the game's files except through chave.decrypt_pieces. The key never leaves chave.py.
"""

from __future__ import annotations

import collections
import concurrent.futures
import contextlib
import os
import shutil
import subprocess
import threading
import time
from collections.abc import Iterable, Iterator
from pathlib import Path

from PIL import Image, ImageChops, ImageDraw, ImageFilter

import chave
import hdtex_upscale as hu

# The size of a movie as the game decodes it, and of each frame in RGB24.
W, H = 512, 448
FS = W * H * 3
SCALE = 3
OUT_W, OUT_H = W * SCALE, H * SCALE
# Frames read before and after a block, for the cleaner's temporal window (K = 2).
OVERLAP = 2
BLOCK_FRAMES = 300
# The 64x56 copies used by the conference.
LOW_W, LOW_H = 64, 56
LOW = LOW_W * LOW_H * 3
FPS = 30
# Attempts per block: quality step v = 0 to STEPS - 1.
STEPS = 4
MODEL = "realesr-animevideov3"
MODEL_FILES = ("realesr-animevideov3-x3.param", "realesr-animevideov3-x3.bin")
PROFILE = hu.Profile(tile=0, jobs="2:2:6")
# The encoders, in the order they are tried. The first that passes the probe is used for the run.
ENCODERS = ("hevc_mf", "hevc_nvenc", "h264_mf")
PROBE_FRAMES = 30
# Upscaled frames in flight between the upscaler and the encoder, in the pool.
POOL_WINDOW = 8
POLL_SECONDS = 0.2
# A tool that was just stopped can hold its file for a moment. Removals are retried for about half a
# second, so that a stop is quick; what is left is removed by the next run (prepare_work).
REMOVE_TRIES = 10
REMOVE_WAIT_SECONDS = 0.05
INFO_FILE = "info.txt"


class Failed(Exception):
    """This movie or block cannot be made. The message says why; the run goes on with the next movie."""


class NoEncoder(Exception):
    """None of ENCODERS passes the probe on this computer."""


def stop_process(proc: subprocess.Popen) -> None:
    """Stops a process that has no children of its own (ffmpeg): a direct kill, without taskkill."""
    if proc.poll() is None:
        with contextlib.suppress(OSError):
            proc.kill()
    proc.wait()


def remove_tree(folder: Path) -> None:
    """Deletes a folder of temporary files. What a stopped tool still holds is waited for a moment; whatever
    is left is removed by a later run (prepare_work)."""
    for _ in range(REMOVE_TRIES):
        shutil.rmtree(folder, ignore_errors=True)
        if not folder.exists():
            return
        time.sleep(REMOVE_WAIT_SECONDS)


def remove_file(path: Path) -> None:
    for _ in range(REMOVE_TRIES):
        try:
            path.unlink(missing_ok=True)
            return
        except PermissionError:
            time.sleep(REMOVE_WAIT_SECONDS)


def plan(frames: int) -> list[tuple[int, int]]:
    """The blocks of a movie of frames frames, as (first, end) pairs in order."""
    return [(start, min(start + BLOCK_FRAMES, frames)) for start in range(0, frames, BLOCK_FRAMES)]


def window(start: int, end: int, frames: int) -> tuple[int, int]:
    """The frames a block needs: its own, plus OVERLAP on each side, clipped to the movie."""
    return max(0, start - OVERLAP), min(frames, end + OVERLAP)


def corr(out: Image.Image, src: Image.Image) -> Image.Image:
    """The colour and brightness of the source, taken back into the upscaled frame. Only the
    low-frequency difference is added. Port of amostra.corr, with the frame size as constants."""
    s = out.resize((W, H), Image.BOX)
    g = ImageFilter.GaussianBlur(12)
    a = src.filter(g)
    b = s.filter(g)
    return ImageChops.subtract(
        ImageChops.add(out, ImageChops.subtract(a, b).resize(out.size, Image.BILINEAR)),
        ImageChops.subtract(b, a).resize(out.size, Image.BILINEAR))


def correct(job: tuple[bytes, str]) -> tuple[bytes, bytes]:
    """Pool worker: a source frame and its upscaled PNG give the corrected frame, and its 64x56 copy."""
    raw, path = job
    with Image.open(path) as upscaled:
        z = corr(upscaled.convert("RGB"), Image.frombytes("RGB", (W, H), raw))
    return z.tobytes(), z.resize((LOW_W, LOW_H), Image.BOX).tobytes()


def dif(x: bytes, i: int, y: bytes, j: int) -> float:
    """Mean difference between frame i of x and frame j of y, on a sample of their 64x56 pixels."""
    return sum(abs(p - q) for p, q in zip(x[i * LOW:(i + 1) * LOW:11], y[j * LOW:(j + 1) * LOW:11])) / (LOW / 11)


def compare(low: bytes, decoded: bytes, n: int) -> str:
    """The conference on the 64x56 frames: '' when the n decoded frames match the n frames of low, with
    none repeated, missing or out of place; otherwise the reason."""
    if len(decoded) != n * LOW:
        return f"{len(decoded) // LOW} of {n} frames"
    bad = [i for i in range(n)
           if dif(low, i, decoded, i) > 8
           or (i and dif(low, i, low, i - 1) > 1.2
               and dif(decoded, i, decoded, i - 1) < .25 * dif(low, i, low, i - 1))]
    return f"frames {bad[:5]} ({len(bad)})" if bad else ""


def problem(ffmpeg: str, low: bytes, path: Path, n: int) -> str:
    """The conference of the movie at path, decoded back to 64x56, against low (see compare)."""
    decoded = subprocess.run(
        [ffmpeg, "-v", "error", "-i", str(path), "-vf", "scale=64:56:flags=area,format=rgb24",
         "-fps_mode", "passthrough", "-f", "rawvideo", "-"],
        capture_output=True, **hu._process_flags()).stdout
    return compare(low, decoded, n)


def encoder_args(encoder: str, step: int) -> list[str]:
    """The encoder options at quality step (0 to STEPS - 1). Higher steps are larger and safer."""
    if encoder == "hevc_mf":
        return ["-c:v", "hevc_mf", "-hw_encoding", "1", "-rate_control", "quality", "-quality", str(70 + 8 * step)]
    if encoder == "hevc_nvenc":
        return ["-c:v", "hevc_nvenc", "-preset", "p5", "-rc", "vbr", "-cq", str(24 - 3 * step), "-b:v", "0"]
    if encoder == "h264_mf":
        return ["-c:v", "h264_mf", "-rate_control", "quality", "-quality", str(70 + 8 * step)]
    raise ValueError(f"unknown encoder: {encoder}")


def encoder_command(ffmpeg: str, encoder: str, step: int, out: Path) -> list[str]:
    """ffmpeg reads the corrected frames from its standard input and writes one movie to out."""
    return [
        ffmpeg, "-v", "error", "-y", "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{OUT_W}x{OUT_H}",
        "-framerate", str(FPS), "-i", "pipe:0",
        "-vf", "scale=out_color_matrix=bt709:out_range=tv,format=nv12,setsar=1",
        *encoder_args(encoder, step),
        "-colorspace", "bt709", "-color_primaries", "bt709", "-color_trc", "bt709", "-color_range", "tv",
        str(out),
    ]


def _tail(path: Path) -> str:
    try:
        return path.read_bytes()[-300:].decode("utf-8", "replace").strip()
    except OSError:
        return ""


def run_tool(command: list[str], cancel, data: bytes | None = None) -> tuple[int, bytes, bytes]:
    """Runs a command to its end and returns (code, stdout, stderr). Stops it when cancel is set."""
    proc = subprocess.Popen(command, stdin=subprocess.PIPE if data is not None else subprocess.DEVNULL,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, **hu._process_flags())
    out = err = b""
    try:
        first = True
        while True:
            try:
                out, err = proc.communicate(input=data if first else None, timeout=POLL_SECONDS)
                break
            except subprocess.TimeoutExpired:
                first = False
                if cancel.is_set():
                    raise hu.Cancelled() from None
    except BaseException:
        hu._kill(proc)
        raise
    return proc.returncode, out, err


def ordered_map(pool: concurrent.futures.ProcessPoolExecutor, fn, jobs: Iterable,
                cancel) -> Iterator:
    """pool.map in order, with at most POOL_WINDOW jobs submitted, so results do not pile up in memory.
    Raises hu.Cancelled when cancel is set while waiting."""
    pending: collections.deque = collections.deque()
    source = iter(jobs)
    try:
        while True:
            while len(pending) < POOL_WINDOW:
                try:
                    job = next(source)
                except StopIteration:
                    break
                pending.append(pool.submit(fn, job))
            if not pending:
                return
            future = pending[0]
            while True:
                try:
                    result = future.result(timeout=POLL_SECONDS)
                    break
                except concurrent.futures.TimeoutError:
                    if cancel.is_set():
                        raise hu.Cancelled() from None
            pending.popleft()
            yield result
    finally:
        for future in pending:
            future.cancel()


def _run_encoder(ffmpeg: str, encoder: str, step: int, out: Path, pairs: Iterator, n: int, cancel) -> str:
    """Feeds (corrected frame, 64x56 copy) pairs to the encoder, then runs the conference on its movie."""
    log = out.with_name(out.name + ".log")
    lows: list[bytes] = []
    with open(log, "wb") as errors:
        proc = subprocess.Popen(encoder_command(ffmpeg, encoder, step, out), stdin=subprocess.PIPE,
                                stdout=subprocess.DEVNULL, stderr=errors, **hu._process_flags())
        broken = False
        try:
            for z, low in pairs:
                if cancel.is_set():
                    raise hu.Cancelled()
                try:
                    proc.stdin.write(z)
                except OSError:  # the encoder stopped reading; its exit code says why
                    broken = True
                    break
                lows.append(low)
        except BaseException:
            stop_process(proc)
            raise
        finally:
            close = getattr(pairs, "close", None)
            if close is not None:
                close()
        try:
            proc.stdin.close()
        except OSError:
            broken = True
        rc = proc.wait()
    if rc or broken:
        return f"the encoder stopped with code {rc}: {_tail(log)}"
    log.unlink(missing_ok=True)
    return problem(ffmpeg, b"".join(lows), out, n)


def encode(pool, ffmpeg: str, encoder: str, step: int, source: list[bytes], upscaled: Path,
           out: Path, cancel) -> str:
    """Encodes one block from its source frames and the upscaled PNGs (%05d.png) in upscaled.
    Returns '' when the movie at out passes the conference, otherwise the reason."""
    jobs = ((raw, str(upscaled / f"{k:05d}.png")) for k, raw in enumerate(source))
    return _run_encoder(ffmpeg, encoder, step, out, ordered_map(pool, correct, jobs, cancel), len(source), cancel)


def _synthetic(k: int) -> Image.Image:
    """A frame of a moving test picture: the conference needs a change from one frame to the next."""
    img = Image.new("RGB", (OUT_W, OUT_H), (30 + 3 * k % 150, 90, 140))
    draw = ImageDraw.Draw(img)
    x = 60 + (k * 23) % (OUT_W - 600)
    draw.rectangle((x, 500, x + 300, 800), fill=(240, 200, 60))
    draw.ellipse((200 + 5 * k, 100, 520 + 5 * k, 420), fill=(20, 20, 20))
    return img


def _probe_pairs(cancel) -> Iterator[tuple[bytes, bytes]]:
    for k in range(PROBE_FRAMES):
        if cancel.is_set():
            raise hu.Cancelled()
        frame = _synthetic(k)
        yield frame.tobytes(), frame.resize((LOW_W, LOW_H), Image.BOX).tobytes()


def probe_encoder(ffmpeg: str, encoder: str, work: Path, cancel) -> str:
    """'' when encoder passes the conference on PROBE_FRAMES synthetic frames, otherwise the reason."""
    work.mkdir(parents=True, exist_ok=True)
    out = work / f"probe-{encoder}.mp4"
    try:
        return _run_encoder(ffmpeg, encoder, 0, out, _probe_pairs(cancel), PROBE_FRAMES, cancel)
    finally:
        out.unlink(missing_ok=True)


def choose_encoder(ffmpeg: str, work: Path, cancel, report=print) -> str:
    """The first of ENCODERS that passes probe_encoder. Raises NoEncoder when none does."""
    for encoder in ENCODERS:
        reason = probe_encoder(ffmpeg, encoder, work, cancel)
        if not reason:
            return encoder
        report(f"encoder {encoder} does not pass the probe: {reason}")
    raise NoEncoder()


def clean(limpador: str, src: Path, dst: Path, n: int, cancel) -> str:
    """Runs the movie cleaner on the n frames of src into dst. '' when it succeeds, else the reason."""
    code, _, err = run_tool([limpador, str(src), str(dst), str(n)], cancel)
    if code:
        tail = err.decode("utf-8", "replace").strip()[-300:]
        return f"the cleaner stopped with code {code}: {tail}"
    return ""


def frame_count(ffmpeg: str, path: Path, cancel) -> int | None:
    """The frames of the movie at path, counted from its packets (no decoding). None when it cannot be read."""
    code, out, _ = run_tool([ffmpeg, "-v", "error", "-i", str(path), "-map", "0:v", "-c", "copy", "-f", "framecrc",
                             "-"], cancel)
    if code:
        return None
    return sum(1 for line in out.splitlines() if line.strip() and not line.startswith(b"#"))


def upscaled_count(folder: Path) -> int:
    return sum(1 for entry in os.scandir(folder) if entry.name.endswith(".png"))


def start_decoder(ffmpeg: str, mvi: Path, key: bytes, log: Path) -> tuple[subprocess.Popen, threading.Thread]:
    """Starts the decoder: its input is the decrypted movie, fed by a thread; its output is raw RGB24 frames."""
    with open(log, "wb") as errors:
        proc = subprocess.Popen(
            [ffmpeg, "-v", "error", "-f", "mpeg", "-i", "pipe:0", "-map", "0:v", "-fps_mode", "passthrough",
             "-pix_fmt", "rgb24", "-f", "rawvideo", "pipe:1"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=errors, **hu._process_flags())
    feeder = threading.Thread(target=_feed, args=(proc, mvi, key), name="hdmovies-feed", daemon=True)
    feeder.start()
    return proc, feeder


def _feed(proc: subprocess.Popen, mvi: Path, key: bytes) -> None:
    try:
        for piece in chave.decrypt_pieces(mvi, key):
            proc.stdin.write(piece)
    except (OSError, ValueError):
        # The decoder stopped reading, or the movie could not be read. Closing its input ends it; the
        # frame count then fails the movie.
        pass
    finally:
        try:
            proc.stdin.close()
        except OSError:
            pass


class FrameReader:
    """The frames of one movie, read in order from the decoder's output. Frames are kept only while a
    block may still need them."""

    def __init__(self, stream, total: int) -> None:
        self._stream = stream
        self.total = total
        self.next = 0
        self._window: collections.deque = collections.deque()

    def read_to(self, end: int) -> None:
        """Reads frames until frame end - 1 is in hand. Raises Failed when the movie ends before that."""
        while self.next < end:
            data = self._stream.read(FS)
            if len(data) != FS:
                raise Failed(f"the movie has {self.next} frames, {self.total} expected")
            self._window.append((self.next, data))
            self.next += 1

    def frames_between(self, start: int, end: int) -> list[bytes]:
        return [data for index, data in self._window if start <= index < end]

    def drop_before(self, start: int) -> None:
        while self._window and self._window[0][0] < start:
            self._window.popleft()

    def check_end(self) -> None:
        """Raises Failed when the decoder has more frames than the movie should have."""
        if self._stream.read(FS):
            raise Failed(f"the movie has more than {self.total} frames")


def clean_block(limpador: str, frames: list[bytes], window_start: int, start: int, end: int,
                folder: Path, cancel) -> str:
    """Cleans the window of frames (frame window_start of the movie is frames[0]) and writes the frames
    of the block, start to end, as 00000.png.. in folder/i. Returns '' or the reason."""
    folder.mkdir(parents=True, exist_ok=True)
    source = folder / "s.rgb"
    cleaned = folder / "m.rgb"
    inputs = folder / "i"
    inputs.mkdir(exist_ok=True)
    try:
        with open(source, "wb") as handle:
            for frame in frames:
                handle.write(frame)
        reason = clean(limpador, source, cleaned, len(frames), cancel)
        if reason:
            return reason
        source.unlink()
        if os.path.getsize(cleaned) != len(frames) * FS:
            return "the cleaner wrote a different number of frames"
        with open(cleaned, "rb") as handle:
            handle.seek((start - window_start) * FS)
            for k in range(end - start):
                if cancel.is_set():
                    raise hu.Cancelled()
                data = handle.read(FS)
                Image.frombytes("RGB", (W, H), data).save(inputs / f"{k:05d}.png", compress_level=1)
        return ""
    finally:
        remove_file(source)
        remove_file(cleaned)


def read_info(work: Path) -> dict[str, str]:
    """The key=value lines of the movie's info.txt; empty when there is none or it cannot be read."""
    try:
        text = (work / INFO_FILE).read_text(encoding="utf-8")
    except (OSError, ValueError):  # ValueError: not UTF-8
        return {}
    info: dict[str, str] = {}
    for line in text.splitlines():
        key, sep, value = line.partition("=")
        if sep:
            info[key] = value
    return info


def write_info(work: Path, info: dict[str, str]) -> None:
    """Writes info.txt atomically."""
    work.mkdir(parents=True, exist_ok=True)
    temporary = work / f"{INFO_FILE}.tmp"
    temporary.write_text("".join(f"{key}={value}\n" for key, value in info.items()), encoding="utf-8")
    os.replace(temporary, work / INFO_FILE)
