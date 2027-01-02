"""Contract shared by the recipe modules and the package generator."""

from __future__ import annotations

import os
import threading
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable

import hdtex_upscale as hu
from PIL.PngImagePlugin import PngInfo

# RECEITA_MARCA is the recipe mark. Env.save writes it into every marked PNG as a tEXt mark (keyword MARCA_CHAVE,
# value str(RECEITA_MARCA)). The mark is the recipe of the package in which the marked art last changed, so the
# next mark will be 4 or more, never 3.
RECEITA_MARCA = 2
# RECEITA_PACOTE is the recipe of the package. trabalho.py writes it to status.txt as recipe=<n>, and the game
# offers Update HD art for a finished pack that names a lower number (kRecipe in src/ui/hdart_job.h). A zip or
# folder with every image of pacote.json and the marks at RECEITA_MARCA counts as this recipe (pacote_zip.py).
RECEITA_PACOTE = 3
MARCA_CHAVE = "hdtex-receita"
# Items whose finished image must carry the mark (see Env.done): every item of these groups,
# and the items with these keys. The key is the syscmd2 sheet, group paineis.
MARCA_GRUPOS = frozenset({"icones", "retratos"})
MARCA_CHAVES = frozenset({"cb8874eb4e6866c8"})
# Save retries when the target is held open (the game may have the PNG open on Windows).
# Same values as trabalho.REPLACE_TRIES and REPLACE_WAIT_SECONDS.
SAVE_TRIES = 60
SAVE_WAIT_SECONDS = 0.05

_PNG_END = b"IEND\xaeB`\x82"
_PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
# The body of the mark's tEXt chunk: keyword, a NUL, then the text.
_MARCA = MARCA_CHAVE.encode("latin-1") + b"\x00" + str(RECEITA_MARCA).encode("latin-1")


@dataclass
class Env:
    """What a recipe needs. A recipe module exposes run(items, env).

    items are the entries of pacote.json the module must produce; it skips
    those for which done() is true, never overwrites a finished file, saves
    through save(), calls env.emit(item) once per item (finished or skipped)
    and env.fail(item, message) for an item it cannot make. It raises
    hu.Cancelled when env.cancel is set.

    While items are being made, env.advance(items, fraction) says how far
    they are (0..1) and env.progress(items, start, end) gives a hu.Progress
    that does it from the upscaler's count. env.abort(message) ends the run
    when nothing else can be made (see upscaler).
    """

    game: Path          # extracted game folder (DATA.DAT, DATA.HD6)
    out: Path           # package folder; images go to out/<group>/<key>.png
    work: Path          # scratch folder on the same volume as out
    upscaler_exe: Path
    models: Path
    emit: Callable[[dict], None] = lambda item: None
    fail: Callable[[dict, str], None] = lambda item, message: None
    on_advance: Callable[[list, float], None] = lambda items, fraction: None
    on_abort: Callable[[str], None] = lambda message: None
    cancel: threading.Event = field(default_factory=threading.Event)

    def upscaler(self, model: str, profile: hu.Profile = hu.MAIN_PROFILE, *,
                 scale: int = hu.FACTOR, models: Path | None = None) -> hu.Upscaler:
        """The upscaler of hu.run. A run that cannot start, or that the GPU refuses even with the
        RESERVE_PROFILE tile, calls abort: the package cannot be made here, so the run stops.
        The error is raised again, so the batch still fails its items.
        scale is the -s factor (FACTOR by default); models is the models folder (self.models by default).
        """
        inner = hu.realesrgan_upscaler(
            self.upscaler_exe, model, self.models if models is None else models,
            profile=profile, cancel=self.cancel, scale=scale,
        )

        def upscale(src: str, dst: str) -> None:
            try:
                inner(src, dst)
            except hu.UpscaleFailed as error:
                if profile == hu.RESERVE_PROFILE:
                    self.abort(_gpu_refused(error))
                raise
            except OSError as error:
                self.abort(f"The upscaler could not be started: {error}. "
                           "Check the upscaler folder and try again.")
                raise

        return upscale

    def advance(self, items: list[dict], fraction: float) -> None:
        """Says that these items are this far made (0..1) and not yet finished."""
        self.on_advance(list(items), fraction)

    def progress(self, items: list[dict], start: float = 0.0, end: float = 0.9,
                 stage: str = "upscale") -> hu.Progress:
        """A hu.Progress that moves the items from start to end as the stage (upscale by default) counts."""
        held = list(items)

        def report(name: str, done: int, total: int) -> None:
            if name == stage and total > 0:
                self.advance(held, start + (end - start) * min(done, total) / total)

        return report

    def abort(self, message: str) -> None:
        """Ends the run: the message says why the package cannot go on."""
        self.on_abort(message)

    def path(self, item: dict) -> Path:
        return self.out / item["grupo"] / (item["chave"] + ".png")

    def done(self, item: dict) -> bool:
        """True when the item's PNG is finished: it ends with the IEND chunk. The items of
        needs_mark() also need the recipe mark, so a PNG made without it is not done."""
        try:
            with open(self.path(item), "rb") as file:
                file.seek(-len(_PNG_END), os.SEEK_END)
                if file.read() != _PNG_END:
                    return False
                if not needs_mark(item):
                    return True
                return _has_mark(file)
        except OSError:
            return False

    def save(self, item: dict, image) -> None:
        """Writes a PIL image atomically, with the recipe mark. The target is replaced even when it
        is open elsewhere: the replace is retried for a few seconds (see SAVE_TRIES)."""
        target = self.path(item)
        target.parent.mkdir(parents=True, exist_ok=True)
        partial = target.with_name(target.name + ".partial")
        mark = PngInfo()
        mark.add_text(MARCA_CHAVE, str(RECEITA_MARCA))
        image.save(partial, format="PNG", pnginfo=mark)
        _replace_with_retries(partial, target)


def needs_mark(item: dict) -> bool:
    """True for the items whose finished PNG must carry the recipe mark (see Env.done)."""
    return item["grupo"] in MARCA_GRUPOS or item["chave"] in MARCA_CHAVES


def _has_mark(file) -> bool:
    """True when the PNG in file has a tEXt chunk with the recipe mark before its IEND chunk.
    Chunks other than tEXt are skipped by their length, so the image data is not read.
    """
    file.seek(0)
    if file.read(len(_PNG_SIGNATURE)) != _PNG_SIGNATURE:
        return False
    while True:
        header = file.read(8)
        if len(header) != 8:
            return False
        length = int.from_bytes(header[:4], "big")
        kind = header[4:]
        if kind == b"IEND":
            return False
        if kind == b"tEXt":
            if file.read(length) == _MARCA:
                return True
            file.seek(4, os.SEEK_CUR)  # the CRC of the text chunk
        else:
            file.seek(length + 4, os.SEEK_CUR)  # the data and the CRC


def _replace_with_retries(source: Path, target: Path) -> None:
    """os.replace, retried while the target is held open (PermissionError on Windows)."""
    for attempt in range(SAVE_TRIES):
        try:
            os.replace(source, target)
            return
        except PermissionError:
            if attempt + 1 == SAVE_TRIES:
                raise
            time.sleep(SAVE_WAIT_SECONDS)


def _gpu_refused(error: Exception) -> str:
    """The message of a run the GPU refuses even with the small tile (Env.upscaler)."""
    detail = " ".join(str(error).split())[:200].rstrip(". ")
    return ("The GPU could not run the upscaler, even with the small tile: "
            f"{detail}. Close other programs that use the graphics card and try again.")
