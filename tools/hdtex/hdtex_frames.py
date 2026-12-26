#!/usr/bin/env python3
"""HD cells upscaled in the context the game draws them.

A painel cell is drawn either inside a mosaic (tiles placed next to each other on
screen, e.g. a window border) or repeated at its own size (a background). Upscaling
each cell alone gives edges that do not meet their neighbours. This tool upscales
each cell with the cells the draws put around it:

* mosaic: the cell is placed in a 3 x 3 layout of same-size cells, using the
  texels that the draws show at its eight screen neighbours;
* repeated background: when a neighbour holds the same texels, the margin is
  filled periodically with the cell's own texels, so the upscaled edges meet
  without a seam;
* otherwise the margin repeats the cell's edge texels.

The contexts go through hdtex_upscale.run (same colour checks, alpha rules and
model). Each cell is then cut from its context with the one-texel border of the
package format, and a cell that occurs in several contexts is the mean of its
crops.

Input:  a capture folder with draws.tsv, textures.tsv and tex/ (whole textures as
        PNG, RGBA, alpha 0..255), and the regioes.txt that declares the groups.
Output: <saida>/<grupo>/<chave>.png, the same cell format as hdtex_upscale.py.
With --pacote DIR, a cell whose key is already in a group folder of DIR that this run
does not build is not written, so the other group keeps its art.

Each run empties the frames and ups folders of its work folder first. The upscaler
skips an output that exists, so a leftover from an earlier run would stand in for a
context of this one. With keep_work (and a tag naming the upscaler setup), the
folders are kept: each context is named by its content and the tag, so a finished
upscale is reused only for the same context under the same setup, and a run that
was cancelled picks up where it stopped.

Only Pillow is needed. No game data is stored here.
"""

from __future__ import annotations

import argparse
import csv
import hashlib
import os
import re
import shutil
import sys
import threading
from collections.abc import Callable, Iterable
from dataclasses import dataclass
from pathlib import Path

from PIL import Image

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import dq8_textures as dq  # noqa: E402
import hdtex_upscale as hu  # noqa: E402

# Texels of context on each side of a cell, at most. A cell narrower than this takes
# its own width, so the 3 x 3 layout of a 32-texel tile is kept.
MARGIN_MAX = 32
TEXTURE_FILE_RE = re.compile(r"[^\\/]+$")
# Texel coordinates are whole numbers in draws.tsv; a draw with fractional texels is not used.
# A 1:1 draw also needs whole screen positions, to serve as a neighbour of another cell.
WHOLE_TOLERANCE = 1e-3

Rect = tuple[int, int, int, int]  # x0, y0, x1, y1, half open


@dataclass(frozen=True)
class Sprite:
    tex: str
    rect: Rect    # texels read by the sprite (whole numbers)
    sx: float     # screen position of texel (rect[0], rect[1]); map icons are fractional
    sy: float
    scale1: bool  # drawn 1:1 at whole screen positions and not mirrored


@dataclass(frozen=True)
class TextureInfo:
    psm: str
    path: str


@dataclass
class Capture:
    folder: str
    sprites: list[Sprite]
    textures: dict[str, TextureInfo]


@dataclass
class Frame:
    group: str
    key: str
    w: int
    h: int
    mx: int
    my: int
    image: Image.Image          # RGBA context, (w + 2 mx) x (h + 2 my)
    index: int = 0
    digest: str = ""            # hash of the context and its cell, set by collect_frames
    stem: str = ""              # file stem of the context, set by name_frames


def _whole(value: float) -> int | None:
    rounded = round(value)
    return rounded if abs(value - rounded) < WHOLE_TOLERANCE else None


def read_sprites(folder: str, warn: Callable[[str], None]) -> list[Sprite]:
    """Sprite draws of a capture, with whole texel and screen coordinates only."""
    sprites: list[Sprite] = []
    skipped = 0
    with open(os.path.join(folder, "draws.tsv"), encoding="utf-8", newline="") as f:
        for row in csv.DictReader(f, delimiter="\t"):
            if row["prim"] != "sprite":
                continue
            texels = [_whole(float(row[k])) for k in ("u0", "v0", "u1", "v1")]
            if None in texels:
                skipped += 1
                continue
            u0, v0, u1, v1 = texels
            sx0, sy0, sx1, sy1 = (float(row[k]) for k in ("sx0", "sy0", "sx1", "sy1"))
            mirrored = u1 < u0 or v1 < v0 or sx1 < sx0 or sy1 < sy0
            scale1 = (not mirrored and abs((sx1 - sx0) - (u1 - u0)) < WHOLE_TOLERANCE
                      and abs((sy1 - sy0) - (v1 - v0)) < WHOLE_TOLERANCE
                      and _whole(sx0) is not None and _whole(sy0) is not None)
            sprites.append(Sprite(row["tex_id"], (min(u0, u1), min(v0, v1), max(u0, u1), max(v0, v1)),
                                  min(sx0, sx1), min(sy0, sy1), scale1))
    if skipped:
        warn(f"{folder}: {skipped} sprite draws with fractional texel coordinates skipped")
    return sprites


