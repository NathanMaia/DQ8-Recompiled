#!/usr/bin/env python3
"""Upscale raw GS texture captures to HD cell images with Real-ESRGAN.

Input:  <captura>/<grupo>/<chave>_<w>x<h>.png   raw RGBA region, alpha 0..255
Output: <saida>/<grupo>/<chave>.png             RGBA 8-bit, ((w+2)*4) x ((h+2)*4)

Each output has a 1-texel border that replicates the region edge. The model
sees CONTEXT texels of replicated padding around the region; the result is
cropped after upscaling. Only Pillow is needed. No game data is stored here.

A capture is a whole cell of regioes.txt. The game captures a region when a
sprite reads all of it, or, for a cell marked parcial, when a sprite reads part
of it. Either way the capture holds the whole cell and never a part of one.

A batch runs in a watched upscaler process: each output is written as soon as it
is complete, and progress is reported per capture. A run that reports a Vulkan
failure is refused even when it exits with code 0; its outputs are removed and
the batch is redone with the fallback upscaler, if one is given.
"""

from __future__ import annotations

import argparse
import ctypes
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
from collections.abc import Callable
from dataclasses import dataclass
from pathlib import Path

from PIL import Image, ImageChops, ImageFilter

FACTOR = 4
BORDER = 1
CONTEXT = 8
DEFAULT_MODEL = "realesrgan-x4plus-anime"
CAPTURE_RE = re.compile(r"^(?P<chave>.+)_(?P<w>\d+)x(?P<h>\d+)\.png$")
REGIONS_DEFAULT = Path(__file__).resolve().with_name("regioes.txt")
FILTERS = ("linear", "nearest")
REGIONS_NAME = "regioes.txt"
# Same rules as the C++ loader in src/gfx/gs/gs_texture_pack.cpp.
UINT32_MAX = 0xFFFFFFFF
UTF8_BOM = b"\xef\xbb\xbf"
FIELD_RE = re.compile(r"[^ \t\r\v\f]+")
NUMBER_RE = re.compile(r"[0-9]+")
GROUP_RE = re.compile(r"[A-Za-z0-9_-]+")
# Same limits as the C++ loader (src/gfx/gs/gs_texture_pack.h).
MAX_TEXTURE_SIDE = 1024
MAX_REGIONS = 4096
# Mean RGB error between the model's block mean and the source, before the colour fix,
# weighted by alpha: each texel with alpha above 0 counts with its alpha. A black,
# inverted or colour-shifted output exceeds it.
MAX_COLOUR_DEVIATION = 36.0
# Failures that end one item and not the run. SyntaxError is what Pillow raises
# for a broken PNG chunk, e.g. an ancillary chunk with an unknown method.
ITEM_ERRORS = (OSError, ValueError, SyntaxError)
# A Vulkan call that failed, e.g. "vkAllocateMemory failed -2". ncnn logs these on stderr
# and the process can still exit with code 0, so a run is judged by its stderr too.
FAILURE_RE = re.compile(r"\bvk\w+ failed")
# Seconds between checks of a running upscaler: cancellation, failure lines, new outputs.
POLL_SECONDS = 0.2
# The last 12 bytes of every complete PNG: the IEND chunk and its CRC.
PNG_END = b"\x00\x00\x00\x00IEND\xaeB`\x82"

# upscaler(src_dir, dst_dir): every PNG in src_dir -> same name in dst_dir, FACTOR x size.
Upscaler = Callable[[str, str], None]
# progress(stage, done, total). Stages: "prepare" (captures read), "upscale" (captures
# finished, written or failed) and "cut" (cells cut from their contexts, by hdtex_frames).
Progress = Callable[[str, int, int], None]


class Cancelled(Exception):
    """The cancel event was set. Outputs already written stay; the run stops."""


class UpscaleFailed(RuntimeError):
    """An upscaler run that cannot be trusted: a Vulkan failure or a non-zero exit.

    Its outputs are removed, and the batch goes to the fallback upscaler if there is one.
    """


@dataclass(frozen=True)
class Profile:
    """Arguments that change how realesrgan splits the work, not what it computes.

    tile: -t, texels per tile. A smaller tile needs less GPU memory.
    jobs: -j, load:process:save thread counts.
    """

    tile: int
    jobs: str


# The measured profile. It reproduces the approved package byte for byte on the maps.
MAIN_PROFILE = Profile(tile=200, jobs="1:1:1")
# The reserve profile, for a GPU with too little free memory for MAIN_PROFILE.
RESERVE_PROFILE = Profile(tile=128, jobs="1:1:1")


@dataclass(frozen=True)
class Capture:
    group: str
    key: str
    w: int
    h: int
    path: str


@dataclass(frozen=True)
class Region:
    group: str
    tex_w: int
    tex_h: int
    x: int
    y: int
    w: int
    h: int
    cell_w: int
    cell_h: int
    filter: str
    # The line carries the optional parcial mark (its eleventh field).
    partial: bool = False


