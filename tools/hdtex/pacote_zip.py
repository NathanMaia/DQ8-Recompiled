"""Moves finished HD art between computers as one .zip file: the pack.

    python -I -X utf8 pacote_zip.py exportar --pacote DIR --zip ARQ
    python -I -X utf8 pacote_zip.py examinar --pacote DIR --zip ARQ
    python -I -X utf8 pacote_zip.py importar --pacote DIR --zip ARQ --modo completar|substituir

DIR is a package folder of gerar_pacote.py: <grupo>/<chave>.png, with _trabalho for the work files.
Only the images listed under "imagens" in pacote.json, next to this file, are read from a zip or
written to DIR. The name of each image comes from that list, never from the zip. A zip is refused as a
whole when any check fails, and a refused zip changes nothing in DIR.

Output: key=value lines, flushed as they are made. progress=n/total while the work runs. stage=publish when
the images are written into DIR; from then on a cancel request is not heeded. Then the counts (images,
recipe, recipe_state, new, same, different, skipped, missing) and result=ok; or one error=<sentence> line as
the last line. Exit codes: 0 ok; 1 zip refused; 2 disk, permission or other failure; 3 DIR is in use by
another run; 4 cancelled (a cancelar-pacote file in DIR/_trabalho).

An import that was killed while it was writing into DIR is undone by the next run, of any command: the files
it replaced are put back, and recovered=n says how many. Whatever stood in their place is moved to
DIR/_trabalho/recuperados, and the images it only added stay.

Standard library only, so no Pillow is needed.
"""

from __future__ import annotations

import argparse
import contextlib
import errno
import hashlib
import json
import os
import shutil
import struct
import sys
import time
import zipfile
import zlib
from collections.abc import Callable
from dataclasses import dataclass, field
from pathlib import Path

if os.name == "nt":
    import msvcrt
else:
    import fcntl

HERE = Path(__file__).resolve().parent
MANIFEST = HERE / "pacote.json"
REGIONS = HERE / "regioes.txt"

PACK_MANIFEST = "dq8-hd-pack.json"
PACK_FORMAT = "dq8-hd-pack"
PACK_FORMAT_VERSION = 1
PACK_GAME = "dragon-quest-8"
PACK_NOTICE = ("The images are Square Enix's art, enlarged. "
               "DQ8Recomp does not host or provide packs.")

# The recipe numbers of receitas_comum.py. tools/tests/test_hdart_recipe.py checks that they match.
# RECEITA_MARCA is the mark the PNGs carry; RECEITA_PACOTE is the recipe of the package (the game's kRecipe).
# What each one means is written in receitas_comum.py.
RECEITA_MARCA = 2
RECEITA_PACOTE = 3
MARCA_CHAVE = "hdtex-receita"
MARCA_GRUPOS = frozenset({"icones", "retratos"})
MARCA_CHAVES = frozenset({"cb8874eb4e6866c8"})

# Limits. A zip past one of them is refused, and an export never writes one that is.
MAX_ENTRIES = 4096
MAX_ZIP_BYTES = 1024 ** 3
MAX_CONTENT_BYTES = 2 * 1024 ** 3
MAX_PNG_BYTES = 64 * 1024 ** 2
MAX_MANIFEST_BYTES = 1024 ** 2
# An image of an item with size (w, h) is (w + 2) * S by (h + 2) * S pixels, with S from this list.
SCALES = (2, 4, 8)

WORK_FOLDER = "_trabalho"
LOCK_FILE = "trava.lock"
STATUS_FILE = "status.txt"
# Not "cancelar": trabalho.py, the generator, takes that name in the same folder.
CANCEL_FILE = "cancelar-pacote"
# Held by an import while its staging folder is in use; a staging folder without a live lock is a leftover.
RUN_LOCK_FILE = "em-uso.lock"
# Inside a staging folder: the files an import replaces, kept until the import is complete.
BACKUP_FOLDER = "antes"
# A complete import renames antes/ to this name, so that it is never restored. When the rename fails, the marker
# file DONE_MARK is written instead. Either one says that the import is complete.
DONE_FOLDER = "feito"
DONE_MARK = "completo"
# Inside a staging folder: the status.txt of the pack as it was before an import, kept for a rollback only.
STATUS_COPY = "status-antes.txt"
# In _trabalho: what a recovery moves out of the way of an original. Nothing in it is deleted.
RECOVERED_FOLDER = "recuperados"
STATUS_VERSION = "1"
REPLACE_TRIES = 60
REPLACE_WAIT_SECONDS = 0.05
PIECE = 1024 * 1024
# A fixed stamp keeps two exports of the same pack byte-identical.
ZIP_DATE = (1980, 1, 1, 0, 0, 0)

EXIT_OK = 0
EXIT_REFUSED = 1
EXIT_FAILED = 2
EXIT_BUSY = 3
EXIT_CANCELLED = 4

COUNT_KEYS = ("images", "recipe", "recipe_state", "new", "same", "different", "skipped", "missing")
_PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
_PNG_END = b"IEND\xaeB`\x82"
_MARK_KEYWORD = MARCA_CHAVE.encode("latin-1")
# What zipfile raises for a damaged entry, or for one that uses a feature it does not read.
_DAMAGED = (zipfile.BadZipFile, zlib.error, EOFError, ValueError, NotImplementedError)