def read_textures(folder: str, warn: Callable[[str], None]) -> dict[str, TextureInfo]:
    """Texture ids of a capture, each with its pixel format and whole-texture PNG."""
    textures: dict[str, TextureInfo] = {}
    with open(os.path.join(folder, "textures.tsv"), encoding="utf-8", newline="") as f:
        for row in csv.DictReader(f, delimiter="\t"):
            found = TEXTURE_FILE_RE.search(row["png"])
            if found is None:
                warn(f"{folder}: no PNG name for texture {row['id']}")
                continue
            path = os.path.join(folder, "tex", found.group(0))
            if not os.path.isfile(path):
                warn(f"{folder}: texture file missing for {row['id']}")
                continue
            textures[row["id"]] = TextureInfo(row["tpsm"], path)
    return textures


def load_capture(folder: str, warn: Callable[[str], None]) -> Capture:
    folder = os.path.abspath(folder)
    return Capture(folder, read_sprites(folder, warn), read_textures(folder, warn))


def cell_key(rgba: Image.Image) -> str:
    """Region key of a cell, from its PNG-alpha texels (the same test as the captures)."""
    w, h = rgba.size
    return dq.region_key(dq.png_to_gs_alpha(rgba.tobytes()), w, h)


def cells_of(rect: Rect, tex_w: int, tex_h: int, indexed: bool,
             regions: list[hu.Region]) -> list[tuple[hu.Region, Rect]]:
    """Declared cells a sprite reads: the whole cell, or a part of a parcial one in an
    indexed texture. Same rule as the engine (sdlgpu_backend hdTexturePackSprite)."""
    found = []
    for region in regions:
        if (region.tex_w, region.tex_h) != (tex_w, tex_h):
            continue
        for cy in range(region.y, region.y + region.h, region.cell_h):
            for cx in range(region.x, region.x + region.w, region.cell_w):
                cell = (cx, cy, cx + region.cell_w, cy + region.cell_h)
                whole = cell == rect
                part = (region.partial and indexed and not whole and
                        cell[0] <= rect[0] and cell[1] <= rect[1] and
                        rect[2] <= cell[2] and rect[3] <= cell[3])
                if whole or part:
                    found.append((region, cell))
    return found


def margins(w: int, h: int) -> tuple[int, int]:
    return min(w, MARGIN_MAX), min(h, MARGIN_MAX)


def clamp_pad(cell: Image.Image, mx: int, my: int) -> Image.Image:
    """The cell in a canvas of margins mx, my, the margins repeating its edge texels."""
    w, h = cell.size
    full_w = w + 2 * mx
    out = Image.new("RGBA", (full_w, h + 2 * my))
    out.paste(cell, (mx, my))
    nearest = Image.Resampling.NEAREST
    out.paste(cell.crop((0, 0, 1, h)).resize((mx, h), nearest), (0, my))
    out.paste(cell.crop((w - 1, 0, w, h)).resize((mx, h), nearest), (mx + w, my))
    top = out.crop((0, my, full_w, my + 1)).resize((full_w, my), nearest)
    out.paste(top, (0, 0))
    bottom = out.crop((0, my + h - 1, full_w, my + h)).resize((full_w, my), nearest)
    out.paste(bottom, (0, my + h))
    return out


def periodic_pad(cell: Image.Image, mx: int, my: int) -> Image.Image:
    """The cell tiled periodically, cropped to the canvas of margins mx, my.

    mx <= w and my <= h, so the nine copies around the cell cover the whole canvas.
    """
    w, h = cell.size
    out = Image.new("RGBA", (w + 2 * mx, h + 2 * my))
    for ty in (-1, 0, 1):
        for tx in (-1, 0, 1):
            out.paste(cell, (mx + tx * w, my + ty * h))
    return out