def fill_transparent_colour(rgba: Image.Image) -> Image.Image:
    """Return RGB where alpha-0 texels take the colour of nearby opaque texels.

    Filling runs in rings from the opaque edge inwards. Each texel takes the
    weighted mean of its already-known 8-neighbours, so no channel-wise max
    halo appears. Texels with alpha > 0 keep their colour.
    """
    w, h = rgba.size
    raw = rgba.tobytes()
    red = list(raw[0::4])
    green = list(raw[1::4])
    blue = list(raw[2::4])
    weight = list(raw[3::4])
    known = [a > 0 for a in weight]

    def neighbours(i: int):
        x, y = i % w, i // w
        for ny in range(max(0, y - 1), min(h, y + 2)):
            for nx in range(max(0, x - 1), min(w, x + 2)):
                j = ny * w + nx
                if j != i:
                    yield j

    frontier = {j for i in range(w * h) if known[i] for j in neighbours(i) if not known[j]}
    while frontier:
        # Compute the whole ring from the state at the start of the ring.
        ring = []
        for i in frontier:
            sw = sr = sg = sb = 0
            for j in neighbours(i):
                if known[j]:
                    wj = weight[j]
                    sw += wj
                    sr += red[j] * wj
                    sg += green[j] * wj
                    sb += blue[j] * wj
            ring.append((i, round(sr / sw), round(sg / sw), round(sb / sw)))
        for i, r, g, b in ring:
            red[i], green[i], blue[i] = r, g, b
            known[i] = True
            weight[i] = 1
        frontier = {j for i, _, _, _ in ring for j in neighbours(i) if not known[j]}

    interleaved = bytearray(3 * w * h)
    interleaved[0::3] = bytes(red)
    interleaved[1::3] = bytes(green)
    interleaved[2::3] = bytes(blue)
    return Image.frombytes("RGB", (w, h), bytes(interleaved))


def pad_edge(img: Image.Image, margin: int) -> Image.Image:
    """Pad with replicated edge texels on all four sides, corners included."""
    w, h = img.size
    full_w = w + 2 * margin
    out = Image.new(img.mode, (full_w, h + 2 * margin))
    out.paste(img, (margin, margin))
    nearest = Image.Resampling.NEAREST
    out.paste(img.crop((0, 0, 1, h)).resize((margin, h), nearest), (0, margin))
    out.paste(img.crop((w - 1, 0, w, h)).resize((margin, h), nearest), (margin + w, margin))
    top = out.crop((0, margin, full_w, margin + 1)).resize((full_w, margin), nearest)
    out.paste(top, (0, 0))
    bottom = out.crop((0, margin + h - 1, full_w, margin + h)).resize((full_w, margin), nearest)
    out.paste(bottom, (0, margin + h))
    return out


def clamp_to_local_range(smooth: Image.Image, alpha: Image.Image) -> Image.Image:
    """Clamp a FACTOR x alpha to the min and max of the 5x5 source window of each texel.

    The 5x5 window covers every bicubic tap for each output pixel, so a
    fully transparent neighbourhood stays exactly 0 and a fully opaque one
    stays exactly 255. The same clamp holds the model's alpha (--model-alpha).
    """
    size = smooth.size
    low = alpha.filter(ImageFilter.MinFilter(5)).resize(size, Image.Resampling.NEAREST)
    high = alpha.filter(ImageFilter.MaxFilter(5)).resize(size, Image.Resampling.NEAREST)
    return ImageChops.darker(ImageChops.lighter(smooth, low), high)


def upscale_alpha(alpha: Image.Image) -> Image.Image:
    """Bicubic FACTOR x upscale of alpha, clamped to the local min/max."""
    size = (alpha.width * FACTOR, alpha.height * FACTOR)
    smooth = alpha.resize(size, Image.Resampling.BICUBIC)
    return clamp_to_local_range(smooth, alpha)


def lowfreq_colour_fix(model: Image.Image, source: Image.Image) -> Image.Image:
    """Move the model's mean colour per texel onto the source texel colour.

    The model keeps its high-frequency detail. Its low-frequency colour,
    averaged over each FACTOR x FACTOR block, is replaced by the source
    colour, so the result does not drift from the original.
    """
    block_mean = model.resize(source.size, Image.Resampling.BOX)
    delta = ImageChops.subtract(source, block_mean, 1.0, 128)
    delta_up = delta.resize(model.size, Image.Resampling.BILINEAR)
    return ImageChops.add(model, delta_up, 1.0, -128)


def prepare_input(rgba: Image.Image) -> tuple[Image.Image, Image.Image]:
    """Return (RGB, alpha) padded by CONTEXT texels, ready for the upscaler."""
    rgb = fill_transparent_colour(rgba)
    return pad_edge(rgb, CONTEXT), pad_edge(rgba.getchannel("A"), CONTEXT)