class Refused(Exception):
    """The zip is not accepted. Raised before anything in the pack folder is written."""


class Failed(Exception):
    """A disk, permission or setup problem stopped the run (exit 2)."""


class Busy(Exception):
    """Another run holds the pack folder (exit 3)."""


class Cancelled(Exception):
    """The cancel request in DIR/_trabalho was seen (exit 4)."""


class Stranded(Failed):
    """The rollback failed: the staging folder holds the originals and is kept."""


def emit(key: str, value: object) -> None:
    print(f"{key}={value}", flush=True)


def one_line(text: object) -> str:
    """A message as one short line, so that it fits in one key=value line."""
    return " ".join(str(text).split())[:400]


@dataclass(frozen=True)
class Item:
    """One image of pacote.json."""

    grupo: str
    chave: str
    tamanho: tuple[int, int]

    @property
    def name(self) -> str:
        return f"{self.grupo}/{self.chave}.png"

    @property
    def needs_mark(self) -> bool:
        return self.grupo in MARCA_GRUPOS or self.chave in MARCA_CHAVES

    def path(self, pack: Path) -> Path:
        return pack / self.grupo / f"{self.chave}.png"


def load_items(manifest: Path) -> list[Item]:
    """The images of pacote.json, in its order. Each name must appear once."""
    try:
        data = json.loads(manifest.read_text(encoding="utf-8"))
        items = []
        for entry in data["imagens"]:
            width, height = entry["tamanho"]
            items.append(Item(str(entry["grupo"]), str(entry["chave"]), (int(width), int(height))))
    except (OSError, ValueError, KeyError, TypeError) as error:
        raise Failed(f"pacote.json could not be read: {error}") from error
    names = [item.name for item in items]
    if len(set(names)) != len(names):
        raise Failed("pacote.json lists an image more than once.")
    return items


class Cancel:
    """The cancel request of a run: the file DIR/_trabalho/cancelar-pacote, looked for between images."""

    def __init__(self, pack: Path) -> None:
        self.path = pack / WORK_FOLDER / CANCEL_FILE

    def check(self) -> None:
        if self.path.exists():
            raise Cancelled("The run was cancelled before it finished.")

    def clear(self) -> None:
        with contextlib.suppress(OSError):
            self.path.unlink(missing_ok=True)