def make_frame(group: str, key: str, cell: Image.Image,
               neighbours: dict[tuple[int, int], Image.Image]) -> Frame:
    """The context of one cell: the cell, its drawn neighbours, and the margins."""
    w, h = cell.size
    mx, my = margins(w, h)
    repeated = any(n.tobytes() == cell.tobytes() for n in neighbours.values())
    canvas = periodic_pad(cell, mx, my) if repeated else clamp_pad(cell, mx, my)
    for (dx, dy), nb in neighbours.items():
        canvas.paste(nb, (mx + dx * w, my + dy * h))
    canvas.paste(cell, (mx, my))
    return Frame(group, key, w, h, mx, my, canvas)


def collect_frames(captures: Iterable[Capture], regions: list[hu.Region],
                   groups: frozenset[str], warn: Callable[[str], None],
                   cancel: threading.Event | None = None) -> list[Frame]:
    """One frame per distinct context of every declared cell of `groups` the captures draw.

    Every declared region takes part in the match, the groups not built here too: a sprite
    that reads a whole cell takes that cell only, so a parcial cell it also lies in is not
    drawn for it, as in the engine (hdTexturePackSprite). cancel, when given, is checked at
    each sprite: once set, the collection raises hu.Cancelled.
    """
    by_size: dict[tuple[int, int], list[hu.Region]] = {}
    for region in regions:
        by_size.setdefault((region.tex_w, region.tex_h), []).append(region)
    frames: list[Frame] = []
    seen: dict[str, Frame] = {}
    for cap in captures:
        # Neighbour lookup: same texture, same size, 1:1 draws at a screen position.
        at_screen: dict[tuple[str, int, int, float, float], Rect] = {}
        for s in cap.sprites:
            if s.scale1:
                at_screen[(s.tex, s.rect[2] - s.rect[0], s.rect[3] - s.rect[1], s.sx, s.sy)] = s.rect
        tex_images: dict[str, Image.Image] = {}
        for s in cap.sprites:
            if cancel is not None and cancel.is_set():
                raise hu.Cancelled()
            info = cap.textures.get(s.tex)
            if info is None or not by_size:
                continue
            if s.tex not in tex_images:
                with Image.open(info.path) as im:
                    tex_images[s.tex] = im.convert("RGBA")
            tex = tex_images[s.tex]
            tex_w, tex_h = tex.size
            indexed = info.psm.startswith("T")
            matches = cells_of(s.rect, tex_w, tex_h, indexed, by_size.get((tex_w, tex_h), []))
            if any(cell == s.rect for _, cell in matches):
                matches = [(region, cell) for region, cell in matches if cell == s.rect]
            for region, cell in matches:
                if region.group not in groups:
                    continue
                if cell[2] > tex_w or cell[3] > tex_h:
                    warn(f"{cap.folder}: cell {cell} lies outside texture {s.tex}")
                    continue
                w, h = cell[2] - cell[0], cell[3] - cell[1]
                content = tex.crop(cell)
                key = cell_key(content)
                neighbours: dict[tuple[int, int], Image.Image] = {}
                if s.scale1:
                    cx = s.sx + (cell[0] - s.rect[0])
                    cy = s.sy + (cell[1] - s.rect[1])
                    for dy in (-1, 0, 1):
                        for dx in (-1, 0, 1):
                            if (dx, dy) == (0, 0):
                                continue
                            rect = at_screen.get((s.tex, w, h, cx + dx * w, cy + dy * h))
                            if rect is not None:
                                neighbours[(dx, dy)] = tex.crop(rect)
                frame = make_frame(region.group, key, content, neighbours)
                digest = hashlib.sha1(
                    frame.image.tobytes() + repr((region.group, key, w, h, frame.mx, frame.my)).encode()
                ).hexdigest()
                if digest in seen:
                    continue
                frame.digest = digest
                seen[digest] = frame
                frames.append(frame)
    return frames


def name_frames(frames: list[Frame], content_tag: str | None) -> None:
    """Set each frame's index and file stem.

    Index stems (000001, 000002, ...) when content_tag is None. Otherwise the stem is a hash
    of the context and the tag, so a stored upscale is reused only for the same context
    under the same setup.
    """
    for index, frame in enumerate(frames, start=1):
        frame.index = index
        if content_tag is None:
            frame.stem = f"{index:06d}"
        else:
            frame.stem = hashlib.sha1(f"{content_tag}|{frame.digest}".encode()).hexdigest()


