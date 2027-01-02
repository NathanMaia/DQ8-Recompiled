"""Finds the key of the game's MVI movies from the movies themselves. Nothing is stored or printed.

Every MVI ends in a block of 0xFF bytes of the plain movie, and the game's key repeats every KEY_SIZE
bytes. So the last aligned blocks of a movie, XOR 0xFF, are candidate keys, and the right one makes the
movie start with the pack header. The key is the candidate that most movies agree on. Before each movie
is made, its start is checked again with that key (starts_with_pack).
"""

from __future__ import annotations

import collections
import os
from collections.abc import Iterator
from pathlib import Path

import mvi_decrypt  # tools/mvi; the generator puts it on sys.path

MAGIC = b"\x00\x00\x01\xba"  # the pack header every decrypted movie starts with
TRAILER = mvi_decrypt.TRAILER  # 4 bytes after the encrypted body
BLOCK = mvi_decrypt.BLOCK  # 0x4000: the body of every movie is a whole number of these
KEY_SIZE = 2048  # the key repeats every KEY_SIZE bytes; candidates are aligned to it
TAIL_BLOCKS = 40  # how many aligned blocks at the end of a movie are tried as candidates
FILL = 0xFF  # the plain movie ends in blocks of this byte
PIECE = 16 * BLOCK  # decrypt and feed in 256 KB: a multiple of BLOCK, so each piece starts at key offset 0
INVERT = bytes(value ^ FILL for value in range(256))


class KeyNotFound(Exception):
    """No key can be derived from the movies, or two keys tie."""


def movie_paths(dados: Path) -> list[Path]:
    """Every .MVI under <dados>/MOVIE, sorted."""
    root = dados / "MOVIE"
    if not root.is_dir():
        return []
    return sorted(Path(path) for path in mvi_decrypt.find_mvis(str(root)))


def body_length(size: int) -> int | None:
    """The encrypted body length of a movie of this file size, or None when the size is not a movie."""
    body = size - TRAILER
    return body if body > 0 and body % BLOCK == 0 else None


def _xor(left: bytes, right: bytes) -> bytes:
    return bytes(a ^ b for a, b in zip(left, right))


def key_of_file(path: Path) -> bytes | None:
    """The key that this movie's padding gives, or None when no candidate makes its start a pack header."""
    size = os.path.getsize(path)
    body = body_length(size)
    if body is None:
        return None
    with open(path, "rb") as handle:
        head = handle.read(len(MAGIC))
        for index in range(min(TAIL_BLOCKS, body // KEY_SIZE)):
            handle.seek(body - (index + 1) * KEY_SIZE)
            candidate = handle.read(KEY_SIZE).translate(INVERT)
            if _xor(head, candidate) == MAGIC:
                return candidate
    return None


def elect_key(paths: list[Path]) -> bytes:
    """The key most movies agree on. Raises KeyNotFound when none gives one, or two tie."""
    votes: collections.Counter[bytes] = collections.Counter()
    for path in paths:
        key = key_of_file(path)
        if key is not None:
            votes[key] += 1
    ranked = votes.most_common(2)
    if not ranked:
        raise KeyNotFound("no movie in the game data gives a key: the game data may be incomplete")
    if len(ranked) > 1 and ranked[0][1] == ranked[1][1]:
        raise KeyNotFound("two candidate keys have the same number of movies: the game data is not usable")
    return ranked[0][0]


def starts_with_pack(path: Path, key: bytes) -> bool:
    """True when the movie, decrypted with key, starts with the pack header."""
    with open(path, "rb") as handle:
        head = handle.read(len(MAGIC))
    return len(head) == len(MAGIC) and _xor(head, key) == MAGIC


def decrypt_pieces(path: Path, key: bytes, piece: int = PIECE) -> Iterator[bytes]:
    """The decrypted movie, in pieces that join to the same bytes as decrypt_bytes on the whole file."""
    body = body_length(os.path.getsize(path))
    if body is None:
        raise ValueError("the movie has a length that is not a pack of the game's movies")
    left = body
    with open(path, "rb") as handle:
        while left:
            count = min(piece, left)
            chunk = handle.read(count)
            if len(chunk) != count:
                raise ValueError("the movie changed while it was being read")
            yield mvi_decrypt.decrypt_bytes(chunk + bytes(TRAILER), key)
            left -= count