def opaque_colour_deviation(model: Image.Image, source: Image.Image,
                           alpha_padded: Image.Image) -> float:
    """Alpha-weighted mean RGB error: the model's block mean against the source.

    Each texel with alpha above 0 counts with its alpha, so a texel of alpha 0 is
    ignored and a nearly transparent one counts little. A black or colour-shifted
    output over partial alpha is therefore caught too. Measured before the colour
    fix, which would otherwise hide the error.
    """
    block_mean = model.resize(source.size, Image.Resampling.BOX).tobytes()
    reference = source.tobytes()
    alpha = alpha_padded.tobytes()
    total = weight = 0
    for texel, a in enumerate(alpha):
        if a:
            j = 3 * texel
            total += a * sum(abs(block_mean[j + c] - reference[j + c]) for c in range(3))
            weight += 3 * a
    return total / weight if weight else 0.0


def compose_output(model: Image.Image, source: Image.Image,
                   alpha_padded: Image.Image, w: int, h: int,
                   model_alpha: Image.Image | None = None) -> Image.Image:
    """Build the final RGBA cell from the model output and the padded input.

    model_alpha, when given, is the model's grey (mode L) output for alpha_padded. It
    replaces the bicubic alpha and is clamped to the same local 5x5 range.
    """
    expected = (source.width * FACTOR, source.height * FACTOR)
    if model.size != expected:
        raise ValueError(f"upscaler returned {model.size}, expected {expected}")
    deviation = opaque_colour_deviation(model, source, alpha_padded)
    if deviation > MAX_COLOUR_DEVIATION:
        raise ValueError(f"upscaler colour is off: mean error {deviation:.1f} on texels "
                         f"with alpha, limit {MAX_COLOUR_DEVIATION:g}")
    rgb = lowfreq_colour_fix(model, source)
    if model_alpha is None:
        alpha = upscale_alpha(alpha_padded)
    else:
        if model_alpha.size != expected:
            raise ValueError(f"upscaler returned alpha {model_alpha.size}, expected {expected}")
        alpha = clamp_to_local_range(model_alpha, alpha_padded)
    r, g, b = rgb.split()
    rgba = Image.merge("RGBA", (r, g, b, alpha))
    start = (CONTEXT - BORDER) * FACTOR
    box = (start, start,
           start + (w + 2 * BORDER) * FACTOR,
           start + (h + 2 * BORDER) * FACTOR)
    return rgba.crop(box)


def _fields(line: str) -> list[str]:
    """White-space fields of a line. A '#' starts a comment, as in the C++ loader."""
    hash_at = line.find("#")
    if hash_at >= 0:
        line = line[:hash_at]
    return FIELD_RE.findall(line)


def _parse_u32(text: str) -> int | None:
    """Unsigned decimal that fits in 32 bits, leading zeros allowed; None otherwise."""
    if NUMBER_RE.fullmatch(text) is None:
        return None
    digits = text.lstrip("0") or "0"
    if len(digits) > 10 or int(digits) > UINT32_MAX:
        return None
    return int(digits)


def is_reserved_windows_name(name: str) -> bool:
    """CON, PRN, AUX, NUL, COM1-COM9 and LPT1-LPT9, in any case: no folder can take them."""
    lower = name.lower()
    if lower in ("con", "prn", "aux", "nul"):
        return True
    return len(lower) == 4 and lower[:3] in ("com", "lpt") and "1" <= lower[3] <= "9"


def _region_from_fields(fields: list[str]) -> Region | str:
    """The region a 10- or 11-field line declares, or the reason the line is not valid.

    The checks run in the order of the C++ loader, so the first rule broken gives
    the reason.
    """
    group, *numbers, filt = fields[:10]
    if GROUP_RE.fullmatch(group) is None:
        return "group name must be letters, digits, '_' or '-'"
    if is_reserved_windows_name(group):
        return "group name is a reserved Windows device name"
    values = [_parse_u32(v) for v in numbers]
    if None in values:
        return "numbers must be unsigned decimal integers"
    tex_w, tex_h, x, y, w, h, cell_w, cell_h = values
    if tex_w == 0 or tex_h == 0:
        return "texture size must be positive"
    if tex_w > MAX_TEXTURE_SIDE or tex_h > MAX_TEXTURE_SIDE:
        return f"texture side must be at most {MAX_TEXTURE_SIDE} texels"
    if 0 in (w, h, cell_w, cell_h):
        return "rectangle and cell size must be positive"
    if w % cell_w or h % cell_h:
        return "cells must divide the rectangle exactly"
    if x + w > tex_w or y + h > tex_h:
        return "rectangle lies outside the texture"
    if filt not in FILTERS:
        return "filter must be linear or nearest"
    if len(fields) == 11 and fields[10] != "parcial":
        return "the eleventh field must be parcial"
    return Region(group, tex_w, tex_h, x, y, w, h, cell_w, cell_h, filt, len(fields) == 11)


