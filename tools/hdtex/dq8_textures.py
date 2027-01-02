#!/usr/bin/env python3
"""Offline extraction of Dragon Quest VIII (PS2, PAL) map and panel textures.

The texture pictures of the disc are 8-bit TIM2 records kept inside IM3
containers, and those containers sit in the .pak / .img / .nav / .pac files of
DATA.DAT. This module finds them through the DATA.HD6 index (hd6_extract.py),
decodes them, and writes RGBA PNGs in the form hdtex_upscale.py reads:
`<grupo>/<chave>_<w>x<h>.png`, alpha on the GS scale doubled to 0..255 (0x80
becomes 255), with `<chave>` the region key of gs_texture_pack.cpp.

Layout of the records, checked pixel for pixel against game captures:

* IM3 directory: a 16-byte header (magic, 0x10, entry count, 0), then 64-byte
  entries. Each entry is a 32-byte name and eight u32 fields. Field 1 is the
  TIM2 record offset from the start of the IM3 block, field 5 the record size
  (padded to 16 bytes).
* TIM2 picture header: 48 bytes at offset 16. In these records the 8-bit image
  follows the header and the 256-entry RGBA32 CLUT follows the image.
* Pixels are not in raster order. Rows come in bands of four, and the band is
  stored as a unit of 4 * width bytes. Inside a band the offset of a texel is a
  bit permutation of (x, y) with one XOR term; see t8_offset.
* The CLUT is read through the CSM1 index swizzle (index bits 3 and 4 swapped).
* 4-bit pictures (T4) hold a CT32 transfer of width/2 by height/4 words, read
  back through the T4 layout of the GS (see decode_t4). Mode 'linear' reads the
  stored order instead (see decode_record).

Only the standard library and hd6_extract.py are needed to decode. PNG output
uses Pillow, like the rest of tools/hdtex. No game data is stored here.
"""

from __future__ import annotations

import argparse
import functools
import importlib.util
import os
import re
import struct
import sys
from dataclasses import dataclass
from pathlib import Path

HERE = Path(__file__).resolve().parent
HD6_TOOL = HERE.parent / "hd6" / "hd6_extract.py"


def _load_hd6_tool():
    spec = importlib.util.spec_from_file_location("hd6_extract", HD6_TOOL)
    if spec is None or spec.loader is None:
        raise ImportError("cannot load %s" % HD6_TOOL)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


hd6 = _load_hd6_tool()

# Region key (port of src/gfx/gs/gs_texture_pack.cpp): FNV-1a 64 over the
# width, the height and one XXH64-style hash per 16x16 tile.
TILE = 16
TEXEL_BYTES = 4
MASK64 = (1 << 64) - 1
FNV_OFFSET = 1469598103934665603
FNV_PRIME = 1099511628211
XXH_P1 = 0x9E3779B185EBCA87
XXH_P2 = 0xC2B2AE3D27D4EB4F
XXH_P3 = 0x165667B19E3779F9
XXH_P5 = 0x27D4EB2F165667C5

TIM2_MAGIC = b"TIM2"
TIM2_PICTURE = 16
TIM2_PICTURE_HEADER = 48
IMAGE_TYPE_RGB24 = 2
IMAGE_TYPE_RGBA32 = 3
IMAGE_TYPE_4BIT = 4
IMAGE_TYPE_8BIT = 5
CLUT_TYPE_RGBA32 = 3
CLUT_COLOURS = 256
CLUT_COLOURS_4BIT = 16
# Entry name of a raw TIM2 record: a container with no IM3 directory (menu/mticon.pac) names
# its records by this entry and their offset (see tim2_record_at).
ENTRADA_TIM2 = "tim2"

IM3_MAGIC = b"IM3\x00"
IM3_HEADER = 0x10
IM3_ENTRY = 64
IM3_NAME = 32
IM3_MAX_ENTRIES = 64

# Archive members that cannot hold textures (audio). Skipped by the scan.
AUDIO_EXTENSIONS = frozenset({".snd", ".wav", ".mwv"})

MAP_WIDTH = 512
MAP_HEIGHT = 448
MAP_CONTAINER_DIR = "menu/navi_frm/"
MAP_NAME_SUFFIXES = ("_navi0", "_navi1")


class Dq8TextureError(Exception):
    pass


# ---------------------------------------------------------------------------
# Region key


def _mix_word(acc: int, word: int) -> int:
    acc = (acc + word * XXH_P2) & MASK64
    acc = ((acc << 31) | (acc >> 33)) & MASK64
    return (acc * XXH_P1) & MASK64


def _hash_row(acc: int, data: bytes) -> int:
    size = len(data)
    full = size - size % 8
    for i in range(0, full, 8):
        acc = _mix_word(acc, int.from_bytes(data[i:i + 8], "little"))
    if full < size:
        tail = size - full
        word = int.from_bytes(data[full:], "little") ^ (tail << 56)
        acc = _mix_word(acc, word)
    return acc


