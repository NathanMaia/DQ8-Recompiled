"""The movies folder: which videos are there, and which of them the generator made.

<saida>\\hd-movies.txt lists the movies this generator made: the recipe, the file size and the time the
movie took. A movie is the generator's only while the manifest lists it and the file keeps that size.
Any other video that the game would find for the movie is the user's: it is never overwritten, and it
counts as ready. A lost or unreadable manifest makes every video the user's, which is the safe direction.

The game looks for <movie>.<extension> and then for the bare name, in the folder itself (MPEG.cpp,
findHdReplacementMovie); this module does the same, and ignores the case of the names.
"""

from __future__ import annotations

import os
import time
from dataclasses import dataclass, field
from pathlib import Path

VERSION = 1
MANIFEST_FILE = "hd-movies.txt"
# The recipe of the movies this generator makes. It is written to the manifest only: the game does not read it.
RECEITA_FILMES = 1
EXTENSIONS = (".mp4", ".mkv", ".webm", ".mov", ".avi")
MISSING, MADE, USERS = "missing", "made", "users"
# os.replace can fail while the game has the target open: it is tried for about 5 s.
REPLACE_TRIES = 100
REPLACE_WAIT_SECONDS = 0.05


@dataclass
class Entry:
    recipe: int
    size: int
    ms: int


@dataclass
class Manifest:
    ms_per_frame: int = 0
    movies: dict[str, Entry] = field(default_factory=dict)


def replace_with_retries(source: Path, target: Path) -> None:
    """os.replace, retried while the target is held open by another program. Raises PermissionError after that."""
    for attempt in range(REPLACE_TRIES):
        try:
            os.replace(source, target)
            return
        except PermissionError:
            if attempt + 1 == REPLACE_TRIES:
                raise
            time.sleep(REPLACE_WAIT_SECONDS)


def read_manifest(saida: Path) -> Manifest:
    """The manifest of saida. Missing, unreadable or of another version: an empty one."""
    try:
        lines = (saida / MANIFEST_FILE).read_text(encoding="utf-8").splitlines()
    except (OSError, UnicodeDecodeError):
        return Manifest()
    manifest = Manifest()
    version = None
    for line in lines:
        key, sep, value = line.partition("=")
        if not sep:
            continue
        if key == "version":
            version = value
        elif key == "ms_per_frame" and value.isdigit():
            manifest.ms_per_frame = int(value)
        elif key.startswith("movie."):
            parts = value.split()
            if len(parts) == 3 and all(part.isdigit() for part in parts):
                manifest.movies[key[len("movie."):]] = Entry(*(int(part) for part in parts))
    return manifest if version == str(VERSION) else Manifest()


def write_manifest(saida: Path, manifest: Manifest) -> None:
    """Writes the manifest atomically: a temporary file, then os.replace."""
    saida.mkdir(parents=True, exist_ok=True)
    lines = [f"version={VERSION}"]
    if manifest.ms_per_frame:
        lines.append(f"ms_per_frame={manifest.ms_per_frame}")
    for rel in sorted(manifest.movies):
        entry = manifest.movies[rel]
        lines.append(f"movie.{rel}={entry.recipe} {entry.size} {entry.ms}")
    temporary = saida / f"{MANIFEST_FILE}.{os.getpid()}.tmp"
    temporary.write_text("\n".join(lines) + "\n", encoding="utf-8")
    replace_with_retries(temporary, saida / MANIFEST_FILE)


def existing_video(saida: Path, rel: str) -> Path | None:
    """The first video the game would find for rel, or None: <rel> and then the bare name, each with the
    extensions in the game's order, without regard to case."""
    bare = rel.rsplit("/", 1)[-1]
    for base in dict.fromkeys((rel, bare)):
        folder, name = os.path.split(base)
        directory = saida / folder
        if not directory.is_dir():
            continue
        names = {entry.name.lower(): entry.name for entry in os.scandir(directory) if entry.is_file()}
        for extension in EXTENSIONS:
            actual = names.get((name + extension).lower())
            if actual is not None:
                return directory / actual
    return None


def is_ours(rel: str, path: Path, manifest: Manifest) -> bool:
    """True when the manifest lists rel with this recipe and the file still has the size it had."""
    entry = manifest.movies.get(rel)
    try:
        size = path.stat().st_size
    except OSError:
        return False
    return entry is not None and entry.recipe == RECEITA_FILMES and entry.size == size


def presence(saida: Path, rel: str, manifest: Manifest) -> str:
    """MISSING, MADE (the generator's, at <rel>.mp4 under its exact name) or USERS (any other video)."""
    found = existing_video(saida, rel)
    if found is None:
        return MISSING
    ours = saida / f"{rel}.mp4"
    if found.name == ours.name and found.parent == ours.parent and is_ours(rel, found, manifest):
        return MADE
    return USERS