def parse_regions(path: str, warn: Callable[[str], None] = print) -> dict[str, list[Region]]:
    """Read regioes.txt the way the C++ loader does.

    The first line must be 'version 1'; a UTF-8 BOM before it is allowed. Every
    other line with fields declares one grid. A line that does not parse, or that
    would take the pack past MAX_REGIONS cells, is skipped and reported through
    warn, and the rest of the file still loads.
    """
    with open(path, "rb") as f:
        data = f.read()
    if data.startswith(UTF8_BOM):
        data = data[len(UTF8_BOM):]
    lines = data.decode("utf-8", errors="replace").split("\n")
    if _fields(lines[0]) != ["version", "1"]:
        raise ValueError(f"{path}: first line must be 'version 1'")
    regions: dict[str, list[Region]] = {}
    cells = 0
    for number, line in enumerate(lines[1:], start=2):
        fields = _fields(line)
        if not fields:
            continue
        if len(fields) not in (10, 11):
            warn(f"{path}:{number}: expected 10 or 11 fields, found {len(fields)}; line ignored")
            continue
        region = _region_from_fields(fields)
        if isinstance(region, str):
            warn(f"{path}:{number}: {region}; line ignored")
            continue
        count = (region.w // region.cell_w) * (region.h // region.cell_h)
        if cells + count > MAX_REGIONS:
            warn(f"{path}:{number}: the pack would declare more than {MAX_REGIONS} "
                 f"regions; line ignored")
            continue
        cells += count
        regions.setdefault(region.group, []).append(region)
    return regions


def list_captures(folder: str, warn: Callable[[str], None] = print) -> list[Capture]:
    """List <folder>/<grupo>/<chave>_<w>x<h>.png, sorted for stable output."""
    captures = []
    for group_entry in sorted(os.scandir(folder), key=lambda e: e.name):
        if not group_entry.is_dir():
            continue
        for entry in sorted(os.scandir(group_entry.path), key=lambda e: e.name):
            if not entry.is_file():
                continue
            match = CAPTURE_RE.match(entry.name)
            if match is None:
                warn(f"skipped (name is not <chave>_<w>x<h>.png): {entry.path}")
                continue
            captures.append(Capture(group_entry.name, match["chave"],
                                    int(match["w"]), int(match["h"]), entry.path))
    return captures


def build_command(exe: str, model: str, models_dir: str | None, src: str, dst: str,
                  profile: Profile | None = None, scale: int = FACTOR) -> list[str]:
    """Command line for one batch folder. All paths are absolute.

    Without a profile this is the line the tool has always run: no -t and no -j. scale is the
    -s factor, FACTOR by default. models_dir None means the models folder next to the executable,
    as realesrgan_upscaler uses it.
    """
    if scale < 1:
        raise ValueError(f"scale must be at least 1, got {scale}")
    if models_dir is None:
        models_dir = os.path.join(os.path.dirname(os.path.abspath(exe)), "models")
    cmd = [
        os.path.abspath(exe),
        "-i", os.path.abspath(src),
        "-o", os.path.abspath(dst),
        "-n", model,
        "-s", str(scale),
        "-f", "png",
        "-m", os.path.abspath(models_dir),
    ]
    if profile is not None:
        cmd += ["-t", str(profile.tile), "-j", profile.jobs]
    return cmd


def _process_flags() -> dict:
    """On Windows: no console window, and below normal priority so the desktop stays responsive."""
    if os.name != "nt":
        return {}
    return {"creationflags": subprocess.CREATE_NO_WINDOW | subprocess.BELOW_NORMAL_PRIORITY_CLASS}


def _kill(proc: subprocess.Popen) -> None:
    """Stop the process and whatever it started. On Windows the upscaler may sit under a wrapper."""
    if os.name == "nt":
        subprocess.run(["taskkill", "/F", "/T", "/PID", str(proc.pid)], stdin=subprocess.DEVNULL,
                       capture_output=True, check=False, creationflags=subprocess.CREATE_NO_WINDOW)
    if proc.poll() is None:
        proc.kill()
    proc.wait()


# Windows Job Object limits, as in winnt.h and winbase.h.
JOB_OBJECT_EXTENDED_LIMIT_INFORMATION_CLASS = 9
JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE = 0x00002000
PROCESS_SET_QUOTA = 0x0100
PROCESS_TERMINATE = 0x0001


class _IoCounters(ctypes.Structure):
    _fields_ = [(name, ctypes.c_ulonglong) for name in (
        "ReadOperationCount", "WriteOperationCount", "OtherOperationCount",
        "ReadTransferCount", "WriteTransferCount", "OtherTransferCount")]


class _BasicLimits(ctypes.Structure):
    _fields_ = [
        ("PerProcessUserTimeLimit", ctypes.c_longlong),
        ("PerJobUserTimeLimit", ctypes.c_longlong),
        ("LimitFlags", ctypes.c_ulong),
        ("MinimumWorkingSetSize", ctypes.c_size_t),
        ("MaximumWorkingSetSize", ctypes.c_size_t),
        ("ActiveProcessLimit", ctypes.c_ulong),
        ("Affinity", ctypes.c_size_t),
        ("PriorityClass", ctypes.c_ulong),
        ("SchedulingClass", ctypes.c_ulong),
    ]


class _ExtendedLimits(ctypes.Structure):
    _fields_ = [
        ("BasicLimitInformation", _BasicLimits),
        ("IoInfo", _IoCounters),
        ("ProcessMemoryLimit", ctypes.c_size_t),
        ("JobMemoryLimit", ctypes.c_size_t),
        ("PeakProcessMemoryUsed", ctypes.c_size_t),
        ("PeakJobMemoryUsed", ctypes.c_size_t),
    ]


class _KillWithParent:
    """Windows: the upscaler joins a Job Object that ends its processes when the job closes.

    Only this process holds the job's handle, and Windows closes it when the process ends, even
    when the process is killed by force (TerminateProcess), which no finally clause can catch. So
    the upscaler, and anything it started, ends with it. attach returns None when the job cannot be
    made or the upscaler cannot join it; the run then goes on as it does on the other systems.
    """

    def __init__(self, kernel, job: int) -> None:
        self._kernel = kernel
        self._job = job

    @classmethod
    def attach(cls, proc: subprocess.Popen) -> "_KillWithParent | None":
        if os.name != "nt":
            return None
        try:
            return cls._join_job(proc.pid)
        except Exception:  # best effort: a missing or refused call leaves the run as it was
            return None

    @classmethod
    def _join_job(cls, pid: int) -> "_KillWithParent | None":
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel.CreateJobObjectW.argtypes = [ctypes.c_void_p, ctypes.c_wchar_p]
        kernel.CreateJobObjectW.restype = ctypes.c_void_p
        kernel.SetInformationJobObject.argtypes = [ctypes.c_void_p, ctypes.c_int,
                                                   ctypes.c_void_p, ctypes.c_ulong]
        kernel.SetInformationJobObject.restype = ctypes.c_int
        kernel.OpenProcess.argtypes = [ctypes.c_ulong, ctypes.c_int, ctypes.c_ulong]
        kernel.OpenProcess.restype = ctypes.c_void_p
        kernel.AssignProcessToJobObject.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        kernel.AssignProcessToJobObject.restype = ctypes.c_int
        kernel.CloseHandle.argtypes = [ctypes.c_void_p]
        kernel.CloseHandle.restype = ctypes.c_int

        job = kernel.CreateJobObjectW(None, None)
        if not job:
            return None
        limits = _ExtendedLimits()
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
        joined = False
        if kernel.SetInformationJobObject(job, JOB_OBJECT_EXTENDED_LIMIT_INFORMATION_CLASS,
                                          ctypes.byref(limits), ctypes.sizeof(limits)):
            process = kernel.OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE, 0, pid)
            if process:
                joined = bool(kernel.AssignProcessToJobObject(job, process))
                kernel.CloseHandle(process)
        if not joined:
            kernel.CloseHandle(job)
            return None
        return cls(kernel, job)

    def close(self) -> None:
        """Closes the job. The upscaler has already been stopped; this only drops the handle."""
        if self._job:
            self._kernel.CloseHandle(self._job)
            self._job = None