def _tile_hash(rgba: bytes, width: int, height: int, x0: int, y0: int) -> int:
    acc = XXH_P5
    x1 = min(x0 + TILE, width)
    y1 = min(y0 + TILE, height)
    row_bytes = (x1 - x0) * TEXEL_BYTES
    for row in range(y0, y1):
        start = (row * width + x0) * TEXEL_BYTES
        acc = _hash_row(acc, rgba[start:start + row_bytes])
    acc ^= acc >> 33
    acc = (acc * XXH_P2) & MASK64
    acc ^= acc >> 29
    acc = (acc * XXH_P3) & MASK64
    return acc ^ (acc >> 32)


def region_key(rgba: bytes, width: int, height: int) -> str:
    """Region key of a width x height RGBA region, as 16 lowercase hex digits.

    The alpha is on the GS scale (0..0x80), as the game holds it. The result
    matches gsTexturePackRegionKey in src/gfx/gs/gs_texture_pack.cpp.
    """
    if width < 0 or height < 0 or len(rgba) < width * height * TEXEL_BYTES:
        raise Dq8TextureError("region_key: %d bytes for %dx%d"
                              % (len(rgba), width, height))
    tiles = [_tile_hash(rgba, width, height, x, y)
             for y in range(0, height, TILE)
             for x in range(0, width, TILE)]
    data = struct.pack("<II", width, height)
    data += b"".join(struct.pack("<Q", t) for t in tiles)
    h = FNV_OFFSET
    for byte in data:
        h = ((h ^ byte) * FNV_PRIME) & MASK64
    return "%016x" % h


def gs_to_png_alpha(rgba: bytes) -> bytes:
    """GS alpha (0..0x80) to the PNG alpha the game writes: min(255, 2 * a)."""
    out = bytearray(rgba)
    out[3::4] = bytes(min(255, a * 2) for a in rgba[3::4])
    return bytes(out)