def write_frames(frames: list[Frame], frames_dir: str, content_tag: str | None = None) -> None:
    """Write each context as <grupo>/<stem>_<W>x<H>.png, the input layout of hdtex_upscale."""
    name_frames(frames, content_tag)
    for frame in frames:
        group_dir = os.path.join(frames_dir, frame.group)
        os.makedirs(group_dir, exist_ok=True)
        dest = os.path.join(group_dir, f"{frame.stem}_{frame.image.width}x{frame.image.height}.png")
        partial = dest + ".partial"
        frame.image.save(partial, format="PNG")
        os.replace(partial, dest)


def _prune_stale(frames_dir: str, ups_dir: str, frames: list[Frame]) -> None:
    """Remove the files of contexts this run does not use (keep_work runs only)."""
    keep = {(frames_dir, f.group, f"{f.stem}_{f.image.width}x{f.image.height}.png") for f in frames}
    keep |= {(ups_dir, f.group, f"{f.stem}.png") for f in frames}
    for root in (frames_dir, ups_dir):
        if not os.path.isdir(root):
            continue
        for group in os.listdir(root):
            group_dir = os.path.join(root, group)
            if not os.path.isdir(group_dir):
                continue
            for name in os.listdir(group_dir):
                path = os.path.join(group_dir, name)
                if os.path.isfile(path) and (root, group, name) not in keep:
                    os.remove(path)


def keys_in_other_groups(pacote: str, groups: frozenset[str]) -> frozenset[str]:
    """Keys that already have a PNG in a group folder of pacote that this run does not build."""
    if not os.path.isdir(pacote):
        raise FileNotFoundError(f"package folder not found: {pacote}")
    keys: set[str] = set()
    for group_entry in os.scandir(pacote):
        if not group_entry.is_dir() or group_entry.name in groups:
            continue
        for entry in os.scandir(group_entry.path):
            if entry.is_file() and entry.name.endswith(".png"):
                keys.add(entry.name[:-len(".png")])
    return frozenset(keys)


def _read_cell(frame: Frame, ups_dir: str, warn: Callable[[str], None]) -> Image.Image | None:
    """The cell cut from its upscaled context, or None when that output is missing or the wrong size."""
    path = os.path.join(ups_dir, frame.group, frame.stem + ".png")
    if not os.path.isfile(path):
        return None
    with Image.open(path) as im:
        up = im.convert("RGBA")
    expected = ((frame.image.width + 2) * hu.FACTOR, (frame.image.height + 2) * hu.FACTOR)
    if up.size != expected:
        warn(f"{path}: size {up.size}, expected {expected}")
        return None
    box = (frame.mx * hu.FACTOR, frame.my * hu.FACTOR,
           (frame.mx + frame.w + 2) * hu.FACTOR, (frame.my + frame.h + 2) * hu.FACTOR)
    return up.crop(box)


def cut_cells(frames: list[Frame], ups_dir: str, saida: str,
              warn: Callable[[str], None], kept: frozenset[str] = frozenset(),
              progress: hu.Progress | None = None,
              cancel: threading.Event | None = None) -> dict:
    """Cut each cell from its upscaled context and average the cells that share a key.

    A cell whose key is in `kept` is not written; the count goes to summary["kept"].
    """
    mean: dict[tuple[str, str], tuple[int, Image.Image]] = {}
    summary = {"frames": len(frames), "missing": 0, "cells": 0, "kept": 0}
    for number, frame in enumerate(frames, start=1):
        if cancel is not None and cancel.is_set():
            raise hu.Cancelled()
        cell = _read_cell(frame, ups_dir, warn)
        if cell is None:
            summary["missing"] += 1
        else:
            slot = (frame.group, frame.key)
            if slot not in mean:
                mean[slot] = (1, cell)
            else:
                n, acc = mean[slot]
                n += 1
                mean[slot] = (n, Image.blend(acc, cell, 1.0 / n))
        if progress is not None:
            progress("cut", number, len(frames))
    written = 0
    for (group, key), (_, image) in mean.items():
        if key in kept:
            summary["kept"] += 1
            continue
        group_dir = os.path.join(saida, group)
        os.makedirs(group_dir, exist_ok=True)
        dest = os.path.join(group_dir, key + ".png")
        partial = dest + ".partial"
        image.save(partial, format="PNG")
        os.replace(partial, dest)
        written += 1
    summary["cells"] = written
    return summary