def _drain(stream, sink: list[str]) -> threading.Thread:
    """Read a pipe line by line on a thread, so a full pipe never stalls the upscaler."""
    def read() -> None:
        for line in iter(stream.readline, ""):
            sink.append(line)
        stream.close()

    reader = threading.Thread(target=read, daemon=True)
    reader.start()
    return reader


def _failure_line(lines: list[str]) -> str | None:
    """The first stderr line that reports a failed Vulkan call, or None."""
    for line in list(lines):
        if FAILURE_RE.search(line):
            return line.strip()[:200]
    return None


def _run_once(cmd: list[str], cancel: threading.Event | None) -> str | None:
    """Run realesrgan once. Returns None when it finished cleanly, else why its outputs are refused.

    stdin is the null device, so the process never waits for a console. A failure line on
    stderr ends the run at once. Raises Cancelled, after stopping the process, when cancel is set.
    """
    proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, text=True, errors="replace",
                            **_process_flags())
    guard = _KillWithParent.attach(proc)  # Windows: the upscaler dies even if this process is killed
    out_lines: list[str] = []
    err_lines: list[str] = []
    readers = [_drain(proc.stdout, out_lines), _drain(proc.stderr, err_lines)]
    try:
        while True:
            try:
                proc.wait(timeout=POLL_SECONDS)
                break
            except subprocess.TimeoutExpired:
                pass
            if cancel is not None and cancel.is_set():
                raise Cancelled()
            if _failure_line(err_lines) is not None:
                break
    finally:
        if proc.poll() is None:
            _kill(proc)
        for reader in readers:
            reader.join()
        if guard is not None:
            guard.close()
    failure = _failure_line(err_lines)
    if failure is not None:
        return f"realesrgan reported a failure: {failure}"
    if proc.returncode != 0:
        tail = "".join(err_lines or out_lines).strip()[-800:]
        return f"realesrgan exited with {proc.returncode}: {tail}"
    return None