def png_to_gs_alpha(rgba: bytes) -> bytes:
    """Inverse of gs_to_png_alpha for captured PNGs: (a + 1) // 2."""
    out = bytearray(rgba)
    out[3::4] = bytes((a + 1) // 2 for a in rgba[3::4])
    return bytes(out)


# Alpha change named "alfa" in a source of pacote.json. "metade" halves the alpha: after it loads
# menu/mticon.pac the game shifts the alpha of every CLUT colour right by one bit (function
# 0x0036b360, loop 0x36b408-0x36b424: CLUT[i].a >>= 1), so the portraits are drawn at half alpha.
ALFA_METADE = "metade"


def apply_alfa(rgba: bytes, alfa: str | None) -> bytes:
    """GS RGBA bytes with the alpha changed as the source says: None keeps it, ALFA_METADE halves it."""
    if alfa is None:
        return rgba
    if alfa != ALFA_METADE:
        raise Dq8TextureError("unknown alfa %r (expected %r or no alfa field)" % (alfa, ALFA_METADE))
    out = bytearray(rgba)
    out[3::4] = bytes(a >> 1 for a in rgba[3::4])
    return bytes(out)


# ---------------------------------------------------------------------------
# Pixels


def csm1_index(index: int) -> int:
    """CSM1 palette swizzle: swap bits 3 and 4 of the 8-bit index."""
    return (index & ~0x18) | ((index & 0x08) << 1) | ((index & 0x10) >> 1)


def t8_offset(x: int, y: int, width: int) -> int:
    """Byte offset of texel (x, y) in the 8-bit image of a given width.

    The image is a stack of bands, each four rows high and 4 * width bytes long.
    Inside a band, with n = log2(width), the offset q has these bits:

        q0 = y1          q1 = x3          q2 = x0          q3 = x1
        q4 = x2 ^ y1 ^ y2                 q5..q(n) = x4..x(n-1)
        q(n+1) = y0

    so the band base is (y >> 2) * 4 * width. Widths 256 and 512 were checked
    on nine textures (panel sheets, item icons, a glyph sheet and a map)
    against game captures.
    """
    if width < 16 or width > 1024 or width & (width - 1):
        raise Dq8TextureError("unsupported width %d" % width)
    n = width.bit_length() - 1
    j0 = y & 1
    j1 = (y >> 1) & 1
    parity = (y >> 2) & 1
    q = (j1
         | (((x >> 3) & 1) << 1)
         | ((x & 1) << 2)
         | (((x >> 1) & 1) << 3)
         | ((((x >> 2) & 1) ^ j1 ^ parity) << 4)
         | (((x >> 4) & ((1 << (n - 4)) - 1)) << 5)
         | (j0 << (n + 1)))
    return (y >> 2) * (4 * width) + q


@functools.lru_cache(maxsize=8)
def _t8_table(width: int, height: int) -> tuple[int, ...]:
    return tuple(t8_offset(x, y, width)
                 for y in range(height) for x in range(width))


def decode_t8(image: bytes, clut: bytes, width: int, height: int) -> bytes:
    """8-bit indexed image plus 256 RGBA32 CLUT entries to GS-scale RGBA bytes.

    Each texel takes clut[csm1_index(raw)]. The alpha is copied as stored,
    so 0x80 is opaque, as on the GS.
    """
    if height % 4 or width * height > len(image) or len(clut) < CLUT_COLOURS * 4:
        raise Dq8TextureError("decode_t8: bad sizes %dx%d, image %d, clut %d"
                              % (width, height, len(image), len(clut)))
    palette = [bytes(clut[4 * i:4 * i + 4]) for i in range(CLUT_COLOURS)]
    offsets = _t8_table(width, height)
    out = bytearray(width * height * TEXEL_BYTES)
    o = 0
    for k in offsets:
        out[o:o + 4] = palette[csm1_index(image[k])]
        o += 4
    return bytes(out)


# ---------------------------------------------------------------------------
# 4-bit pictures and the stored order

# GS block and column tables for PSMT4 and PSMCT32, as in
# thirdparty/PS2Recomp/ps2xRuntime/include/runtime/gs (ps2_gs_psmt4.h and
# ps2_gs_psmct32.h). gstex.py in the measurement tools reads the same tables.
_BT4 = (
    (0, 2, 8, 10),
    (1, 3, 9, 11),
    (4, 6, 12, 14),
    (5, 7, 13, 15),
    (16, 18, 24, 26),
    (17, 19, 25, 27),
    (20, 22, 28, 30),
    (21, 23, 29, 31),
)

_CT4 = (
    (0, 8, 32, 40, 64, 72, 96, 104, 2, 10, 34, 42, 66, 74, 98, 106, 4, 12, 36, 44, 68, 76, 100, 108, 6, 14, 38, 46, 70, 78, 102, 110),
    (16, 24, 48, 56, 80, 88, 112, 120, 18, 26, 50, 58, 82, 90, 114, 122, 20, 28, 52, 60, 84, 92, 116, 124, 22, 30, 54, 62, 86, 94, 118, 126),
    (65, 73, 97, 105, 1, 9, 33, 41, 67, 75, 99, 107, 3, 11, 35, 43, 69, 77, 101, 109, 5, 13, 37, 45, 71, 79, 103, 111, 7, 15, 39, 47),
    (81, 89, 113, 121, 17, 25, 49, 57, 83, 91, 115, 123, 19, 27, 51, 59, 85, 93, 117, 125, 21, 29, 53, 61, 87, 95, 119, 127, 23, 31, 55, 63),
    (192, 200, 224, 232, 128, 136, 160, 168, 194, 202, 226, 234, 130, 138, 162, 170, 196, 204, 228, 236, 132, 140, 164, 172, 198, 206, 230, 238, 134, 142, 166, 174),
    (208, 216, 240, 248, 144, 152, 176, 184, 210, 218, 242, 250, 146, 154, 178, 186, 212, 220, 244, 252, 148, 156, 180, 188, 214, 222, 246, 254, 150, 158, 182, 190),
    (129, 137, 161, 169, 193, 201, 225, 233, 131, 139, 163, 171, 195, 203, 227, 235, 133, 141, 165, 173, 197, 205, 229, 237, 135, 143, 167, 175, 199, 207, 231, 239),
    (145, 153, 177, 185, 209, 217, 241, 249, 147, 155, 179, 187, 211, 219, 243, 251, 149, 157, 181, 189, 213, 221, 245, 253, 151, 159, 183, 191, 215, 223, 247, 255),
    (256, 264, 288, 296, 320, 328, 352, 360, 258, 266, 290, 298, 322, 330, 354, 362, 260, 268, 292, 300, 324, 332, 356, 364, 262, 270, 294, 302, 326, 334, 358, 366),
    (272, 280, 304, 312, 336, 344, 368, 376, 274, 282, 306, 314, 338, 346, 370, 378, 276, 284, 308, 316, 340, 348, 372, 380, 278, 286, 310, 318, 342, 350, 374, 382),
    (321, 329, 353, 361, 257, 265, 289, 297, 323, 331, 355, 363, 259, 267, 291, 299, 325, 333, 357, 365, 261, 269, 293, 301, 327, 335, 359, 367, 263, 271, 295, 303),
    (337, 345, 369, 377, 273, 281, 305, 313, 339, 347, 371, 379, 275, 283, 307, 315, 341, 349, 373, 381, 277, 285, 309, 317, 343, 351, 375, 383, 279, 287, 311, 319),
    (448, 456, 480, 488, 384, 392, 416, 424, 450, 458, 482, 490, 386, 394, 418, 426, 452, 460, 484, 492, 388, 396, 420, 428, 454, 462, 486, 494, 390, 398, 422, 430),
    (464, 472, 496, 504, 400, 408, 432, 440, 466, 474, 498, 506, 402, 410, 434, 442, 468, 476, 500, 508, 404, 412, 436, 444, 470, 478, 502, 510, 406, 414, 438, 446),
    (385, 393, 417, 425, 449, 457, 481, 489, 387, 395, 419, 427, 451, 459, 483, 491, 389, 397, 421, 429, 453, 461, 485, 493, 391, 399, 423, 431, 455, 463, 487, 495),
    (401, 409, 433, 441, 465, 473, 497, 505, 403, 411, 435, 443, 467, 475, 499, 507, 405, 413, 437, 445, 469, 477, 501, 509, 407, 415, 439, 447, 471, 479, 503, 511),
)

_BT32 = (
    (0, 1, 4, 5, 16, 17, 20, 21),
    (2, 3, 6, 7, 18, 19, 22, 23),
    (8, 9, 12, 13, 24, 25, 28, 29),
    (10, 11, 14, 15, 26, 27, 30, 31),
)

_CT32 = (
    (0, 1, 4, 5, 8, 9, 12, 13),
    (2, 3, 6, 7, 10, 11, 14, 15),
    (16, 17, 20, 21, 24, 25, 28, 29),
    (18, 19, 22, 23, 26, 27, 30, 31),
    (32, 33, 36, 37, 40, 41, 44, 45),
    (34, 35, 38, 39, 42, 43, 46, 47),
    (48, 49, 52, 53, 56, 57, 60, 61),
    (50, 51, 54, 55, 58, 59, 62, 63),
)


def gs_addr_ct32(bp: int, bw: int, x: int, y: int) -> int:
    """Byte address of texel (x, y) of a CT32 buffer at block bp, buffer width bw (64-texel units)."""
    ppr = bw if bw else 1
    page = (bp >> 5) + (y >> 5) * ppr + (x >> 6)
    bid = (bp & 0x1F) + _BT32[(y >> 3) & 3][(x >> 3) & 7]
    return (page << 13) + ((bid >> 5) << 13) + (bid & 0x1F) * 256 + _CT32[y & 7][x & 7] * 4


def gs_addr_t4(bp: int, bw: int, x: int, y: int) -> int:
    """Nibble address of texel (x, y) of a T4 buffer: byte address * 2 + high-nibble flag."""
    ppr = (bw >> 1) if (bw >> 1) else 1
    page = (bp >> 5) + (y >> 7) * ppr + (x >> 7)
    bid = (bp & 0x1F) + _BT4[(y >> 4) & 7][(x >> 5) & 3]
    return (page << 14) + ((bid >> 5) << 14) + (bid & 0x1F) * 512 + _CT4[y & 0xF][x & 0x1F]


@functools.lru_cache(maxsize=16)
def _t4_table(width: int, height: int) -> tuple[int, ...]:
    """Disk nibble index of each T4 texel in raster order, or -1 if the transfer lacks it.

    The disk holds the picture as a CT32 transfer of (width / 2) x (height / 4) words
    with DBW = TBW / 2; the GS reads it back as T4 with TBW = max(2, width / 64).
    The index is 2 * (byte index) + high-nibble flag.
    """
    bw = max(2, width // 64)
    uw, uh = width // 2, height // 4
    dbw = max(1, bw // 2)
    word_at = {}
    for y in range(uh):
        for x in range(uw):
            word_at[gs_addr_ct32(0, dbw, x, y) >> 2] = (y * uw + x) * 4
    tab = []
    for y in range(height):
        for x in range(width):
            n = gs_addr_t4(0, bw, x, y)
            byte = n >> 1
            src = word_at.get(byte >> 2)
            tab.append(-1 if src is None else (src + (byte & 3)) * 2 + (n & 1))
    return tuple(tab)


def _check_t4(image: bytes, clut: bytes, width: int, height: int, swizzled: bool) -> None:
    if width < 2 or width % 2 or (swizzled and height % 4):
        raise Dq8TextureError("T4 size %dx%d not allowed" % (width, height))
    if len(image) < width * height // 2:
        raise Dq8TextureError("T4 image %d bytes for %dx%d" % (len(image), width, height))
    if len(clut) < CLUT_COLOURS_4BIT * 4:
        raise Dq8TextureError("T4 clut of %d bytes" % len(clut))


def decode_t4(image: bytes, clut: bytes, width: int, height: int) -> bytes:
    """4-bit image in transfer layout plus 16 RGBA32 CLUT entries to GS-scale RGBA bytes.

    Texels the transfer does not hold stay transparent black.
    """
    _check_t4(image, clut, width, height, swizzled=True)
    palette = [bytes(clut[4 * i:4 * i + 4]) for i in range(CLUT_COLOURS_4BIT)]
    out = bytearray(width * height * TEXEL_BYTES)
    o = 0
    for k in _t4_table(width, height):
        if k >= 0:
            b = image[k >> 1]
            out[o:o + 4] = palette[(b >> 4) if k & 1 else (b & 15)]
        o += 4
    return bytes(out)


def decode_t4_linear(image: bytes, clut: bytes, width: int, height: int) -> bytes:
    """4-bit image in stored order (low nibble first) to GS-scale RGBA bytes."""
    _check_t4(image, clut, width, height, swizzled=False)
    palette = [bytes(clut[4 * i:4 * i + 4]) for i in range(CLUT_COLOURS_4BIT)]
    out = bytearray()
    for b in image[:width * height // 2]:
        out += palette[b & 15] + palette[b >> 4]
    return bytes(out)


def decode_t8_linear(image: bytes, clut: bytes, width: int, height: int) -> bytes:
    """8-bit image in stored order (no band layout) to GS-scale RGBA bytes, CSM1 applied."""
    if width * height > len(image) or len(clut) < CLUT_COLOURS * 4:
        raise Dq8TextureError("decode_t8_linear: bad sizes %dx%d, image %d, clut %d"
                              % (width, height, len(image), len(clut)))
    palette = [bytes(clut[4 * i:4 * i + 4]) for i in range(CLUT_COLOURS)]
    palette = [palette[csm1_index(i)] for i in range(CLUT_COLOURS)]
    return b"".join(palette[b] for b in image[:width * height])


def decode_rgba32(image: bytes, width: int, height: int) -> bytes:
    """32-bit RGBA picture in stored order; the alpha is the GS alpha, as stored."""
    if width * height * TEXEL_BYTES > len(image):
        raise Dq8TextureError("RGBA32 image %d bytes for %dx%d" % (len(image), width, height))
    return bytes(image[:width * height * TEXEL_BYTES])


def decode_rgb24(image: bytes, width: int, height: int) -> bytes:
    """24-bit RGB picture in stored order; every texel is opaque (GS alpha 0x80)."""
    if width * height * 3 > len(image):
        raise Dq8TextureError("RGB24 image %d bytes for %dx%d" % (len(image), width, height))
    out = bytearray(width * height * TEXEL_BYTES)
    out[0::4] = image[0:width * height * 3:3]
    out[1::4] = image[1:width * height * 3:3]
    out[2::4] = image[2:width * height * 3:3]
    out[3::4] = b"\x80" * (width * height)
    return bytes(out)


# ---------------------------------------------------------------------------
# Containers


@dataclass(frozen=True)
class Tim2Picture:
    width: int
    height: int
    image_type: int
    clut_type: int
    clut_colours: int
    mip_count: int
    image: bytes
    clut: bytes


def parse_tim2(data: bytes) -> Tim2Picture:
    """Parse the first picture of a TIM2 record (see module docstring)."""
    if len(data) < TIM2_PICTURE + TIM2_PICTURE_HEADER or data[:4] != TIM2_MAGIC:
        raise Dq8TextureError("not a TIM2 record")
    if struct.unpack_from("<H", data, 6)[0] < 1:
        raise Dq8TextureError("TIM2 record without pictures")
    base = TIM2_PICTURE
    _total, clut_size, image_size, header_size, clut_colours = struct.unpack_from(
        "<IIIHH", data, base)
    (_fmt, mips, clut_type, image_type,
     width, height) = struct.unpack_from("<BBBBHH", data, base + 16)
    if header_size < TIM2_PICTURE_HEADER:
        raise Dq8TextureError("TIM2 header size %d" % header_size)
    image_at = base + header_size
    clut_at = image_at + image_size
    if clut_at + clut_size > len(data):
        raise Dq8TextureError("TIM2 data runs past the record")
    return Tim2Picture(width, height, image_type, clut_type, clut_colours,
                       mips, data[image_at:clut_at],
                       data[clut_at:clut_at + clut_size])


def decode_picture(data: bytes) -> tuple[int, int, bytes]:
    """Decode an 8-bit RGBA32 TIM2 record to (width, height, GS RGBA bytes)."""
    pic = parse_tim2(data)
    if (pic.image_type != IMAGE_TYPE_8BIT or pic.clut_type != CLUT_TYPE_RGBA32
            or pic.clut_colours != CLUT_COLOURS):
        raise Dq8TextureError("not an 8-bit RGBA32 picture (types %d/%d, %d colours)"
                              % (pic.image_type, pic.clut_type, pic.clut_colours))
    if pic.width * pic.height != len(pic.image):
        raise Dq8TextureError("image size %d != %dx%d"
                              % (len(pic.image), pic.width, pic.height))
    return pic.width, pic.height, decode_t8(pic.image, pic.clut,
                                            pic.width, pic.height)


def decode_record(data: bytes, mode: str = "auto") -> tuple[int, int, bytes]:
    """Decode the first picture of a TIM2 record to (width, height, GS RGBA bytes).

    Mode 'auto' reads the picture in its GS layout: 8-bit by bands (decode_t8) and
    4-bit through the transfer (decode_t4). Mode 'linear' reads the stored order
    (decode_t8_linear, decode_t4_linear). Direct-colour pictures (32-bit and 24-bit)
    are stored in order in both modes.
    """
    if mode not in ("auto", "linear"):
        raise Dq8TextureError("unknown mode %r" % mode)
    pic = parse_tim2(data)
    w, h = pic.width, pic.height
    if pic.image_type == IMAGE_TYPE_8BIT and pic.clut_type == CLUT_TYPE_RGBA32 \
            and pic.clut_colours == CLUT_COLOURS:
        gs = (decode_t8 if mode == "auto" else decode_t8_linear)(pic.image, pic.clut, w, h)
    elif pic.image_type == IMAGE_TYPE_4BIT and pic.clut_type == CLUT_TYPE_RGBA32 \
            and pic.clut_colours == CLUT_COLOURS_4BIT:
        gs = (decode_t4 if mode == "auto" else decode_t4_linear)(pic.image, pic.clut, w, h)
    elif pic.image_type == IMAGE_TYPE_RGBA32:
        gs = decode_rgba32(pic.image, w, h)
    elif pic.image_type == IMAGE_TYPE_RGB24:
        gs = decode_rgb24(pic.image, w, h)
    else:
        raise Dq8TextureError("picture type %d/%d with %d colours is not decoded"
                              % (pic.image_type, pic.clut_type, pic.clut_colours))
    return w, h, gs


@dataclass(frozen=True)
class Im3Entry:
    name: str
    offset: int  # TIM2 record offset inside the container
    size: int    # TIM2 record size, padded to 16 bytes


def _u32(data: bytes, at: int) -> int:
    return struct.unpack_from("<I", data, at)[0]


def iter_im3_blocks(data: bytes):
    """Yield (block_offset, entries) for each valid IM3 directory in data.

    A directory is valid when every entry names a printable string and points
    at a TIM2 record inside data. Anything else that matches the magic is skipped.
    """
    for match in re.finditer(re.escape(IM3_MAGIC), data):
        base = match.start()
        if base + IM3_HEADER > len(data) or _u32(data, base + 4) != IM3_HEADER:
            continue
        count = _u32(data, base + 8)
        if not 1 <= count <= IM3_MAX_ENTRIES:
            continue
        if base + IM3_HEADER + count * IM3_ENTRY > len(data):
            continue
        entries = []
        valid = True
        for i in range(count):
            e = base + IM3_HEADER + i * IM3_ENTRY
            name = data[e:e + IM3_NAME].split(b"\x00", 1)[0]
            if not name or any(not 0x20 <= b <= 0x7E for b in name):
                valid = False
                break
            fields = struct.unpack_from("<8I", data, e + IM3_NAME)
            offset = base + fields[1]
            size = fields[5]
            if (size == 0 or offset + size > len(data)
                    or data[offset:offset + 4] != TIM2_MAGIC):
                valid = False
                break
            entries.append(Im3Entry(name.decode("ascii"), offset, size))
        if valid:
            yield base, entries


@dataclass(frozen=True)
class TextureRef:
    container: str        # archive name from DATA.HD6, '/' separated
    container_offset: int  # byte offset of the container inside DATA.DAT
    container_size: int
    name: str
    offset: int           # TIM2 record offset inside the container
    size: int             # TIM2 record size
    width: int
    height: int
    image_type: int
    clut_type: int


def refs_in_container(container: str, container_offset: int, data: bytes):
    """Texture references (with their TIM2 headers read) in one container."""
    refs = []
    if IM3_MAGIC not in data:
        return refs
    for _base, entries in iter_im3_blocks(data):
        for e in entries:
            try:
                pic = parse_tim2(data[e.offset:e.offset + e.size])
            except Dq8TextureError:
                continue
            refs.append(TextureRef(container, container_offset, len(data),
                                   e.name, e.offset, e.size, pic.width,
                                   pic.height, pic.image_type, pic.clut_type))
    return refs


def tim2_record_at(data: bytes, offset: int) -> bytes:
    """The raw TIM2 record at offset in a container with no IM3 directory (menu/mticon.pac).

    The magic must be at offset. The record is cut by the header of its first picture: the
    picture's total size (its header, image and CLUT) follows the 16-byte file header. A record
    that runs past the end of the container is refused.
    """
    if offset < 0 or data[offset:offset + len(TIM2_MAGIC)] != TIM2_MAGIC:
        raise Dq8TextureError("no TIM2 record at %d" % offset)
    if offset + TIM2_PICTURE + 4 > len(data):
        raise Dq8TextureError("TIM2 header at %d runs past the container" % offset)
    total = _u32(data, offset + TIM2_PICTURE)
    if total < TIM2_PICTURE_HEADER:
        raise Dq8TextureError("TIM2 picture at %d has size %d" % (offset, total))
    end = offset + TIM2_PICTURE + total
    if end > len(data):
        raise Dq8TextureError("TIM2 record at %d runs past the container" % offset)
    return data[offset:end]


class Archive:
    """DATA.DAT read through its DATA.HD6 index."""

    def __init__(self, hd6_path: str | os.PathLike, dat_path: str | os.PathLike):
        with open(hd6_path, "rb") as f:
            _tokens, entries = hd6.parse_hd6(f.read())
        self.dat_path = os.fspath(dat_path)
        self.entries = []
        for e in entries:
            if e["sentinel"]:
                continue
            self.entries.append((hd6.sanitize_name(e["name"]), e["offset"], e["size"]))

    def scan(self, skip_extensions=AUDIO_EXTENSIONS):
        """Every texture reference in the archive, in index order."""
        refs = []
        with open(self.dat_path, "rb") as dat:
            for name, offset, size in sorted(self.entries, key=lambda t: t[1]):
                if os.path.splitext(name)[1].lower() in skip_extensions or size < 0x40:
                    continue
                dat.seek(offset)
                data = dat.read(size)
                refs.extend(refs_in_container(name, offset, data))
        return refs

    def read_record(self, ref: TextureRef) -> bytes:
        with open(self.dat_path, "rb") as dat:
            dat.seek(ref.container_offset + ref.offset)
            data = dat.read(ref.size)
        if len(data) != ref.size:
            raise Dq8TextureError("short read for %s/%s" % (ref.container, ref.name))
        return data

    def read_container(self, name: str) -> bytes:
        for entry_name, offset, size in self.entries:
            if entry_name == name:
                with open(self.dat_path, "rb") as dat:
                    dat.seek(offset)
                    return dat.read(size)
        raise Dq8TextureError("no archive member named %r" % name)


# ---------------------------------------------------------------------------
# Selection and inventory


def is_map_ref(ref: TextureRef) -> bool:
    """True for the world-map textures '<area>_navi0' and '<area>_navi1'."""
    return (ref.container.startswith(MAP_CONTAINER_DIR)
            and ref.name.endswith(MAP_NAME_SUFFIXES)
            and (ref.width, ref.height) == (MAP_WIDTH, MAP_HEIGHT)
            and ref.image_type == IMAGE_TYPE_8BIT)


def inventory_group(ref: TextureRef) -> str | None:
    """Group label of an inventory row, or None when the texture is not listed."""
    name = ref.name
    path = ref.container
    if name == "nabibase":
        return "nabibase"
    if name.startswith("dng_sys"):
        return "dng_sys"
    if name.startswith("nmlcmd"):
        return "painel nmlcmd"
    if name.startswith("syscmd"):
        return "painel syscmd"
    if name == "btlcmd0":
        return "painel btlcmd0"
    if name.startswith("menu_bg_"):
        return "painel menu_bg"
    if name.startswith("itemcole"):
        return "painel itemcole"
    if any(tag in path for tag in ("/wm3/", "wmap", "wm_frame", "worldmap")):
        return "mapa-mundi"
    return None


# ---------------------------------------------------------------------------
# Output


def write_png_rgba(path: str | os.PathLike, width: int, height: int, rgba: bytes) -> None:
    from PIL import Image

    Image.frombytes("RGBA", (width, height), rgba).save(os.fspath(path), "PNG")


def capture_mismatches(gs_rgba: bytes, width: int, height: int,
                       capture_png: str | os.PathLike) -> tuple[int, str]:
    """Compare a decoded region with a captured PNG (top-left crop).

    Returns (texels that differ, capture key). The comparison is on the PNG
    alpha the game writes, so it is the same test the captures went through.
    """
    from PIL import Image

    im = Image.open(os.fspath(capture_png)).convert("RGBA")
    if im.size[0] < width or im.size[1] < height:
        raise Dq8TextureError("capture %s smaller than %dx%d"
                              % (capture_png, width, height))
    cap = im.crop((0, 0, width, height)).tobytes()
    expected = gs_to_png_alpha(gs_rgba)
    diff = sum(1 for i in range(0, len(cap), 4)
               if cap[i:i + 4] != expected[i:i + 4])
    key = region_key(png_to_gs_alpha(cap), width, height)
    return diff, key


def _write_tsv(path: str, header: list[str], rows: list[list[str]]) -> None:
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\t".join(header) + "\n")
        for row in rows:
            f.write("\t".join(str(v) for v in row) + "\n")


def cmd_inventory(args) -> int:
    archive = Archive(args.hd6, args.dat)
    refs = archive.scan()
    rows = []
    for ref in refs:
        group = inventory_group(ref)
        if group is None:
            continue
        rows.append([group, ref.name, ref.width, ref.height, ref.size,
                     ref.container, ref.container_size])
    rows.sort(key=lambda r: (r[0], r[5], r[1]))
    _write_tsv(args.out, ["grupo", "nome", "largura", "altura", "bytes_textura",
                          "pak", "bytes_pak"], rows)
    counts: dict[str, int] = {}
    for r in rows:
        counts[r[0]] = counts.get(r[0], 0) + 1
    for group in sorted(counts):
        print("%s: %d texturas" % (group, counts[group]))
    print("inventario: %d linhas -> %s" % (len(rows), args.out))
    return 0


def cmd_maps(args) -> int:
    archive = Archive(args.hd6, args.dat)
    refs = [r for r in archive.scan() if is_map_ref(r)]
    refs.sort(key=lambda r: (r.container, r.name))
    os.makedirs(args.out_dir, exist_ok=True)
    checks = {}
    for item in args.check_capture or []:
        name, _, path = item.partition("=")
        checks[name] = path
    table = []
    written: dict[str, str] = {}
    failures = 0
    for ref in refs:
        width, height, gs = decode_picture(archive.read_record(ref))
        key = region_key(gs, width, height)
        fname = "%s_%dx%d.png" % (key, width, height)
        note = ""
        if key in written:
            note = "mesmo conteudo que %s" % written[key]
        else:
            written[key] = "%s/%s" % (ref.container, ref.name)
            write_png_rgba(os.path.join(args.out_dir, fname), width, height,
                           gs_to_png_alpha(gs))
        if ref.name in checks:
            diff, cap_key = capture_mismatches(gs, width, height, checks[ref.name])
            note = (note + "; " if note else "") + (
                "captura: %d texels diferentes, chave da captura %s, %s"
                % (diff, cap_key, "igual" if diff == 0 and cap_key == key
                   else "DIFERENTE"))
            if diff or cap_key != key:
                failures += 1
        table.append([ref.name, ref.container, key, fname, width, height, note])
        print("%s <- %s: %s" % (ref.name, ref.container, key))
    _write_tsv(args.table, ["nome", "pak", "chave", "arquivo", "largura",
                            "altura", "observacao"], table)
    print("mapas: %d texturas, %d chaves distintas -> %s"
          % (len(refs), len(written), args.out_dir))
    return 1 if failures else 0


def cmd_extract(args) -> int:
    archive = Archive(args.hd6, args.dat)
    data = archive.read_container(args.container)
    refs = [r for r in refs_in_container(args.container, 0, data)
            if r.name == args.name]
    if not refs:
        raise Dq8TextureError("%s/%s not found" % (args.container, args.name))
    ref = refs[0]
    width, height, gs = decode_picture(data[ref.offset:ref.offset + ref.size])
    key = region_key(gs, width, height)
    print("%s/%s %dx%d chave %s" % (ref.container, ref.name, width, height, key))
    if args.capture:
        diff, cap_key = capture_mismatches(gs, width, height, args.capture)
        print("captura %s: %d texels diferentes; chave da captura %s; %s"
              % (args.capture, diff, cap_key,
                 "igual" if diff == 0 and cap_key == key else "DIFERENTE"))
        if diff or cap_key != key:
            return 1
    if args.out_dir:
        os.makedirs(args.out_dir, exist_ok=True)
        fname = "%s_%dx%d.png" % (key, width, height)
        write_png_rgba(os.path.join(args.out_dir, fname), width, height,
                       gs_to_png_alpha(gs))
        print("png -> %s" % os.path.join(args.out_dir, fname))
    return 0


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    sub = ap.add_subparsers(dest="cmd", required=True)

    inv = sub.add_parser("inventory", help="list map, nabibase, dng_sys and panel textures")
    inv.add_argument("--hd6", required=True)
    inv.add_argument("--dat", required=True)
    inv.add_argument("--out", required=True, help="output TSV")
    inv.set_defaults(func=cmd_inventory)

    maps = sub.add_parser("maps", help="extract the world-map textures as PNG")
    maps.add_argument("--hd6", required=True)
    maps.add_argument("--dat", required=True)
    maps.add_argument("--out-dir", required=True, help="<grupo> folder for the PNGs")
    maps.add_argument("--table", required=True, help="output TSV name -> key")
    maps.add_argument("--check-capture", action="append", metavar="NOME=PNG",
                      help="compare texture NOME with a captured PNG (repeatable)")
    maps.set_defaults(func=cmd_maps)

    ext = sub.add_parser("extract", help="decode one texture (for capture checks)")
    ext.add_argument("--hd6", required=True)
    ext.add_argument("--dat", required=True)
    ext.add_argument("--container", required=True, help="archive name, e.g. menu/shp_1.pak")
    ext.add_argument("--name", required=True)
    ext.add_argument("--capture", help="captured PNG to compare with")
    ext.add_argument("--out-dir", help="also write the PNG here")
    ext.set_defaults(func=cmd_extract)
    return ap


def main(argv=None) -> int:
    args = build_parser().parse_args(argv)
    try:
        return args.func(args)
    except (Dq8TextureError, hd6.Hd6Error, OSError) as exc:
        print("error: %s" % exc, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