def run(captures: list[str], regions_file: str, saida: str, work: str,
        upscaler: hu.Upscaler, groups: frozenset[str],
        warn: Callable[[str], None] = print, pacote: str | None = None, *,
        keep_work: bool = False, tag: str = "", fallback: hu.Upscaler | None = None,
        progress: hu.Progress | None = None, cancel: threading.Event | None = None) -> dict:
    """Frames of the captures' cells, upscaled once per group folder, then cut into saida.

    Without keep_work the frames and ups folders of work are deleted first, so every context
    is upscaled again. With keep_work, they are kept: finished upscales are reused, the
    contexts no longer used are removed, and tag (required, e.g. the model name) names the
    upscaler setup so that outputs of another setup are not reused. With pacote, see
    keys_in_other_groups. fallback, progress and cancel go to hdtex_upscale.run; the
    progress also reports the "cut" stage. A cancelled run raises hu.Cancelled.
    """
    if keep_work and not tag:
        raise ValueError("keep_work needs a tag that names the upscaler setup, e.g. the model")
    regions = [r for lst in hu.parse_regions(regions_file, warn).values() for r in lst]
    loaded = [load_capture(c, warn) for c in captures]
    frames = collect_frames(loaded, regions, groups, warn, cancel=cancel)
    kept = keys_in_other_groups(pacote, groups) if pacote else frozenset()
    frames_dir = os.path.join(work, "frames")
    ups_dir = os.path.join(work, "ups")
    if not keep_work:
        for stale in (frames_dir, ups_dir):
            if os.path.isdir(stale):
                shutil.rmtree(stale)
    os.makedirs(frames_dir, exist_ok=True)
    os.makedirs(ups_dir, exist_ok=True)
    write_frames(frames, frames_dir, content_tag=tag if keep_work else None)
    if keep_work:
        _prune_stale(frames_dir, ups_dir, frames)
    upscale_summary = hu.run(frames_dir, ups_dir, upscaler, warn=warn, fallback=fallback,
                             work=os.path.join(work, "batch"), progress=progress, cancel=cancel)
    cut = cut_cells(frames, ups_dir, saida, warn, kept, progress=progress, cancel=cancel)
    cut["upscale_errors"] = upscale_summary["errors"]
    return cut


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Upscale painel cells in the context the draws give them.")
    parser.add_argument("captura", nargs="+", help="capture folders with draws.tsv, textures.tsv, tex/")
    parser.add_argument("--regions", default=str(hu.REGIONS_DEFAULT),
                        help="regioes.txt that declares the groups")
    parser.add_argument("--group", action="append", required=True, metavar="GRUPO",
                        help="group to build (repeat for each group)")
    parser.add_argument("--upscaler", required=True, help="path to realesrgan-ncnn-vulkan executable")
    parser.add_argument("--model", default=hu.DEFAULT_MODEL, help=f"model name (default: {hu.DEFAULT_MODEL})")
    parser.add_argument("-m", "--models-dir", default=None,
                        help="models folder (default: models next to the executable)")
    parser.add_argument("--work", required=True,
                        help="folder for the contexts and their upscales; its frames and ups "
                             "folders are emptied at each run")
    parser.add_argument("--saida", required=True, help="output package folder")
    parser.add_argument("--pacote", default=None, metavar="DIR",
                        help="package folder: a cell whose key is already in one of its group "
                             "folders that this run does not build is not written")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        if not os.path.isfile(args.regions):
            raise FileNotFoundError(f"region file not found: {args.regions}")
        known = set(hu.parse_regions(args.regions, warn=lambda m: print(f"warning: {m}")))
        for name in sorted(set(args.group) - known):
            print(f"warning: group '{name}' has no entry in {args.regions}")
        upscaler = hu.realesrgan_upscaler(args.upscaler, args.model, args.models_dir)
        summary = run(args.captura, args.regions, args.saida, args.work, upscaler,
                      frozenset(args.group), warn=lambda m: print(f"warning: {m}"),
                      pacote=args.pacote)
    except (OSError, ValueError) as error:
        print(f"error: {error}")
        return 2
    print(f"contexts {summary['frames']}, cells {summary['cells']}, missing {summary['missing']}, "
          f"kept by --pacote {summary['kept']}, upscale errors {len(summary['upscale_errors'])}")
    for path, message in summary["upscale_errors"]:
        print(f"error: {path}: {message}")
    return 1 if summary["upscale_errors"] or summary["missing"] else 0


if __name__ == "__main__":
    raise SystemExit(main())