def realesrgan_upscaler(exe: str, model: str = DEFAULT_MODEL, models_dir: str | None = None,
                        *, profile: Profile | None = None,
                        cancel: threading.Event | None = None,
                        scale: int = FACTOR) -> Upscaler:
    """Upscaler that runs realesrgan-ncnn-vulkan once per batch folder.

    A run that reports a failure, or exits non-zero, raises UpscaleFailed. profile adds -t
    and -j; None keeps the bare command line. cancel must be the same Event given to
    run(): when it is set, the running process is stopped. scale is the -s factor.
    """
    exe = os.path.abspath(exe)
    if not os.path.isfile(exe):
        raise FileNotFoundError(f"upscaler not found: {exe}")
    if models_dir is None:
        models_dir = os.path.join(os.path.dirname(exe), "models")
    if not os.path.isdir(models_dir):
        raise FileNotFoundError(f"models folder not found: {models_dir}")

    def upscale(src: str, dst: str) -> None:
        reason = _run_once(build_command(exe, model, models_dir, src, dst, profile, scale), cancel)
        if reason is not None:
            raise UpscaleFailed(reason)

    return upscale


class _Progress:
    """Hands the caller's progress callback the count of each stage. No callback costs nothing.

    A count equal to the last one reported for its stage is not repeated.
    """

    def __init__(self, callback: Progress | None, total: int) -> None:
        self.callback = callback
        self.total = total
        self.prepared = 0
        self.last: dict[str, int] = {}

    def report(self, stage: str, done: int) -> None:
        if self.callback is not None and self.last.get(stage) != done:
            self.last[stage] = done
            self.callback(stage, done, self.total)


def _cancelled(cancel: threading.Event | None) -> bool:
    return cancel is not None and cancel.is_set()


def _check_cancel(cancel: threading.Event | None) -> None:
    if _cancelled(cancel):
        raise Cancelled()


def _finished(summary: dict) -> int:
    """Captures of the run that are done, written or failed. Rolled-back outputs do not count."""
    return summary["processed"] + len(summary["errors"])


def _empty_dir(folder: str) -> None:
    for name in os.listdir(folder):
        os.remove(os.path.join(folder, name))


def _complete_png(path: str) -> bool:
    """True when the file ends with the IEND chunk, so its writer has finished it."""
    try:
        with open(path, "rb") as f:
            f.seek(0, os.SEEK_END)
            size = f.tell()
            if size < len(PNG_END):
                return False
            f.seek(size - len(PNG_END))
            return f.read() == PNG_END
    except OSError:
        return False


def run(captures_dir: str, out_dir: str, upscaler: Upscaler,
        force: bool = False, warn: Callable[[str], None] = print,
        model_alpha: frozenset[str] = frozenset(), *,
        fallback: Upscaler | None = None, work: str | None = None,
        progress: Progress | None = None, cancel: threading.Event | None = None) -> dict:
    """Process every capture that has no output yet (all of them with force).

    The groups in model_alpha also have their alpha upscaled by the model (see _run_group).
    fallback is tried for a batch whose upscaler run is refused. work is the folder where
    batch inputs and outputs are made; None uses the system temp folder. progress is called
    as each capture is read and as each one finishes. When cancel is set the run raises
    Cancelled; outputs already written stay. The same Event must reach realesrgan_upscaler
    so that a running process is stopped too.
    """
    captures_dir = os.path.abspath(captures_dir)
    out_dir = os.path.abspath(out_dir)
    if not os.path.isdir(captures_dir):
        raise NotADirectoryError(captures_dir)
    if work is not None:
        work = os.path.abspath(work)
        os.makedirs(work, exist_ok=True)
    summary: dict = {"processed": 0, "skipped": 0, "errors": []}
    groups: dict[str, list[Capture]] = {}
    for cap in list_captures(captures_dir, warn):
        groups.setdefault(cap.group, []).append(cap)
    plan: list[tuple[str, list[Capture]]] = []
    for group in sorted(groups):
        group_out = os.path.join(out_dir, group)
        pending = []
        for cap in groups[group]:
            if not force and os.path.exists(os.path.join(group_out, cap.key + ".png")):
                summary["skipped"] += 1
            else:
                pending.append(cap)
        if pending:
            plan.append((group, pending))
    counter = _Progress(progress, sum(len(pending) for _, pending in plan))
    for group, pending in plan:
        _check_cancel(cancel)
        _run_group(pending, os.path.join(out_dir, group), summary, upscaler=upscaler,
                   fallback=fallback, model_alpha=group in model_alpha, work=work,
                   progress=counter, cancel=cancel)
    return summary