class FolderLock:
    """An exclusive lock on DIR/_trabalho/trava.lock, the same one trabalho.py takes for a run.

    msvcrt.locking on Windows, flock elsewhere. Either one is released when the process ends.
    """

    def __init__(self, path: Path) -> None:
        self.path = path
        self._handle = None

    def acquire(self) -> bool:
        self.path.parent.mkdir(parents=True, exist_ok=True)
        handle = open(self.path, "a+b")
        try:
            handle.seek(0)
            if os.name == "nt":
                msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)
            else:
                fcntl.flock(handle.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            handle.close()
            return False
        self._handle = handle
        return True

    def release(self) -> None:
        handle, self._handle = self._handle, None
        if handle is None:
            return
        try:
            handle.seek(0)
            if os.name == "nt":
                msvcrt.locking(handle.fileno(), msvcrt.LK_UNLCK, 1)
            else:
                fcntl.flock(handle.fileno(), fcntl.LOCK_UN)
        except OSError:
            pass
        finally:
            handle.close()


def take_lock(path: Path) -> FolderLock:
    lock = FolderLock(path)
    if not lock.acquire():
        raise Busy("The HD art folder is busy: another run is working in it. "
                   "Wait for it to finish and try again.")
    return lock


def is_whole(value: object) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def pack_recipe(marks: list[int], complete: bool, fallback: int) -> int:
    """The recipe of a zip or a folder. marks are the recipe marks of its marked images (1 for a marked image
    with no valid mark), and fallback is used when there are none. The oldest mark counts: a mark other than
    RECEITA_MARCA is the recipe as it is. With RECEITA_MARCA, the pack is RECEITA_PACOTE when every image of
    pacote.json is there, and RECEITA_MARCA while some are missing.
    """
    lowest = min(marks, default=fallback)
    if lowest != RECEITA_MARCA:
        return lowest
    return RECEITA_PACOTE if complete else RECEITA_MARCA


def recipe_state(recipe: int) -> str:
    if recipe < RECEITA_PACOTE:
        return "older"
    if recipe > RECEITA_PACOTE:
        return "newer"
    return "current"


def sha256_of(path: Path) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as file:
        for piece in iter(lambda: file.read(PIECE), b""):
            digest.update(piece)
    return digest.hexdigest()


def publish(source: Path, target: Path) -> None:
    """os.replace, retried while the target is held open (the game may have it open on Windows)."""
    target.parent.mkdir(parents=True, exist_ok=True)
    for attempt in range(REPLACE_TRIES):
        try:
            os.replace(source, target)
            return
        except PermissionError as error:
            if attempt + 1 == REPLACE_TRIES:
                raise Failed(f"Could not replace {target.name}: it is in use. "
                             "Close the program that has it open and try again.") from error
            time.sleep(REPLACE_WAIT_SECONDS)


def check_name(name: str) -> None:
    parts = name.rstrip("/").split("/")
    if (not name or "\\" in name or ":" in name or "\0" in name or name.startswith("/")
            or any(part in ("", ".", "..") for part in parts)):
        raise Refused(f"The zip has an unsafe entry name: {one_line(name)!r}.")


def entry_name(info: zipfile.ZipInfo) -> str:
    # On Windows zipfile turns a backslash into a slash when it reads a name; orig_filename keeps the
    # name as written, so the backslash check still sees it.
    return getattr(info, "orig_filename", info.filename)


def check_entry(info: zipfile.ZipInfo) -> None:
    name = entry_name(info)
    check_name(name)
    # zipfile takes the name from a Unicode path field (0x7075) when there is one; that name is used too.
    check_name(info.filename)
    if info.flag_bits & 0x1:
        raise Refused(f"The zip entry {one_line(name)!r} is encrypted.")
    if info.compress_type not in (zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED):
        raise Refused(f"The zip entry {one_line(name)!r} uses a compression the pack format does not allow.")
    if (info.external_attr >> 16) & 0o170000 == 0o120000:
        raise Refused(f"The zip entry {one_line(name)!r} is a link.")


class Budget:
    """Counts every byte read from the zip, so an entry that lies about its size is still caught."""

    def __init__(self) -> None:
        self.total = 0

    def add(self, count: int) -> None:
        self.total += count
        if self.total > MAX_CONTENT_BYTES:
            raise Refused("The zip holds more than 2 GB of data.")


def read_entry(archive: zipfile.ZipFile, info: zipfile.ZipInfo, budget: Budget,
               limit: int | None) -> bytes | None:
    """Reads one entry in pieces. With a limit, returns its bytes and refuses above it; without one, discards them."""
    kept = bytearray() if limit is not None else None
    try:
        with archive.open(info) as source:
            for piece in iter(lambda: source.read(PIECE), b""):
                budget.add(len(piece))
                if kept is not None:
                    if len(kept) + len(piece) > limit:
                        raise Refused(f"The zip entry {one_line(info.filename)!r} is too large.")
                    kept += piece
    except _DAMAGED as error:
        raise Refused(f"The zip is damaged at the entry {one_line(info.filename)!r}.") from error
    except OSError as error:
        # EINVAL: the zip points outside itself, so it is damaged. Any other OSError is the disk, and stays a failure.
        if error.errno == errno.EINVAL:
            raise Refused(f"The zip is damaged at the entry {one_line(info.filename)!r}.") from error
        raise
    return None if kept is None else bytes(kept)


def read_manifest(data: bytes) -> dict:
    try:
        manifest = json.loads(data.decode("utf-8"))
    except ValueError as error:  # JSONDecodeError and UnicodeDecodeError both
        raise Refused("The pack manifest is not valid JSON.") from error
    if not isinstance(manifest, dict) or manifest.get("format") != PACK_FORMAT:
        raise Refused("The zip is not a DQ8Recomp HD pack.")
    version = manifest.get("format_version")
    if not is_whole(version) or version < 1:
        raise Refused("The pack manifest has no valid format_version.")
    if version > PACK_FORMAT_VERSION:
        raise Refused("The pack was made in a newer format. Update DQ8Recomp to import it.")
    if not is_whole(manifest.get("recipe")) or manifest["recipe"] < 1:
        raise Refused("The pack manifest has no valid recipe.")
    if not is_whole(manifest.get("images")) or manifest["images"] < 0:
        raise Refused("The pack manifest has no valid image count.")
    return manifest


def check_png(data: bytes, item: Item) -> int | None:
    """Checks one pack image and raises Refused when it is not the image the item calls for.

    Returns the recipe mark for the items that carry one (1 when the PNG has none), else None.
    """
    name = item.name
    if data[:8] != _PNG_SIGNATURE:
        raise Refused(f"{name} is not a PNG file.")
    pos = 8
    kinds: list[bytes] = []
    header = None
    idat: list[bytes] = []
    mark_text = None
    ended = False
    while not ended:
        if pos + 12 > len(data):
            raise Refused(f"{name} is cut short.")
        length = int.from_bytes(data[pos:pos + 4], "big")
        kind = data[pos + 4:pos + 8]
        body_end = pos + 8 + length
        if body_end + 4 > len(data):
            raise Refused(f"{name} is cut short.")
        body = data[pos + 8:body_end]
        crc = int.from_bytes(data[body_end:body_end + 4], "big")
        if zlib.crc32(body, zlib.crc32(kind)) & 0xFFFFFFFF != crc:
            raise Refused(f"{name} has a chunk that fails its CRC check.")
        pos = body_end + 4
        if not kinds and kind != b"IHDR":
            raise Refused(f"{name} does not start with an IHDR chunk.")
        if kind == b"IHDR":
            if kinds:
                raise Refused(f"{name} has a second IHDR chunk.")
            header = body
        elif kind == b"IDAT":
            if idat and kinds[-1] != b"IDAT":
                raise Refused(f"{name} has its image data in pieces that are not together.")
            idat.append(body)
        elif kind == b"IEND":
            if length:
                raise Refused(f"{name} has a non-empty IEND chunk.")
            ended = True
        elif not kind[0] & 0x20:
            # An uppercase first letter marks a critical chunk; only IHDR, IDAT and IEND may be in a pack image.
            raise Refused(f"{name} has a chunk the pack format does not allow ({kind.decode('latin-1')}).")
        elif kind == b"tEXt" and mark_text is None:
            keyword, _, text = body.partition(b"\0")
            if keyword == _MARK_KEYWORD:
                mark_text = text
        kinds.append(kind)
    if pos != len(data):
        raise Refused(f"{name} has data after its end (IEND).")
    if header is None or len(header) != 13 or not idat:
        raise Refused(f"{name} has no complete image header or image data.")
    width, height = struct.unpack(">II", header[:8])
    if tuple(header[8:13]) != (8, 6, 0, 0, 0):
        raise Refused(f"{name} is not an 8-bit RGBA image without interlacing.")
    if not any(width == (item.tamanho[0] + 2) * scale and height == (item.tamanho[1] + 2) * scale
               for scale in SCALES):
        raise Refused(f"{name} is {width} by {height} pixels, which does not fit its size in pacote.json.")
    row = 1 + width * 4
    expected = height * row
    decoder = zlib.decompressobj()
    try:
        raw = decoder.decompress(b"".join(idat), expected + 1)
    except zlib.error as error:
        raise Refused(f"{name} has damaged image data.") from error
    if len(raw) > expected:
        raise Refused(f"{name} has more image data than its size needs.")
    if not decoder.eof:
        raise Refused(f"{name} has incomplete image data.")
    if decoder.unused_data:
        raise Refused(f"{name} has extra bytes after its image data.")
    if len(raw) != expected:
        raise Refused(f"{name} has the wrong amount of image data.")
    if max(raw[::row]) > 4:
        raise Refused(f"{name} has an unknown row filter.")
    if not item.needs_mark:
        return None
    if mark_text is None:
        return 1
    text = mark_text.decode("latin-1")
    if not (text.isascii() and text.isdigit()) or int(text) < 1:
        raise Refused(f"{name} has a recipe mark that is not a number.")
    return int(text)


@dataclass
class Found:
    digest: str
    mark: int | None


@dataclass
class ZipCheck:
    found: dict[str, Found]
    skipped: int
    recipe: int


def check_zip(zip_path: Path, items: list[Item], pack: Path) -> ZipCheck:
    """Reads the whole zip and refuses it at the first failed check. Writes nothing."""
    try:
        size = zip_path.stat().st_size
    except OSError as error:
        raise Failed(f"The zip file could not be read: {error}") from error
    if size > MAX_ZIP_BYTES:
        raise Refused("The zip is larger than 1 GB.")
    try:
        archive = zipfile.ZipFile(zip_path)
    except (zipfile.BadZipFile, ValueError, EOFError, NotImplementedError) as error:
        raise Refused("The file is not a valid zip archive.") from error
    except OSError as error:
        if error.errno == errno.EINVAL:
            raise Refused("The file is not a valid zip archive.") from error
        raise Failed(f"The zip file could not be read: {error}") from error
    cancel = Cancel(pack)
    by_name = {item.name: item for item in items}
    with archive as zf:
        infos = zf.infolist()
        if len(infos) > MAX_ENTRIES:
            raise Refused(f"The zip has more than {MAX_ENTRIES} entries.")
        written: set[str] = set()  # the names as written in the zip
        names: set[str] = set()    # the names the script uses, which zipfile may have replaced
        for info in infos:
            check_entry(info)
            written_key = entry_name(info).casefold()
            name_key = info.filename.casefold()
            if written_key in written or name_key in names:
                raise Refused(f"The zip has two entries with the same name, or names that differ only in "
                              f"letter case: {one_line(info.filename)!r}.")
            written.add(written_key)
            names.add(name_key)
        manifests = [info for info in infos if info.filename == PACK_MANIFEST]
        if not manifests:
            raise Refused("The zip has no pack manifest (dq8-hd-pack.json).")
        budget = Budget()
        manifest = read_manifest(read_entry(zf, manifests[0], budget, MAX_MANIFEST_BYTES))
        wanted = [info for info in infos if info.filename in by_name]
        found: dict[str, Found] = {}
        skipped = 0
        for info in infos:
            if info.filename == PACK_MANIFEST:
                continue
            cancel.check()
            item = by_name.get(info.filename)
            if item is None:
                read_entry(zf, info, budget, None)
                skipped += 1
                continue
            data = read_entry(zf, info, budget, MAX_PNG_BYTES)
            found[item.name] = Found(hashlib.sha256(data).hexdigest(), check_png(data, item))
            emit("progress", f"{len(found)}/{len(wanted)}")
    if manifest["images"] != len(found):
        raise Refused(f"The manifest counts {manifest['images']} images, but the zip holds {len(found)}.")
    marks = [entry.mark for entry in found.values() if entry.mark is not None]
    complete = all(item.name in found for item in items)
    recipe = pack_recipe(marks, complete, manifest["recipe"])
    return ZipCheck(found=found, skipped=skipped, recipe=recipe)


@dataclass
class Plan:
    new: list[Item] = field(default_factory=list)
    different: list[Item] = field(default_factory=list)
    write: list[Item] = field(default_factory=list)
    same: int = 0
    missing: int = 0


def plan_import(check: ZipCheck, items: list[Item], pack: Path, replace: bool) -> Plan:
    """Compares the zip with the pack folder; only reads. write lists the images a run copies."""
    plan = Plan()
    for item in items:
        target = item.path(pack)
        present = target.is_file()
        found = check.found.get(item.name)
        if found is None:
            if not present:
                plan.missing += 1
        elif not present:
            plan.new.append(item)
        elif sha256_of(target) == found.digest:
            plan.same += 1
        else:
            plan.different.append(item)
    plan.write = plan.new + (plan.different if replace else [])
    return plan


def counts_of(check: ZipCheck, plan: Plan) -> dict:
    return {
        "images": len(check.found),
        "recipe": check.recipe,
        "recipe_state": recipe_state(check.recipe),
        "new": len(plan.new),
        "same": plan.same,
        "different": len(plan.different),
        "skipped": check.skipped,
        "missing": plan.missing,
    }


def examine_pack(pack: Path, zip_path: Path, items: list[Item]) -> dict:
    """What importing this zip would do. Writes nothing, unless an interrupted import has to be undone first."""
    recover_first(pack, items)
    cancel = Cancel(pack)
    try:
        check = check_zip(zip_path, items, pack)
        plan = plan_import(check, items, pack, replace=False)
    except Cancelled:
        cancel.clear()
        raise
    return counts_of(check, plan)


def fixed_info(name: str) -> zipfile.ZipInfo:
    info = zipfile.ZipInfo(name, ZIP_DATE)
    info.compress_type = zipfile.ZIP_STORED
    info.create_system = 3
    info.external_attr = 0o644 << 16
    return info


def read_source(path: Path) -> bytes | None:
    """The bytes of a finished image, or None when it is missing or too large to go in a pack."""
    try:
        if path.stat().st_size > MAX_PNG_BYTES:
            return None
        return path.read_bytes()
    except FileNotFoundError:
        return None
    except OSError as error:
        raise Failed(f"Could not read {path.name}: {error}") from error


def source_recipe(pack: Path) -> int:
    """The recipe of the pack's last run (its status.txt), or 1 when there is none."""
    try:
        text = (pack / WORK_FOLDER / STATUS_FILE).read_text(encoding="utf-8")
    except (OSError, ValueError):
        return 1
    for line in text.splitlines():
        key, _, value = line.partition("=")
        if key == "recipe" and value.isascii() and value.isdigit() and int(value) >= 1:
            return int(value)
    return 1


def export_pack(pack: Path, zip_path: Path, items: list[Item]) -> dict:
    """Writes the finished images of the pack folder into a zip. An image that is missing or invalid is left out."""
    recover_first(pack, items)
    cancel = Cancel(pack)
    partial = zip_path.with_name(zip_path.name + ".partial")
    images = 0
    content = 0
    marks: list[int] = []
    recipe = 1
    try:
        zip_path.parent.mkdir(parents=True, exist_ok=True)
        with zipfile.ZipFile(partial, "w", compression=zipfile.ZIP_STORED) as out:
            for number, item in enumerate(items, 1):
                cancel.check()
                emit("progress", f"{number}/{len(items)}")
                data = read_source(item.path(pack))
                if data is None:
                    continue
                try:
                    mark = check_png(data, item)
                except Refused:
                    continue
                content += len(data)
                if content > MAX_CONTENT_BYTES:
                    raise Failed("The pack is too large for one zip file (limit 2 GB).")
                out.writestr(fixed_info(item.name), data)
                images += 1
                if mark is not None:
                    marks.append(mark)
            if images == 0:
                raise Failed("There are no finished images in this folder to export.")
            recipe = pack_recipe(marks, images == len(items), source_recipe(pack))
            manifest = {
                "format": PACK_FORMAT,
                "format_version": PACK_FORMAT_VERSION,
                "game": PACK_GAME,
                "recipe": recipe,
                "images": images,
                "notice": PACK_NOTICE,
            }
            text = json.dumps(manifest, ensure_ascii=False, indent=2) + "\n"
            out.writestr(fixed_info(PACK_MANIFEST), text.encode("utf-8"))
        if partial.stat().st_size > MAX_ZIP_BYTES:
            raise Failed("The pack is larger than 1 GB, so it cannot be one zip file.")
        publish(partial, zip_path)
    except Cancelled:
        cancel.clear()
        raise
    finally:
        with contextlib.suppress(OSError):
            partial.unlink(missing_ok=True)
    return {
        "images": images,
        "recipe": recipe,
        "recipe_state": recipe_state(recipe),
        "new": 0,
        "same": 0,
        "different": 0,
        "skipped": 0,
        "missing": len(items) - images,
    }


def extract_to(zip_path: Path, check: ZipCheck, items: list[Item], staging: Path, cancel: Cancel) -> None:
    """Copies the images to import into the staging folder. Each copy must match the first reading."""
    with zipfile.ZipFile(zip_path) as archive:
        for number, item in enumerate(items, 1):
            cancel.check()
            emit("progress", f"{number}/{len(items)}")
            target = staging / item.grupo / f"{item.chave}.png"
            target.parent.mkdir(parents=True, exist_ok=True)
            digest = hashlib.sha256()
            try:
                with archive.open(archive.getinfo(item.name)) as source, open(target, "wb") as out:
                    for piece in iter(lambda: source.read(PIECE), b""):
                        digest.update(piece)
                        out.write(piece)
            except _DAMAGED as error:
                raise Refused(f"The zip is damaged at {item.name}.") from error
            if digest.hexdigest() != check.found[item.name].digest:
                raise Refused("The zip changed while it was being read. Try again.")


def folder_mark(path: Path) -> int:
    """The recipe mark of a marked image in the pack folder, read as Env.done of receitas_comum.py reads it:
    1 when the PNG is unfinished, unreadable or has no valid mark. The image data is not read."""
    try:
        with open(path, "rb") as file:
            file.seek(-len(_PNG_END), os.SEEK_END)
            if file.read() != _PNG_END:
                return 1
            file.seek(0)
            if file.read(len(_PNG_SIGNATURE)) != _PNG_SIGNATURE:
                return 1
            while True:
                header = file.read(8)
                if len(header) != 8 or header[4:] == b"IEND":
                    return 1
                length = int.from_bytes(header[:4], "big")
                if header[4:] != b"tEXt":
                    file.seek(length + 4, os.SEEK_CUR)  # the data and the CRC
                    continue
                keyword, _, text = file.read(length).partition(b"\0")
                if keyword == _MARK_KEYWORD:
                    return int(text) if text.isdigit() and int(text) >= 1 else 1
                file.seek(4, os.SEEK_CUR)  # the CRC of the text chunk
    except (OSError, ValueError):
        return 1


def folder_recipe(pack: Path, items: list[Item], fallback: int) -> int:
    """The recipe the folder holds (see pack_recipe). Only the marked images it holds give marks. The other images
    are the same under every recipe, so they count only toward the folder being complete."""
    marks = [folder_mark(item.path(pack)) for item in items if item.needs_mark and item.path(pack).is_file()]
    complete = all(item.path(pack).is_file() for item in items)
    return pack_recipe(marks, complete, fallback)


def write_status(pack: Path, *, recipe: int, done: int, total: int, failed: int, started: float) -> None:
    """status.txt for a finished import. The client reads recipe to tell an older pack, so it is that of the
    folder (folder_recipe), not of the zip."""
    fields = (
        ("version", STATUS_VERSION),
        ("recipe", recipe),
        ("id", time.time_ns() // 1_000_000),
        ("pid", os.getpid()),
        ("state", "done"),
        ("stage", ""),
        ("stage_index", 0),
        ("stage_count", 0),
        ("done", done),
        ("total", total),
        ("units_done", done),
        ("units_total", total),
        ("elapsed_ms", int((time.monotonic() - started) * 1000)),
        ("beat", 0),
        ("failed", failed),
    )
    text = "".join(f"{key}={value}\n" for key, value in fields)
    work = pack / WORK_FOLDER
    temporary = work / f"{STATUS_FILE}.{os.getpid()}.tmp"
    try:
        temporary.write_bytes(text.encode("utf-8"))
        publish(temporary, work / STATUS_FILE)
    finally:
        with contextlib.suppress(OSError):
            temporary.unlink(missing_ok=True)


def publish_all(pack: Path, staging: Path, moves: list[tuple[Path, Path]], after: Callable[[], None]) -> None:
    """Puts each staged file in place, runs after, then marks the import complete. If anything fails before the
    import is marked complete, every file is put back as it was, status.txt included.

    The file a move replaces is kept under staging/antes until the import is complete. A file that cannot be
    put back stays there, and Stranded says where.
    """
    backups = staging / BACKUP_FOLDER
    status = pack / WORK_FOLDER / STATUS_FILE
    done: list[tuple[Path, Path | None]] = []
    # after() rewrites status.txt, so its old bytes are copied first. A rollback puts the copy back.
    if status.is_file():
        shutil.copyfile(status, staging / STATUS_COPY)
        done.append((status, staging / STATUS_COPY))
    else:
        done.append((status, None))
    try:
        for source, target in moves:
            backup = None
            if target.is_file():
                backup = backups / target.relative_to(pack)
                publish(target, backup)
            done.append((target, backup))
            publish(source, target)
        after()
        mark_complete(staging)
    except BaseException as error:
        lost = 0
        for target, backup in reversed(done):
            try:
                if backup is not None:
                    publish(backup, target)
                elif target.is_file():
                    target.unlink()
            except (OSError, Failed):
                lost += 1
        if lost:
            raise Stranded(f"The import failed, and {lost} files could not be put back. "
                           f"The originals are in {backups}.") from error
        raise


def mark_complete(staging: Path) -> None:
    """Records that the import is complete, so that no run puts its originals back. antes/ is renamed to feito/.
    When the rename fails, the marker file completo is written instead, by one rename, so it is never half written.
    If neither can be done, this raises, and publish_all rolls the import back.
    """
    if not (staging / BACKUP_FOLDER).is_dir():
        return
    try:
        publish(staging / BACKUP_FOLDER, staging / DONE_FOLDER)
        return
    except (OSError, Failed):
        pass
    temporary = staging / f"{DONE_MARK}.tmp"
    temporary.write_bytes(b"")
    publish(temporary, staging / DONE_MARK)


def run_holds(folder: Path) -> bool:
    """True while a run holds the lock of its staging folder. A folder without the lock file is a leftover."""
    lock = folder / RUN_LOCK_FILE
    if not lock.is_file():
        return False
    probe = FolderLock(lock)
    if probe.acquire():
        probe.release()
        return False
    return True


def finished(folder: Path) -> bool:
    """True once the import that made this staging folder is complete. Its originals are never put back."""
    return (folder / DONE_MARK).is_file() or (folder / DONE_FOLDER).is_dir()


def interrupted(work: Path) -> list[Path]:
    """The staging folders that still hold originals of an import that did not finish, newest first.
    Only reads."""
    folders = [folder for folder in work.glob("importar-*")
               if (folder / BACKUP_FOLDER).is_dir() and not finished(folder) and not run_holds(folder)]
    return sorted(folders, key=lambda folder: folder.name.rsplit("-", 1)[-1], reverse=True)


def files_under(folder: Path) -> list[Path]:
    """Every file under folder. A folder that cannot be listed raises, so it is never taken as empty."""
    def fail(error: OSError) -> None:
        raise error

    return sorted(Path(root) / name for root, _, names in os.walk(folder, onerror=fail) for name in names)


def free_name(path: Path) -> Path:
    """path, or path with a number before its suffix when the name is taken."""
    candidate, number = path, 0
    while candidate.exists():
        number += 1
        candidate = path.with_name(f"{path.stem}.{number}{path.suffix}")
    return candidate


def restore_originals(pack: Path, folder: Path) -> tuple[int, int]:
    """Puts back every file under folder/antes and returns (put back, not put back). Each step is one rename,
    so a recovery that is itself interrupted goes on where it stopped."""
    backups = folder / BACKUP_FOLDER
    aside = pack / WORK_FOLDER / RECOVERED_FOLDER / folder.name
    restored = lost = 0
    for backup in files_under(backups):
        relative = backup.relative_to(backups)
        target = pack / relative
        try:
            if target.is_file():
                # The copy the import published, or a file made since: moved, never overwritten.
                publish(target, free_name(aside / relative))
            publish(backup, target)
            restored += 1
        except (OSError, Failed):
            lost += 1
    return restored, lost


def refresh_recipe(pack: Path, items: list[Item]) -> None:
    """After a recovery, makes status.txt name the oldest recipe the folder holds again."""
    path = pack / WORK_FOLDER / STATUS_FILE
    temporary = path.with_name(f"{STATUS_FILE}.{os.getpid()}.tmp")
    try:
        lines = path.read_text(encoding="utf-8").splitlines()
        recipe = folder_recipe(pack, items, source_recipe(pack))
        text = "".join((f"recipe={recipe}" if line.startswith("recipe=") else line) + "\n" for line in lines)
        temporary.write_bytes(text.encode("utf-8"))
        publish(temporary, path)
    except (OSError, ValueError, Failed):
        pass  # no status.txt, or it cannot be rewritten: the images are back, which is what matters
    finally:
        with contextlib.suppress(OSError):
            temporary.unlink(missing_ok=True)


def discard_staging(staging: Path) -> None:
    """Removes a staging folder. antes/ goes first and the marker after it, so a folder whose antes/ cannot be
    removed keeps its marker, and no run takes it for an interrupted import.
    """
    backups = staging / BACKUP_FOLDER
    shutil.rmtree(backups, ignore_errors=True)
    if backups.exists():
        return
    with contextlib.suppress(OSError):
        (staging / DONE_MARK).unlink(missing_ok=True)
    shutil.rmtree(staging, ignore_errors=True)


def recover_interrupted(pack: Path, items: list[Item]) -> None:
    """Puts back the originals of every import that was stopped before it finished. Called under the trava.

    The images that import added stay: they replaced nothing. Raises Failed, and keeps the staging folder,
    when an original cannot be put back, so that no later run writes over a half restored folder.
    """
    folders = interrupted(pack / WORK_FOLDER)
    restored = 0
    for folder in folders:
        count, lost = restore_originals(pack, folder)
        restored += count
        if lost:
            raise Failed(f"An earlier import was interrupted and {lost} of your files could not be put back. "
                         f"Close the game, check the disk and try again. They are in {folder / BACKUP_FOLDER}.")
        discard_staging(folder)
    if restored:
        refresh_recipe(pack, items)
        emit("recovered", restored)


def recover_first(pack: Path, items: list[Item]) -> None:
    """The recovery at the start of a run. Takes the trava, and writes, only when there is something to do."""
    work = pack / WORK_FOLDER
    if not interrupted(work):
        return
    lock = take_lock(work / LOCK_FILE)
    try:
        recover_interrupted(pack, items)
    finally:
        lock.release()


def sweep_leftovers(work: Path, current: Path) -> None:
    """Removes the staging folders that earlier runs left behind. Called under the trava.

    A folder with antes/ and no completion mark keeps originals, so only recover_interrupted may remove it. A
    folder whose run still holds its lock belongs to a run that is going, so it stays too.
    """
    for folder in work.glob("importar-*"):
        if folder == current or not folder.is_dir() or run_holds(folder):
            continue
        if (folder / BACKUP_FOLDER).is_dir() and not finished(folder):
            continue
        discard_staging(folder)


def import_pack(pack: Path, zip_path: Path, items: list[Item], replace: bool) -> dict:
    """Imports a zip into the pack folder. The zip is checked in full, then read into a staging folder; the plan
    and the copies into the pack are made under the trava. A failure puts the folder back as it was."""
    if not REGIONS.is_file():
        raise Failed("regioes.txt is missing next to the script, so the pack cannot be imported.")
    started = time.monotonic()
    cancel = Cancel(pack)
    work = pack / WORK_FOLDER
    # A name of its own for each run, so a leftover folder of an earlier process can never be this run's.
    staging = work / f"importar-{os.getpid()}-{time.time_ns()}"
    run_lock: FolderLock | None = None
    keep = False
    try:
        recover_first(pack, items)
        check = check_zip(zip_path, items, pack)
        incoming = [item for item in items if item.name in check.found]
        # The client shows "starting" while the lock is held, so the lock is taken only for the short final step.
        # A first try tells a busy folder apart before the copies are made. The staging folder is created and
        # locked while the trava is held: another import sweeps under the trava, so it never sees it unlocked.
        lock = take_lock(work / LOCK_FILE)
        try:
            run_lock = take_lock(staging / RUN_LOCK_FILE)
        finally:
            lock.release()
        extract_to(zip_path, check, incoming, staging, cancel)
        lock = take_lock(work / LOCK_FILE)
        try:
            recover_interrupted(pack, items)  # an import may have been killed while this one was extracting
            sweep_leftovers(work, staging)
            plan = plan_import(check, items, pack, replace)
            regions = staging / "regioes.txt"
            shutil.copyfile(REGIONS, regions)
            # The last point where a cancel request is heeded. From stage=publish on, the pack is written whole.
            cancel.check()
            moves = [(item.path(staging), item.path(pack)) for item in plan.write]
            moves.append((regions, pack / "regioes.txt"))
            emit("stage", "publish")
            publish_all(pack, staging, moves, lambda: write_status(
                pack, recipe=folder_recipe(pack, items, check.recipe), done=len(items) - plan.missing, total=len(items),
                failed=plan.missing, started=started))
        finally:
            lock.release()
        cancel.clear()
        return counts_of(check, plan)
    except Stranded:
        keep = True
        raise
    except Cancelled:
        cancel.clear()
        raise
    finally:
        if run_lock is not None:
            run_lock.release()
        if not keep:
            discard_staging(staging)


class _Parser(argparse.ArgumentParser):
    def error(self, message: str) -> None:  # type: ignore[override]
        emit("error", one_line(f"The command line is not valid: {message}"))
        sys.exit(EXIT_FAILED)


def build_parser() -> argparse.ArgumentParser:
    parser = _Parser(description="Export, examine or import a DQ8Recomp HD art pack (.zip).")
    commands = parser.add_subparsers(dest="comando", required=True)
    texts = (
        ("exportar", "Write the finished images of a package folder into a .zip."),
        ("examinar", "Read a .zip and say what importing it would do. Writes nothing, unless "
                     "an interrupted import has to be undone first."),
        ("importar", "Copy the images of a .zip into a package folder."),
    )
    for name, text in texts:
        sub = commands.add_parser(name, help=text, description=text)
        sub.add_argument("--pacote", required=True, help="package folder (gerar_pacote.py output)")
        sub.add_argument("--zip", required=True, help="the pack .zip file")
        if name == "importar":
            sub.add_argument("--modo", required=True, choices=("completar", "substituir"),
                             help="completar: add only missing images; substituir: also replace different ones")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    pack = Path(args.pacote)
    zip_path = Path(args.zip)
    try:
        items = load_items(MANIFEST)
        if args.comando == "exportar":
            counts = export_pack(pack, zip_path, items)
        elif args.comando == "examinar":
            counts = examine_pack(pack, zip_path, items)
        else:
            counts = import_pack(pack, zip_path, items, replace=args.modo == "substituir")
    except Refused as error:
        emit("error", one_line(error))
        return EXIT_REFUSED
    except Busy as error:
        emit("error", one_line(error))
        return EXIT_BUSY
    except Cancelled as error:
        emit("error", one_line(error))
        return EXIT_CANCELLED
    except Failed as error:
        emit("error", one_line(error))
        return EXIT_FAILED
    except OSError as error:
        emit("error", one_line(f"A file could not be read or written: {error}"))
        return EXIT_FAILED
    except Exception as error:  # not expected; still answered in the same protocol
        emit("error", one_line(f"Unexpected error ({type(error).__name__}): {error}"))
        return EXIT_FAILED
    for key in COUNT_KEYS:
        emit(key, counts[key])
    emit("result", "ok")
    return EXIT_OK


if __name__ == "__main__":
    sys.exit(main())