def alpha_input_name(name: str) -> str:
    """The grey alpha input that goes with a batch input: 000001.png -> 000001_a.png."""
    return name[:-len(".png")] + "_a.png"


class _Batch:
    """One group's batch: the prepared inputs, the outputs of the current attempt, the counts."""

    def __init__(self, group_out: str, tmp: str, summary: dict, model_alpha: bool,
                 progress: _Progress, cancel: threading.Event | None) -> None:
        self.group_out = group_out
        self.src_dir = os.path.join(tmp, "in")
        self.dst_dir = os.path.join(tmp, "out")
        os.makedirs(self.src_dir)
        os.makedirs(self.dst_dir)
        self.summary = summary
        self.model_alpha = model_alpha
        self.progress = progress
        self.cancel = cancel
        self.items: dict[str, tuple[Capture, Image.Image]] = {}  # input name -> capture, padded alpha
        self.todo: dict[str, tuple[Capture, Image.Image]] = {}   # not yet written by this attempt
        self.written: list[str] = []                             # outputs this attempt wrote
        self.before: tuple[int, int] = (0, 0)                    # counts before this attempt

    def add(self, index: int, cap: Capture) -> None:
        """Read one capture and write its model input. A bad capture is an error for its item."""
        name = f"{index:06d}.png"
        try:
            with Image.open(cap.path) as im:
                rgba = im.convert("RGBA")
            if rgba.size != (cap.w, cap.h):
                raise ValueError(f"file is {rgba.width}x{rgba.height}, "
                                 f"name says {cap.w}x{cap.h}")
            rgb_pad, alpha_pad = prepare_input(rgba)
            rgb_pad.save(os.path.join(self.src_dir, name), format="PNG")
            if self.model_alpha:
                alpha_pad.convert("RGB").save(
                    os.path.join(self.src_dir, alpha_input_name(name)), format="PNG")
        except ITEM_ERRORS as error:
            self.summary["errors"].append((cap.path, str(error)))
        else:
            self.items[name] = (cap, alpha_pad)
        self.progress.prepared += 1
        self.progress.report("prepare", self.progress.prepared)

    def run(self, attempts: list[Upscaler]) -> None:
        """Upscale the prepared items. A refused attempt is rolled back and the next one tried."""
        for number, attempt in enumerate(attempts, start=1):
            try:
                self.upscale(attempt)
                return
            except UpscaleFailed as error:
                self.roll_back()
                if number == len(attempts):
                    self._fail(self.items, str(error))
                    return
            except Cancelled:
                raise
            except Exception as error:  # a crashed attempt fails every item that did not finish
                self._fail(self.todo, str(error))
                return

    def upscale(self, upscaler: Upscaler) -> None:
        """One attempt. Outputs are written here as they appear, while the upscaler still runs."""
        _empty_dir(self.dst_dir)
        self.todo = dict(self.items)
        self.written = []
        self.before = (self.summary["processed"], len(self.summary["errors"]))
        failure: list[BaseException] = []

        def work() -> None:
            try:
                upscaler(self.src_dir, self.dst_dir)
            except BaseException as error:  # re-raised on this thread below
                failure.append(error)

        worker = threading.Thread(target=work, daemon=True)
        worker.start()
        try:
            while worker.is_alive():
                if _cancelled(self.cancel):
                    worker.join()  # the upscaler stops its process when it sees the same event
                    raise Cancelled()
                self._write_ready(final=False)
                worker.join(POLL_SECONDS)
        except Cancelled:
            worker.join()
            if failure and isinstance(failure[0], UpscaleFailed):
                self.roll_back()  # a recusa ligou o cancel (Env.abort) antes de chegar aqui
            raise
        finally:
            worker.join()
        if failure:
            raise failure[0]
        _check_cancel(self.cancel)
        self._write_ready(final=True)

    def roll_back(self) -> None:
        """Remove what a refused attempt wrote and restore the counts it changed."""
        for dest in self.written:
            try:
                os.remove(dest)
            except OSError:
                pass
        self.written = []
        self.summary["processed"], errors = self.before
        del self.summary["errors"][errors:]

    def _fail(self, items: dict[str, tuple[Capture, Image.Image]], message: str) -> None:
        for cap, _ in items.values():
            self.summary["errors"].append((cap.path, message))

    def _write_ready(self, final: bool) -> None:
        """Write every item whose outputs are complete. final: the upscaler has exited."""
        for name in list(self.todo):
            _check_cancel(self.cancel)
            cap, alpha_pad = self.todo[name]
            if not final:
                needed = [os.path.join(self.dst_dir, name)]
                if self.model_alpha:
                    needed.append(os.path.join(self.dst_dir, alpha_input_name(name)))
                if not all(_complete_png(path) for path in needed):
                    continue
            del self.todo[name]
            try:
                self.written.append(self._write_item(cap, name, alpha_pad))
            except ITEM_ERRORS as error:
                self.summary["errors"].append((cap.path, str(error)))
            else:
                self.summary["processed"] += 1
            self.progress.report("upscale", _finished(self.summary))

    def _write_item(self, cap: Capture, name: str, alpha_pad: Image.Image) -> str:
        """Compose one cell from its upscaled output and write it atomically. Returns its path."""
        model_path = os.path.join(self.dst_dir, name)
        if not os.path.isfile(model_path):
            raise FileNotFoundError("upscaler produced no output for this item")
        with Image.open(model_path) as m:
            model = m.convert("RGB")
        with Image.open(os.path.join(self.src_dir, name)) as s:
            source = s.convert("RGB")
        alpha_model = None
        if self.model_alpha:
            alpha_path = os.path.join(self.dst_dir, alpha_input_name(name))
            if not os.path.isfile(alpha_path):
                raise FileNotFoundError("upscaler produced no alpha output for this item")
            with Image.open(alpha_path) as a:
                alpha_model = a.convert("L")
        result = compose_output(model, source, alpha_pad, cap.w, cap.h, alpha_model)
        os.makedirs(self.group_out, exist_ok=True)
        dest = os.path.join(self.group_out, cap.key + ".png")
        partial = dest + ".partial"
        result.save(partial, format="PNG")
        os.replace(partial, dest)
        return dest


def _run_group(pending: list[Capture], group_out: str, summary: dict, *,
               upscaler: Upscaler, fallback: Upscaler | None, model_alpha: bool,
               work: str | None, progress: _Progress, cancel: threading.Event | None) -> None:
    """Prepare one batch, upscale its folder, and write each output as it appears.

    With model_alpha, each item's padded alpha also goes into the batch, as a grey RGB
    image, and the model's answer replaces the bicubic alpha. The batch folder is made in
    work, or in the system temp folder when work is None, and removed at the end.
    """
    tmp = tempfile.mkdtemp(prefix="hdtex_", dir=work)
    try:
        batch = _Batch(group_out, tmp, summary, model_alpha, progress, cancel)
        for index, cap in enumerate(pending):
            _check_cancel(cancel)
            batch.add(index, cap)
        if batch.items:
            batch.run([upscaler] if fallback is None else [upscaler, fallback])
        progress.report("upscale", _finished(summary))
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def copy_regions(regions: str, out_dir: str) -> str:
    """Copy the region file into the output package as regioes.txt, byte for byte."""
    os.makedirs(out_dir, exist_ok=True)
    dest = os.path.join(os.path.abspath(out_dir), REGIONS_NAME)
    if os.path.normcase(os.path.abspath(regions)) != os.path.normcase(dest):
        shutil.copyfile(regions, dest)
    return dest


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Upscale hdtex captures with Real-ESRGAN.")
    parser.add_argument("captura", help="capture folder: <grupo>/<chave>_<w>x<h>.png")
    parser.add_argument("saida", help="output package folder")
    parser.add_argument("--upscaler", required=True,
                        help="path to realesrgan-ncnn-vulkan executable")
    parser.add_argument("--model", default=DEFAULT_MODEL,
                        help=f"model name (default: {DEFAULT_MODEL})")
    parser.add_argument("-m", "--models-dir", default=None,
                        help="models folder (default: models next to the executable)")
    parser.add_argument("--force", action="store_true",
                        help="redo outputs that already exist")
    parser.add_argument("--model-alpha", action="append", default=[], metavar="GRUPO",
                        help="also upscale this group's alpha with the model, as a grey image "
                             "in the same batch (repeat for each group)")
    parser.add_argument("--regions", default=str(REGIONS_DEFAULT),
                        help="regioes.txt: checks group names and is copied to the output folder")
    args = parser.parse_args(argv)

    try:
        if not os.path.isfile(args.regions):
            raise FileNotFoundError(f"region file not found, the package needs it: {args.regions}")
        known = set(parse_regions(args.regions, warn=lambda m: print(f"warning: {m}")))
        for name in sorted(os.listdir(args.captura)):
            if os.path.isdir(os.path.join(args.captura, name)) and name not in known:
                print(f"warning: group '{name}' has no entry in {args.regions}")
        model_alpha = frozenset(args.model_alpha)
        for name in sorted(model_alpha - known):
            print(f"warning: --model-alpha group '{name}' has no entry in {args.regions}")
        upscaler = realesrgan_upscaler(args.upscaler, args.model, args.models_dir)
        copy_regions(args.regions, args.saida)
        summary = run(args.captura, args.saida, upscaler, force=args.force,
                      model_alpha=model_alpha)
    except (OSError, ValueError) as error:
        print(f"error: {error}")
        return 2

    print(f"processed {summary['processed']}, skipped {summary['skipped']}, "
          f"errors {len(summary['errors'])}")
    for path, message in summary["errors"]:
        print(f"error: {path}: {message}")
    return 1 if summary["errors"] else 0


if __name__ == "__main__":
    sys.exit(main())
