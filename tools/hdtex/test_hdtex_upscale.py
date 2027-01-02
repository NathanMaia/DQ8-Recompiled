"""Tests for hdtex_upscale. Synthetic images only; no game data is used."""

from __future__ import annotations

import contextlib
import ctypes
import hashlib
import io
import os
import random
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import zlib
from collections.abc import Callable
from pathlib import Path
from unittest import mock

from PIL import Image, ImageChops

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import hdtex_upscale as hu  # noqa: E402


def bicubic_upscaler(src: str, dst: str) -> None:
    """Fake upscaler: plain bicubic FACTOR x, one call per folder."""
    for name in sorted(os.listdir(src)):
        with Image.open(os.path.join(src, name)) as im:
            rgb = im.convert("RGB")
        big = rgb.resize((rgb.width * 4, rgb.height * 4), Image.Resampling.BICUBIC)
        big.save(os.path.join(dst, name), format="PNG")


def shifted_upscaler(amount: int) -> hu.Upscaler:
    """Fake upscaler that brightens the whole result, like a colour-shifting model."""
    def upscale(src: str, dst: str) -> None:
        bicubic_upscaler(src, dst)
        for name in os.listdir(dst):
            path = os.path.join(dst, name)
            with Image.open(path) as im:
                rgb = im.convert("RGB")
            shifted = ImageChops.add(rgb, Image.new("RGB", rgb.size, (amount,) * 3))
            shifted.save(path, format="PNG")
    return upscale


def make_capture(w: int, h: int) -> Image.Image:
    """Smooth colour ramp; opaque block; partial-alpha ring; transparent surround."""
    img = Image.new("RGBA", (w, h))
    px = img.load()
    for y in range(h):
        for x in range(w):
            r = x * 255 // (w - 1)
            g = y * 255 // (h - 1)
            b = 90 + (x + 2 * y) % 40
            if 4 <= x < w - 4 and 4 <= y < h - 4:
                a = 255
            elif 3 <= x < w - 3 and 3 <= y < h - 3:
                a = 128
            else:
                a = 0
            px[x, y] = (r, g, b, a)
    return img


def opaque_texel_error(src: Image.Image, out: Image.Image) -> float:
    """Mean abs RGB error (0..255) over opaque source texels after 4x box reduction."""
    reduced = out.convert("RGB").reduce(4)
    sp = src.load()
    rp = reduced.load()
    total = count = 0
    for y in range(src.height):
        for x in range(src.width):
            if sp[x, y][3] == 255:
                for c in range(3):
                    total += abs(sp[x, y][c] - rp[x + 1, y + 1][c])
                count += 3
    return total / count


MARGIN = 8  # replicated context texels around the region (README, pipeline step 2)
SCALE = 4  # FACTOR: the cell is SCALE x the region, plus a 1-texel border


def painted_upscaler(transform: Callable[[Image.Image], Image.Image],
                     only_first: bool = False) -> hu.Upscaler:
    """Bicubic fake whose output goes through transform, for the first item or all."""
    def upscale(src: str, dst: str) -> None:
        bicubic_upscaler(src, dst)
        names = sorted(os.listdir(dst))
        for name in (names[:1] if only_first else names):
            path = os.path.join(dst, name)
            with Image.open(path) as im:
                rgb = im.convert("RGB")
            transform(rgb).save(path, format="PNG")
    return upscale


def recording_upscaler(seen: list[Image.Image]) -> hu.Upscaler:
    """Bicubic fake that also keeps the RGB input of every item it receives."""
    def upscale(src: str, dst: str) -> None:
        for name in sorted(os.listdir(src)):
            with Image.open(os.path.join(src, name)) as im:
                seen.append(im.convert("RGB"))
        bicubic_upscaler(src, dst)
    return upscale


def nearest_upscaler(src: str, dst: str) -> None:
    """Exact fake: nearest-neighbour SCALE x. The colour fix then changes nothing."""
    for name in sorted(os.listdir(src)):
        with Image.open(os.path.join(src, name)) as im:
            rgb = im.convert("RGB")
        rgb.resize((rgb.width * SCALE, rgb.height * SCALE), Image.Resampling.NEAREST).save(
            os.path.join(dst, name), format="PNG")


def png_with_chunk(width: int, height: int, ctype: bytes, data: bytes) -> bytes:
    """A valid PNG with one extra chunk before IEND. The chunk CRC is correct."""
    buf = io.BytesIO()
    Image.new("RGBA", (width, height), (10, 20, 30, 255)).save(buf, format="PNG")
    raw = buf.getvalue()
    iend = raw.rfind(b"IEND") - 4
    chunk = (struct.pack(">I", len(data)) + ctype + data
             + struct.pack(">I", zlib.crc32(ctype + data)))
    return raw[:iend] + chunk + raw[iend:]


def clamped_alpha_oracle(src: Image.Image) -> list[list[int]]:
    """Expected output alpha, row by row, written from the spec alone.

    Bicubic SCALE x of the edge-replicated alpha, clamped to the min and max of
    the 5x5 texel window (+-2 texels) around the texel of each output pixel.
    """
    w, h = src.size
    alpha = src.getchannel("A")
    pw, ph = w + 2 * MARGIN, h + 2 * MARGIN
    padded = Image.new("L", (pw, ph))
    for py in range(ph):
        for px in range(pw):
            padded.putpixel((px, py), alpha.getpixel(
                (min(max(px - MARGIN, 0), w - 1), min(max(py - MARGIN, 0), h - 1))))
    smooth = padded.resize((pw * SCALE, ph * SCALE), Image.Resampling.BICUBIC)
    start = (MARGIN - 1) * SCALE  # the cell is the region plus its 1-texel border
    windows: dict[tuple[int, int], tuple[int, int]] = {}
    rows = []
    for oy in range((h + 2) * SCALE):
        row = []
        for ox in range((w + 2) * SCALE):
            X, Y = ox + start, oy + start
            texel = (X // SCALE, Y // SCALE)
            if texel not in windows:
                around = [padded.getpixel((min(max(texel[0] + dx, 0), pw - 1),
                                           min(max(texel[1] + dy, 0), ph - 1)))
                          for dy in range(-2, 3) for dx in range(-2, 3)]
                windows[texel] = (min(around), max(around))
            low, high = windows[texel]
            row.append(min(max(smooth.getpixel((X, Y)), low), high))
        rows.append(row)
    return rows


class HdtexTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = scratch_tmp("hdtex_test_")
        self.root = self._tmp.name
        self.captures = os.path.join(self.root, "captura")
        self.out = os.path.join(self.root, "saida")
        os.makedirs(self.captures)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def write_capture(self, group: str, key: str, img: Image.Image) -> str:
        folder = os.path.join(self.captures, group)
        os.makedirs(folder, exist_ok=True)
        path = os.path.join(folder, f"{key}_{img.width}x{img.height}.png")
        img.save(path, format="PNG")
        return path

    def run_one(self, img: Image.Image, upscaler: hu.Upscaler = bicubic_upscaler) -> Image.Image:
        key = f"teste{img.width}x{img.height}"
        self.write_capture("icones", key, img)
        summary = hu.run(self.captures, self.out, upscaler, force=True,
                         warn=lambda m: None)
        self.assertEqual(summary["errors"], [])
        with Image.open(os.path.join(self.out, "icones", key + ".png")) as im:
            return im.copy()

    def test_output_dimensions_and_mode(self) -> None:
        for w, h in ((40, 32), (48, 48), (16, 9)):
            with self.subTest(size=(w, h)):
                out = self.run_one(make_capture(w, h))
                self.assertEqual(out.size, ((w + 2) * 4, (h + 2) * 4))
                self.assertEqual(out.mode, "RGBA")

    def test_mean_error_after_4x_reduction_on_opaque_texels(self) -> None:
        src = make_capture(40, 32)
        out = self.run_one(src)
        self.assertLessEqual(opaque_texel_error(src, out), 3.0)

    def test_colour_fix_keeps_mean_when_model_shifts_brightness(self) -> None:
        src = make_capture(40, 32)
        out = self.run_one(src, shifted_upscaler(20))
        self.assertLessEqual(opaque_texel_error(src, out), 3.0)

    def test_fully_transparent_area_stays_zero(self) -> None:
        w, h = 40, 40
        src = Image.new("RGBA", (w, h), (120, 60, 200, 0))
        for y in range(12, 28):
            for x in range(12, 28):
                src.putpixel((x, y), (200, 100, 50, 255))
        out = self.run_one(src)
        alpha = out.getchannel("A")
        sp = src.load()
        checked = 0
        for oy in range(alpha.height):
            for ox in range(alpha.width):
                tx, ty = ox // 4 - 1, oy // 4 - 1
                if not (0 <= tx < w and 0 <= ty < h):
                    continue
                # Every texel within 3 of (tx, ty) is transparent: result must be 0.
                far = all(sp[nx, ny][3] == 0
                          for ny in range(max(0, ty - 3), min(h, ty + 4))
                          for nx in range(max(0, tx - 3), min(w, tx + 4)))
                if far:
                    checked += 1
                    self.assertEqual(alpha.getpixel((ox, oy)), 0)
        self.assertGreater(checked, 0)

    def test_opaque_interior_stays_255(self) -> None:
        w, h = 40, 32
        src = make_capture(w, h)
        out = self.run_one(src)
        alpha = out.getchannel("A")
        checked = 0
        for oy in range(alpha.height):
            for ox in range(alpha.width):
                tx, ty = ox // 4 - 1, oy // 4 - 1
                # Texels whose 7x7 window lies inside the opaque block (4..w-5, 4..h-5).
                if 7 <= tx < w - 7 and 7 <= ty < h - 7:
                    checked += 1
                    self.assertEqual(alpha.getpixel((ox, oy)), 255)
        self.assertGreater(checked, 0)

    def test_idempotent_second_run_does_nothing(self) -> None:
        self.write_capture("icones", "a", make_capture(24, 24))
        self.write_capture("retratos", "b", make_capture(20, 16))
        first = hu.run(self.captures, self.out, bicubic_upscaler, warn=lambda m: None)
        self.assertEqual((first["processed"], first["skipped"]), (2, 0))
        before = self._hashes()
        second = hu.run(self.captures, self.out, bicubic_upscaler, warn=lambda m: None)
        self.assertEqual((second["processed"], second["skipped"]), (0, 2))
        self.assertEqual(self._hashes(), before)
        forced = hu.run(self.captures, self.out, bicubic_upscaler, force=True,
                        warn=lambda m: None)
        self.assertEqual(forced["processed"], 2)
        self.assertEqual(self._hashes(), before)

    def _hashes(self) -> dict[str, str]:
        result = {}
        for dirpath, _, names in os.walk(self.out):
            for name in names:
                path = os.path.join(dirpath, name)
                with open(path, "rb") as f:
                    result[path] = hashlib.sha256(f.read()).hexdigest()
        return result

    def test_bleed_fills_transparent_texels_from_opaque_neighbours(self) -> None:
        w, h = 8, 4
        img = Image.new("RGBA", (w, h), (0, 0, 0, 0))
        px = img.load()
        for y in range(h):
            for x in range(4):
                px[x, y] = (255, 0, 0, 255)
        rgb = hu.fill_transparent_colour(img)
        for y in range(h):
            for x in range(w):
                self.assertEqual(rgb.getpixel((x, y)), (255, 0, 0), (x, y))

    def test_bleed_leaves_opaque_colours_alone(self) -> None:
        img = Image.new("RGBA", (4, 1), (10, 20, 30, 255))
        img.putpixel((2, 0), (200, 200, 200, 0))
        rgb = hu.fill_transparent_colour(img)
        self.assertEqual(rgb.getpixel((0, 0)), (10, 20, 30))
        self.assertEqual(rgb.getpixel((2, 0)), (10, 20, 30))

    def test_pad_edge_replicates_border_and_corners(self) -> None:
        img = Image.new("L", (2, 2))
        img.putdata([1, 2, 3, 4])
        padded = hu.pad_edge(img, 2)
        self.assertEqual(padded.size, (6, 6))
        self.assertEqual(padded.getpixel((0, 0)), 1)
        self.assertEqual(padded.getpixel((5, 0)), 2)
        self.assertEqual(padded.getpixel((0, 5)), 3)
        self.assertEqual(padded.getpixel((5, 5)), 4)
        self.assertEqual(padded.getpixel((2, 1)), 1)
        self.assertEqual(padded.getpixel((3, 4)), 4)

    def test_capture_name_parses_key_with_dimensions_inside(self) -> None:
        self.write_capture("retratos", "tbp2b00_T8_256x128_cbp3f78_CT32_csm0_v0",
                           make_capture(48, 48))
        folder = os.path.join(self.captures, "retratos")
        with open(os.path.join(folder, "lixo.png"), "wb") as f:
            f.write(b"not checked by the listing")
        warnings: list[str] = []
        found = hu.list_captures(self.captures, warn=warnings.append)
        keys = {(c.key, c.w, c.h) for c in found}
        self.assertEqual(keys, {("tbp2b00_T8_256x128_cbp3f78_CT32_csm0_v0", 48, 48)})
        self.assertEqual(len(warnings), 1)

    def test_size_mismatch_between_name_and_file_is_an_error(self) -> None:
        folder = os.path.join(self.captures, "icones")
        os.makedirs(folder)
        make_capture(40, 40).save(os.path.join(folder, "x_48x48.png"), format="PNG")
        summary = hu.run(self.captures, self.out, bicubic_upscaler, warn=lambda m: None)
        self.assertEqual(summary["processed"], 0)
        self.assertEqual(len(summary["errors"]), 1)
        self.assertFalse(os.path.exists(os.path.join(self.out, "icones", "x.png")))

    def test_wrong_upscaler_output_size_is_an_error(self) -> None:
        def wrong(src: str, dst: str) -> None:
            for name in os.listdir(src):
                Image.new("RGB", (4, 4)).save(os.path.join(dst, name), format="PNG")

        self.write_capture("icones", "x", make_capture(16, 16))
        summary = hu.run(self.captures, self.out, wrong, warn=lambda m: None)
        self.assertEqual(summary["processed"], 0)
        self.assertIn("expected", summary["errors"][0][1])

    def test_upscaler_crash_reports_every_item_of_the_batch(self) -> None:
        def crash(src: str, dst: str) -> None:
            raise RuntimeError("gpu lost")

        self.write_capture("icones", "x", make_capture(16, 16))
        self.write_capture("icones", "y", make_capture(16, 16))
        summary = hu.run(self.captures, self.out, crash, warn=lambda m: None)
        self.assertEqual(summary["processed"], 0)
        self.assertEqual(len(summary["errors"]), 2)

    def test_command_uses_absolute_paths_and_model_flags(self) -> None:
        cmd = hu.build_command("bin/realesrgan-ncnn-vulkan.exe", "realesrgan-x4plus-anime",
                               "bin/models", "in", "out")
        self.assertTrue(os.path.isabs(cmd[0]))
        for flag, value in (("-i", "in"), ("-o", "out"), ("-m", "bin/models")):
            self.assertTrue(os.path.isabs(cmd[cmd.index(flag) + 1]), flag)
        self.assertEqual(cmd[cmd.index("-n") + 1], "realesrgan-x4plus-anime")
        self.assertEqual(cmd[cmd.index("-s") + 1], "4")
        self.assertEqual(cmd[cmd.index("-f") + 1], "png")

    def test_shipped_regions_file_is_valid(self) -> None:
        warnings: list[str] = []
        regions = hu.parse_regions(str(HERE / "regioes.txt"), warn=warnings.append)
        self.assertEqual(warnings, [])
        self.assertEqual(regions["retratos"], [
            hu.Region("retratos", 256, 128, 0, 0, 96, 96, 48, 48, "nearest"),
            hu.Region("retratos", 512, 512, 0, 0, 288, 288, 48, 48, "nearest", partial=True)])
        self.assertEqual(regions["icones"], [
            hu.Region("icones", 256, 256, 0, 0, 256, 256, 32, 32, "linear"),
            hu.Region("icones", 32, 32, 0, 0, 32, 32, 32, 32, "linear")])
        self.assertEqual(regions["moedas"], [
            hu.Region("moedas", 256, 256, 80, 68, 16, 40, 16, 20, "linear")])
        self.assertEqual(regions["glifos"], [
            hu.Region("glifos", 256, 256, 0, 112, 154, 48, 22, 24, "linear"),
            hu.Region("glifos", 256, 256, 0, 160, 242, 96, 22, 24, "linear")])
        self.assertEqual(regions["botoes"], [
            hu.Region("botoes", 256, 256, 0, 20, 88, 22, 22, 22, "linear")])
        self.assertEqual(regions["mapas"], [
            hu.Region("mapas", 512, 512, 0, 0, 512, 448, 512, 448, "linear", True)])
        self.assertEqual(len(regions["paineis"]), 28)
        self.assertEqual(regions["mapaicones"], [
            hu.Region("mapaicones", 128, 128, 0, 0, 40, 32, 40, 32, "nearest", True),
            hu.Region("mapaicones", 128, 128, 0, 32, 96, 96, 32, 32, "nearest", True),
            hu.Region("mapaicones", 128, 128, 0, 0, 128, 128, 128, 128, "nearest", True),
            hu.Region("mapaicones", 128, 64, 0, 0, 128, 64, 128, 64, "nearest", True),
            hu.Region("mapaicones", 512, 256, 0, 0, 512, 256, 512, 256, "linear", True)])
        self.assertEqual(regions["marcador"], [
            hu.Region("marcador", 64, 64, 0, 0, 64, 64, 32, 32, "linear", True)])
        cells = sum((r.w // r.cell_w) * (r.h // r.cell_h)
                    for grids in regions.values() for r in grids)
        # The built-in regions of the C++ loader: 282 cells, plus 36 portraits (6 x 6) and 1 icon (32 x 32).
        self.assertEqual(cells, 319)

    def test_parcial_is_an_optional_eleventh_field(self) -> None:
        data = (b"version 1\n"
                b"plain 256 256 0 0 32 32 16 16 linear\n"
                b"mark 256 256 0 0 32 32 16 16 linear parcial\n"
                b"spaced 256 256 0 0 16 16 16 16 nearest   parcial   # a comment\n"
                b"bad 256 256 0 0 16 16 16 16 linear Parcial\n"
                b"bad 256 256 0 0 16 16 16 16 linear parcial extra\n")
        warnings: list[str] = []
        regions = self.parse_bytes(data, warnings.append)
        self.assertEqual(len(warnings), 2)
        self.assertIn(":5: ", warnings[0])
        self.assertIn("the eleventh field must be parcial", warnings[0])
        self.assertIn(":6: ", warnings[1])
        self.assertIn("expected 10 or 11 fields, found 12", warnings[1])
        self.assertEqual(regions["plain"], [
            hu.Region("plain", 256, 256, 0, 0, 32, 32, 16, 16, "linear", False)])
        self.assertEqual(regions["mark"], [
            hu.Region("mark", 256, 256, 0, 0, 32, 32, 16, 16, "linear", True)])
        self.assertEqual(regions["spaced"], [
            hu.Region("spaced", 256, 256, 0, 0, 16, 16, 16, 16, "nearest", True)])

    def parse_bytes(self, data: bytes, warn: Callable[[str], None]) -> dict[str, list[hu.Region]]:
        path = os.path.join(self.root, "regioes_case.txt")
        with open(path, "wb") as f:
            f.write(data)
        return hu.parse_regions(path, warn=warn)

    def test_version_line_rules_match_the_cpp_loader(self) -> None:
        body = b"terrain 256 256 0 0 16 16 16 16 linear\n"
        accepted = {
            "spacing and a comment": b"  version   1   # ok\r\n" + body,
            "UTF-8 BOM": b"\xef\xbb\xbfversion 1\n" + body,
        }
        for label, data in accepted.items():
            with self.subTest(accepted=label):
                warnings: list[str] = []
                regions = self.parse_bytes(data, warnings.append)
                self.assertEqual(len(regions["terrain"]), 1)
                self.assertEqual(warnings, [])
        refused = {
            "version 2": b"version 2\n" + body,
            "empty file": b"",
            "no version line": body,
            "blank first line": b"\n" + b"version 1\n" + body,
        }
        for label, data in refused.items():
            with self.subTest(refused=label):
                with self.assertRaises(ValueError):
                    self.parse_bytes(data, lambda message: None)

    def test_bom_crlf_and_comments_are_accepted(self) -> None:
        data = (b"\xef\xbb\xbfversion 1\r\n# pack comment\r\n"
                b"terrain 256 256 0 0 16 16 16 16 linear # trailing\r\n\r\n")
        warnings: list[str] = []
        regions = self.parse_bytes(data, warnings.append)
        self.assertEqual(regions, {"terrain": [
            hu.Region("terrain", 256, 256, 0, 0, 16, 16, 16, 16, "linear")]})
        self.assertEqual(warnings, [])

    def test_leading_zeros_are_accepted_as_in_the_cpp_loader(self) -> None:
        warnings: list[str] = []
        regions = self.parse_bytes(
            b"version 1\nterrain 256 256 0000 0 16 16 16 16 linear\n", warnings.append)
        self.assertEqual(regions["terrain"][0].x, 0)
        self.assertEqual(warnings, [])

    def test_cells_need_not_be_multiples_of_16(self) -> None:
        data = (b"version 1\n"
                b"offset 256 256 8 8 16 16 16 16 linear\n"
                b"sizes 256 256 0 0 24 16 24 16 nearest\n"
                b"glifos 256 256 0 112 154 48 22 24 linear\n")
        warnings: list[str] = []
        regions = self.parse_bytes(data, warnings.append)
        self.assertEqual(warnings, [])
        self.assertEqual(regions, {
            "offset": [hu.Region("offset", 256, 256, 8, 8, 16, 16, 16, 16, "linear")],
            "sizes": [hu.Region("sizes", 256, 256, 0, 0, 24, 16, 24, 16, "nearest")],
            "glifos": [hu.Region("glifos", 256, 256, 0, 112, 154, 48, 22, 24, "linear")],
        })

    def test_bad_data_lines_are_skipped_with_a_warning(self) -> None:
        cases = {
            "fields": b"icones 256 256 0 0 256 256 32 32\n",
            "filter": b"icones 256 256 0 0 256 256 32 32 cubic\n",
            "outside": b"icones 256 256 224 0 256 256 32 32 linear\n",
            "cells": b"retratos 256 128 0 0 96 96 64 48 nearest\n",
            "cells of 22 x 20 in 154 x 48": b"glifos 256 256 0 112 154 48 22 20 linear\n",
            "outside, with sizes not multiples of 16": b"botoes 256 256 250 0 22 22 22 22 linear\n",
            "number":b"icones 256 x 0 0 256 256 32 32 linear\n",
            "sign": b"icones 256 256 +0 0 256 256 32 32 linear\n",
            "overflow": b"icones 256 256 4294967296 0 256 256 32 32 linear\n",
            "group": b"bad.group 256 256 0 0 256 256 32 32 linear\n",
            "zero texture": b"icones 0 256 0 0 256 256 32 32 linear\n",
            "side": b"icones 1025 256 0 0 256 256 32 32 linear\n",
            "reserved name": b"nul 256 256 0 0 256 256 32 32 linear\n",
        }
        for label, line in cases.items():
            with self.subTest(case=label):
                warnings: list[str] = []
                regions = self.parse_bytes(
                    b"version 1\n" + line + b"icones 256 256 0 0 256 256 32 32 linear\n",
                    warnings.append)
                self.assertEqual(len(warnings), 1)
                self.assertIn(":2: ", warnings[0])
                self.assertEqual(list(regions), ["icones"])
                self.assertEqual(len(regions["icones"]), 1)

    def test_regions_parser_matches_the_cpp_fixture(self) -> None:
        # The text of testParserValid in tools/gsdump/texture_pack_tests.cpp.
        text = (
            b"version 1\n"
            b"# pack for the terrain atlas\n"
            b"terrain 256 256 0 0 64 32 16 16 linear   # eight cells\n"
            b"terrain 256 256 0 32 16 16 16 16 nearest\n"
            b"\n"
            b"bad 256 256 0 0 64 32 16 16\n"
            b"bad 256 256 0 0 60 32 16 16 linear\n"
            b"bad 256 256 0 0 48 32 32 16 linear\n"
            b"bad 256 256 240 0 32 16 16 16 linear\n"
            b"bad 256 256 0 0 64 32 16 16 smooth\n"
            b"bad 256 256 -16 0 16 16 16 16 linear\n"
            b"bad 256 256 0 0 99999999999 16 16 16 linear\n"
            b"../up 256 256 0 0 16 16 16 16 linear\n"
            b"bad 256 256 0 0 0 16 16 16 linear\n"
            b"bad 256 256 0 0 16 16 16 16 linear extra\n"
            b"bad 0 256 0 0 16 16 16 16 linear\n"
        )
        warnings: list[str] = []
        regions = self.parse_bytes(text, warnings.append)
        self.assertEqual(regions, {"terrain": [
            hu.Region("terrain", 256, 256, 0, 0, 64, 32, 16, 16, "linear"),
            hu.Region("terrain", 256, 256, 0, 32, 16, 16, 16, 16, "nearest"),
        ]})
        self.assertEqual(len(warnings), 11)
        for warning, line in zip(warnings, range(6, 17)):
            self.assertIn(f":{line}: ", warning)

    def test_limits_match_the_cpp_loader(self) -> None:
        # Ported from testParserLimits in tools/gsdump/texture_pack_tests.cpp: the 1024
        # side limit, the 4096 region limit, and numbers near 2^32.
        text = (
            b"version 1\n"
            b"huge 65536 65536 0 0 65536 65536 16 16 linear\n"
            b"side 1025 16 0 0 16 16 16 16 linear\n"
            b"full 1024 1024 0 0 1024 1024 16 16 linear\n"
            b"extra 1024 1024 0 0 16 16 16 16 linear\n"
            b"near 4294967280 16 0 0 16 16 16 16 linear\n"
            b"near 1024 1024 4294967280 0 16 16 16 16 linear\n"
            b"near 1024 1024 0 0 4294967280 16 16 16 linear\n"
            b"near 1024 1024 0 0 4294967296 16 16 16 linear\n"
            b"near 1024 1024 0 0 16 16 4294967280 16 linear\n"
        )
        warnings: list[str] = []
        regions = self.parse_bytes(text, warnings.append)
        # The full 1024 x 1024 grid of 16 x 16 cells is exactly the limit; "extra" does not fit.
        cells = sum((r.w // r.cell_w) * (r.h // r.cell_h)
                    for grids in regions.values() for r in grids)
        self.assertEqual(cells, 4096)
        self.assertEqual(list(regions), ["full"])
        self.assertEqual(len(warnings), 8)
        for warning, line in zip(warnings, (2, 3, 5, 6, 7, 8, 9, 10)):
            self.assertIn(f":{line}: ", warning)
        self.assertIn("at most 1024 texels", warnings[0])
        self.assertIn("more than 4096 regions", warnings[2])

    def test_reserved_windows_names_match_the_cpp_loader(self) -> None:
        # Ported from testParserReservedGroups in tools/gsdump/texture_pack_tests.cpp.
        refused = ["CON", "nul", "Prn", "aux", "com1", "COM9", "lpt1", "LpT9"]
        accepted = ["com0", "lpt10", "com10", "conx", "console"]
        lines = b"".join(f"{name} 256 256 0 0 16 16 16 16 linear\n".encode()
                         for name in refused + accepted)
        warnings: list[str] = []
        regions = self.parse_bytes(b"version 1\n" + lines, warnings.append)
        self.assertEqual(len(warnings), len(refused))
        for warning in warnings:
            self.assertIn("reserved Windows device name", warning)
        self.assertEqual(list(regions), accepted)

    def test_model_input_is_bled_from_opaque_colour(self) -> None:
        src = Image.new("RGBA", (32, 32), (0, 0, 0, 0))
        for y in range(8, 24):
            for x in range(8, 24):
                src.putpixel((x, y), (200, 120, 40, 255))
        seen: list[Image.Image] = []
        self.run_one(src, recording_upscaler(seen))
        self.assertEqual(len(seen), 1)
        raw = seen[0].tobytes()
        self.assertEqual({tuple(raw[i:i + 3]) for i in range(0, len(raw), 3)},
                         {(200, 120, 40)})

    def test_model_input_pads_with_replicated_edges(self) -> None:
        w, h = 20, 12
        src = Image.new("RGBA", (w, h))
        for y in range(h):
            for x in range(w):
                src.putpixel((x, y), (x * 12, y * 20, (x * 7 + y * 13) % 256, 255))
        seen: list[Image.Image] = []
        self.run_one(src, recording_upscaler(seen))
        padded = seen[0]
        self.assertEqual(padded.size, (w + 2 * MARGIN, h + 2 * MARGIN))
        for py in range(padded.height):
            for px in range(padded.width):
                sx = min(max(px - MARGIN, 0), w - 1)
                sy = min(max(py - MARGIN, 0), h - 1)
                self.assertEqual(padded.getpixel((px, py)), src.getpixel((sx, sy))[:3],
                                 (px, py))

    def test_exact_model_output_comes_back_aligned_and_unchanged(self) -> None:
        rnd = random.Random(3)
        w, h = 20, 12
        src = Image.new("RGBA", (w, h))
        for y in range(h):
            for x in range(w):
                src.putpixel((x, y), (rnd.randrange(256), rnd.randrange(256),
                                      rnd.randrange(256), 255))
        out = self.run_one(src, nearest_upscaler)
        self.assertEqual(out.size, ((w + 2) * SCALE, (h + 2) * SCALE))
        mismatches = []
        for oy in range(out.height):
            for ox in range(out.width):
                # The cell's 1-texel border repeats the edge; the rest is the region.
                sx = min(max(ox // SCALE - 1, 0), w - 1)
                sy = min(max(oy // SCALE - 1, 0), h - 1)
                if out.getpixel((ox, oy)) != src.getpixel((sx, sy))[:3] + (255,):
                    mismatches.append((ox, oy))
        self.assertEqual(mismatches[:5], [])

    def test_alpha_matches_clamped_bicubic_oracle(self) -> None:
        rnd = random.Random(7)
        w, h = 24, 20
        src = Image.new("RGBA", (w, h))
        for y in range(h):
            for x in range(w):
                # Smooth colour, rough alpha: the bicubic overshoots that the clamp must cut.
                src.putpixel((x, y), (x * 255 // (w - 1), y * 255 // (h - 1), 90,
                                      rnd.choice((0, 64, 128, 200, 255))))
        expected = clamped_alpha_oracle(src)
        actual = self.run_one(src).getchannel("A")
        mismatches = [(ox, oy, actual.getpixel((ox, oy)), expected[oy][ox])
                      for oy in range(len(expected)) for ox in range(len(expected[0]))
                      if actual.getpixel((ox, oy)) != expected[oy][ox]]
        self.assertEqual(mismatches[:5], [])

    def test_uniform_partial_alpha_is_kept(self) -> None:
        out = self.run_one(Image.new("RGBA", (24, 24), (120, 200, 90, 128)))
        self.assertEqual(out.getchannel("A").getextrema(), (128, 128))

    def test_bleed_keeps_opaque_colour_next_to_transparent_black(self) -> None:
        colour = (230, 200, 60)
        src = Image.new("RGBA", (32, 32), (0, 0, 0, 0))
        for y in range(8, 24):
            for x in range(8, 24):
                src.putpixel((x, y), colour + (255,))
        out = self.run_one(src)
        errors = []
        raw = out.tobytes()
        for i in range(0, len(raw), 4):
            if raw[i + 3] >= 128:
                errors.extend(abs(c - k) for c, k in zip(raw[i:i + 3], colour))
        self.assertGreater(len(errors), 0)
        self.assertLessEqual(sum(errors) / len(errors), 3.0)

    def test_black_model_output_is_rejected_per_item(self) -> None:
        self.write_capture("icones", "a", make_capture(16, 16))
        self.write_capture("icones", "b", make_capture(16, 16))
        black = painted_upscaler(lambda rgb: Image.new("RGB", rgb.size), only_first=True)
        summary = hu.run(self.captures, self.out, black, force=True, warn=lambda m: None)
        self.assertEqual(summary["processed"], 1)
        self.assertEqual(len(summary["errors"]), 1)
        self.assertIn("colour is off", summary["errors"][0][1])
        self.assertFalse(os.path.exists(os.path.join(self.out, "icones", "a.png")))
        self.assertTrue(os.path.exists(os.path.join(self.out, "icones", "b.png")))

    def test_inverted_model_output_is_rejected(self) -> None:
        self.write_capture("icones", "a", make_capture(16, 16))
        summary = hu.run(self.captures, self.out, painted_upscaler(ImageChops.invert),
                         force=True, warn=lambda m: None)
        self.assertEqual(summary["processed"], 0)
        self.assertIn("colour is off", summary["errors"][0][1])

    def test_large_brightness_shift_is_rejected(self) -> None:
        self.write_capture("icones", "a", make_capture(40, 32))
        summary = hu.run(self.captures, self.out, shifted_upscaler(60), force=True,
                         warn=lambda m: None)
        self.assertEqual(summary["processed"], 0)
        self.assertIn("colour is off", summary["errors"][0][1])

    def test_colour_deviation_of_30_is_accepted(self) -> None:
        # A flat texel shifted by +30 has a deviation of exactly 30, under the limit of 36.
        self.assertEqual(hu.MAX_COLOUR_DEVIATION, 36.0)
        self.write_capture("icones", "a", Image.new("RGBA", (16, 16), (100, 100, 100, 255)))
        summary = hu.run(self.captures, self.out, shifted_upscaler(30), force=True,
                         warn=lambda m: None)
        self.assertEqual(summary["errors"], [])
        self.assertEqual(summary["processed"], 1)

    def test_colour_deviation_of_40_is_rejected(self) -> None:
        self.write_capture("icones", "a", Image.new("RGBA", (16, 16), (100, 100, 100, 255)))
        summary = hu.run(self.captures, self.out, shifted_upscaler(40), force=True,
                         warn=lambda m: None)
        self.assertEqual(summary["processed"], 0)
        self.assertIn("colour is off", summary["errors"][0][1])

    def test_black_output_over_alpha_253_and_128_is_rejected(self) -> None:
        # Alpha above 0 counts, not only 255: a black output over partial alpha is refused.
        black = painted_upscaler(lambda rgb: Image.new("RGB", rgb.size))
        for alpha in (253, 128):
            with self.subTest(alpha=alpha):
                name = f"preto{alpha}"
                self.write_capture("icones", name, Image.new("RGBA", (16, 16), (200, 120, 40, alpha)))
                summary = hu.run(self.captures, self.out, black, force=True, warn=lambda m: None)
                self.assertEqual(summary["processed"], 0)
                self.assertIn("colour is off", summary["errors"][0][1])
                self.assertFalse(os.path.exists(os.path.join(self.out, "icones", name + ".png")))

    def test_colour_deviation_is_weighted_by_alpha_and_ignores_zero(self) -> None:
        source = Image.new("RGB", (2, 1), (100, 100, 100))
        model = Image.new("RGB", (2, 1), (100, 100, 100))
        model.putpixel((0, 0), (130, 130, 130))  # error 30 on the first texel only
        alpha = Image.new("L", (2, 1))
        alpha.putpixel((0, 0), 255)
        alpha.putpixel((1, 0), 128)
        self.assertAlmostEqual(hu.opaque_colour_deviation(model, source, alpha),
                               30 * 255 / (255 + 128))
        # The wrong texel has alpha 0 here, so it is ignored.
        alpha = Image.new("L", (2, 1))
        alpha.putpixel((1, 0), 255)
        self.assertEqual(hu.opaque_colour_deviation(model, source, alpha), 0.0)
        self.assertEqual(hu.opaque_colour_deviation(model, source, Image.new("L", (2, 1))), 0.0)

    def test_broken_png_chunk_is_a_per_item_error(self) -> None:
        folder = os.path.join(self.captures, "icones")
        os.makedirs(folder)
        make_capture(16, 16).save(os.path.join(folder, "good_16x16.png"), format="PNG")
        # zTXt with compression method 1: Pillow raises SyntaxError when it decodes.
        with open(os.path.join(folder, "broken_16x16.png"), "wb") as f:
            f.write(png_with_chunk(16, 16, b"zTXt", b"Comment\x00\x01x"))
        summary = hu.run(self.captures, self.out, bicubic_upscaler, force=True,
                         warn=lambda m: None)
        self.assertEqual(summary["processed"], 1)
        self.assertEqual(len(summary["errors"]), 1)
        self.assertTrue(summary["errors"][0][0].endswith("broken_16x16.png"))
        self.assertTrue(os.path.exists(os.path.join(self.out, "icones", "good.png")))
        self.assertFalse(os.path.exists(os.path.join(self.out, "icones", "broken.png")))

    def test_failed_write_leaves_no_output_and_the_next_run_redoes_it(self) -> None:
        self.write_capture("icones", "x", make_capture(16, 16))
        real_save = Image.Image.save

        def broken_save(image: Image.Image, fp, *args, **kwargs):
            if str(fp).startswith(self.out):
                with open(fp, "wb") as f:
                    f.write(b"\x89PNG\r\n\x1a\ncut off")
                raise OSError("disk full")
            return real_save(image, fp, *args, **kwargs)

        final = os.path.join(self.out, "icones", "x.png")
        with mock.patch.object(Image.Image, "save", broken_save):
            summary = hu.run(self.captures, self.out, bicubic_upscaler, force=True,
                             warn=lambda m: None)
        self.assertEqual(summary["processed"], 0)
        self.assertEqual(len(summary["errors"]), 1)
        self.assertFalse(os.path.exists(final))
        summary = hu.run(self.captures, self.out, bicubic_upscaler, warn=lambda m: None)
        self.assertEqual((summary["processed"], summary["skipped"]), (1, 0))
        self.assertTrue(os.path.exists(final))

    def test_main_copies_the_region_file_into_the_package(self) -> None:
        source = os.path.join(self.root, "regioes_source.txt")
        data = b"\xef\xbb\xbfversion 1\r\nicones 256 256 0 0 256 256 32 32 linear\r\n"
        with open(source, "wb") as f:
            f.write(data)
        package = os.path.join(self.root, "pacote")
        with mock.patch.object(hu, "realesrgan_upscaler", return_value=bicubic_upscaler), \
                contextlib.redirect_stdout(io.StringIO()):
            code = hu.main([self.captures, package, "--upscaler", "realesrgan.exe",
                            "--regions", source])
        self.assertEqual(code, 0)
        with open(os.path.join(package, "regioes.txt"), "rb") as f:
            self.assertEqual(f.read(), data)

    def test_main_refuses_to_build_a_package_without_regions(self) -> None:
        package = os.path.join(self.root, "pacote")
        with mock.patch.object(hu, "realesrgan_upscaler", return_value=bicubic_upscaler), \
                contextlib.redirect_stdout(io.StringIO()) as printed:
            code = hu.main([self.captures, package, "--upscaler", "realesrgan.exe",
                            "--regions", os.path.join(self.root, "missing.txt")])
        self.assertEqual(code, 2)
        self.assertFalse(os.path.exists(package))
        self.assertIn("region file not found", printed.getvalue())

    def test_without_model_alpha_the_batch_holds_only_rgb(self) -> None:
        self.write_capture("icones", "a", make_capture(16, 16))
        self.write_capture("icones", "b", make_capture(16, 16))
        batches: list[list[str]] = []

        def upscale(src: str, dst: str) -> None:
            batches.append(sorted(os.listdir(src)))
            bicubic_upscaler(src, dst)

        summary = hu.run(self.captures, self.out, upscale, force=True, warn=lambda m: None)
        self.assertEqual(summary["errors"], [])
        self.assertEqual(batches, [["000000.png", "000001.png"]])

    def test_model_alpha_sends_grey_alpha_in_the_same_batch(self) -> None:
        self.write_capture("icones", "a", make_capture(16, 16))
        self.write_capture("icones", "b", make_capture(16, 16))
        self.write_capture("retratos", "c", make_capture(16, 16))
        batches: list[list[str]] = []
        grey: list[bool] = []

        def upscale(src: str, dst: str) -> None:
            batches.append(sorted(os.listdir(src)))
            for name in batches[-1]:
                if name.endswith("_a.png"):
                    with Image.open(os.path.join(src, name)) as im:
                        r, g, b = im.convert("RGB").split()
                    grey.append(ImageChops.difference(r, g).getbbox() is None and
                                ImageChops.difference(g, b).getbbox() is None)
            bicubic_upscaler(src, dst)

        summary = hu.run(self.captures, self.out, upscale, force=True, warn=lambda m: None,
                         model_alpha=frozenset({"icones"}))
        self.assertEqual(summary["errors"], [])
        self.assertEqual(summary["processed"], 3)
        self.assertEqual(batches, [
            ["000000.png", "000000_a.png", "000001.png", "000001_a.png"],
            ["000000.png"],
        ])
        self.assertEqual(grey, [True, True])

    def test_model_alpha_from_a_bicubic_model_gives_the_default_output(self) -> None:
        rnd = random.Random(11)
        w, h = 24, 20
        src = Image.new("RGBA", (w, h))
        for y in range(h):
            for x in range(w):
                src.putpixel((x, y), (x * 255 // (w - 1), y * 255 // (h - 1), 90,
                                      rnd.choice((0, 64, 128, 200, 255))))
        self.write_capture("icones", "a", src)
        path = os.path.join(self.out, "icones", "a.png")
        hu.run(self.captures, self.out, bicubic_upscaler, force=True, warn=lambda m: None)
        with Image.open(path) as im:
            default = im.copy()
        hu.run(self.captures, self.out, bicubic_upscaler, force=True, warn=lambda m: None,
               model_alpha=frozenset({"icones"}))
        with Image.open(path) as im:
            with_model = im.copy()
        self.assertEqual(with_model.tobytes(), default.tobytes())

    def test_model_alpha_is_clamped_to_the_local_range(self) -> None:
        # The model answers 200 for every alpha input. Where the source is transparent for
        # 3 texels around, the local 5x5 range is 0 and the answer must not show; an opaque
        # interior stays 255.
        w, h = 40, 40
        src = Image.new("RGBA", (w, h), (120, 60, 200, 0))
        for y in range(12, 28):
            for x in range(12, 28):
                src.putpixel((x, y), (200, 100, 50, 255))
        self.write_capture("icones", "a", src)

        def overshoot(src_dir: str, dst_dir: str) -> None:
            bicubic_upscaler(src_dir, dst_dir)
            for name in os.listdir(dst_dir):
                if name.endswith("_a.png"):
                    path = os.path.join(dst_dir, name)
                    with Image.open(path) as im:
                        size = im.size
                    Image.new("RGB", size, (200, 200, 200)).save(path, format="PNG")

        summary = hu.run(self.captures, self.out, overshoot, force=True, warn=lambda m: None,
                         model_alpha=frozenset({"icones"}))
        self.assertEqual(summary["errors"], [])
        with Image.open(os.path.join(self.out, "icones", "a.png")) as im:
            alpha = im.getchannel("A")
        sp = src.load()
        checked = 0
        for oy in range(alpha.height):
            for ox in range(alpha.width):
                tx, ty = ox // 4 - 1, oy // 4 - 1
                if not (0 <= tx < w and 0 <= ty < h):
                    continue
                far = all(sp[nx, ny][3] == 0
                          for ny in range(max(0, ty - 3), min(h, ty + 4))
                          for nx in range(max(0, tx - 3), min(w, tx + 4)))
                if far:
                    checked += 1
                    self.assertEqual(alpha.getpixel((ox, oy)), 0, (ox, oy))
        self.assertGreater(checked, 0)
        self.assertEqual(alpha.getpixel((0, 0)), 0)
        self.assertEqual(alpha.getpixel((84, 84)), 255)  # texel (20, 20) is opaque around

    def test_wrong_model_alpha_size_is_an_error(self) -> None:
        def short_alpha(src_dir: str, dst_dir: str) -> None:
            bicubic_upscaler(src_dir, dst_dir)
            for name in os.listdir(dst_dir):
                if name.endswith("_a.png"):
                    Image.new("RGB", (4, 4)).save(os.path.join(dst_dir, name), format="PNG")

        self.write_capture("icones", "x", make_capture(16, 16))
        summary = hu.run(self.captures, self.out, short_alpha, force=True, warn=lambda m: None,
                         model_alpha=frozenset({"icones"}))
        self.assertEqual(summary["processed"], 0)
        self.assertIn("returned alpha", summary["errors"][0][1])
        self.assertFalse(os.path.exists(os.path.join(self.out, "icones", "x.png")))

    def test_missing_model_alpha_output_is_an_error(self) -> None:
        def no_alpha(src_dir: str, dst_dir: str) -> None:
            bicubic_upscaler(src_dir, dst_dir)
            for name in os.listdir(dst_dir):
                if name.endswith("_a.png"):
                    os.remove(os.path.join(dst_dir, name))

        self.write_capture("icones", "x", make_capture(16, 16))
        summary = hu.run(self.captures, self.out, no_alpha, force=True, warn=lambda m: None,
                         model_alpha=frozenset({"icones"}))
        self.assertEqual(summary["processed"], 0)
        self.assertIn("no alpha output", summary["errors"][0][1])

    def test_main_passes_model_alpha_and_warns_about_unknown_groups(self) -> None:
        self.write_capture("icones", "a", make_capture(16, 16))
        source = os.path.join(self.root, "regioes_source.txt")
        with open(source, "wb") as f:
            f.write(b"version 1\r\nicones 256 256 0 0 256 256 32 32 linear\r\n")
        package = os.path.join(self.root, "pacote")
        batches: list[list[str]] = []

        def upscale(src: str, dst: str) -> None:
            batches.append(sorted(os.listdir(src)))
            bicubic_upscaler(src, dst)

        printed = io.StringIO()
        with mock.patch.object(hu, "realesrgan_upscaler", return_value=upscale), \
                contextlib.redirect_stdout(printed):
            code = hu.main([self.captures, package, "--upscaler", "realesrgan.exe",
                            "--regions", source, "--model-alpha", "icones",
                            "--model-alpha", "nope"])
        self.assertEqual(code, 0)
        self.assertEqual(batches, [["000000.png", "000000_a.png"]])
        self.assertIn("--model-alpha group 'nope' has no entry", printed.getvalue())
        self.assertTrue(os.path.exists(os.path.join(package, "icones", "a.png")))


def scratch_tmp(prefix: str) -> tempfile.TemporaryDirectory:
    """A temporary folder under HDTEX_TEST_TMP when that variable is set, else the system temp."""
    return tempfile.TemporaryDirectory(prefix=prefix, dir=os.environ.get("HDTEX_TEST_TMP") or None)


def files(folder: str) -> list[str]:
    """Names of the files in folder, sorted; [] when the folder does not exist."""
    if not os.path.isdir(folder):
        return []
    return sorted(n for n in os.listdir(folder) if os.path.isfile(os.path.join(folder, n)))


def digests(folder: str) -> dict[str, str]:
    result = {}
    for name in files(folder):
        with open(os.path.join(folder, name), "rb") as f:
            result[name] = hashlib.sha256(f.read()).hexdigest()
    return result


def capture_file(captures: str, group: str, key: str, img: Image.Image) -> str:
    folder = os.path.join(captures, group)
    os.makedirs(folder, exist_ok=True)
    path = os.path.join(folder, f"{key}_{img.width}x{img.height}.png")
    img.save(path, format="PNG")
    return path


# A stand-in for realesrgan-ncnn-vulkan: 4x bicubic, one output per input PNG. Its behaviour
# comes from environment variables set by RealesrganRunnerTests.fake_env.
FAKE_REALESRGAN = r'''
import os
import sys
import time

from PIL import Image

args = sys.argv[1:]
src = args[args.index("-i") + 1]
dst = args[args.index("-o") + 1]
tile = args[args.index("-t") + 1] if "-t" in args else ""
log = os.environ.get("FAKE_LOG", "")
if log:
    with open(log, "a", encoding="utf-8") as f:
        f.write(" ".join(args) + "\n")
pidfile = os.environ.get("FAKE_PIDFILE", "")
if pidfile:  # this stand-in's own pid, for a test that kills the process that started it
    with open(pidfile + ".tmp", "w", encoding="utf-8") as f:
        f.write(str(os.getpid()))
    os.replace(pidfile + ".tmp", pidfile)
failing = bool(tile) and tile in os.environ.get("FAKE_FAIL_TILES", "").split(",")
slow = float(os.environ.get("FAKE_SLOW", "0"))
hang = os.environ.get("FAKE_HANG", "0") == "1"
names = sorted(n for n in os.listdir(src) if n.endswith(".png"))
for i, name in enumerate(names):
    if failing and i >= len(names) // 2:
        break
    with Image.open(os.path.join(src, name)) as im:
        rgb = im.convert("RGB")
    big = rgb.resize((rgb.width * 4, rgb.height * 4), Image.Resampling.BICUBIC)
    big.save(os.path.join(dst, name), format="PNG")
    if hang and i == 0:
        time.sleep(60)
    time.sleep(slow)
if failing:
    if os.environ.get("FAKE_FAIL_STYLE") == "exit":
        sys.stderr.write("fake: out of memory\n")
        sys.exit(3)
    sys.stderr.write("[0 Fake GPU] vkAllocateMemory failed -2\n")
done = os.environ.get("FAKE_DONE", "")
if done:
    with open(done, "w", encoding="utf-8") as f:
        f.write("done")
'''


def make_fake_realesrgan(root: str) -> tuple[str, str]:
    """Write the stand-in executable and an empty models folder under root: (exe, models)."""
    script = os.path.join(root, "fake_realesrgan.py")
    with open(script, "w", encoding="utf-8", newline="\n") as f:
        f.write(FAKE_REALESRGAN)
    models = os.path.join(root, "models")
    os.makedirs(models, exist_ok=True)
    if os.name == "nt":
        exe = os.path.join(root, "realesrgan-ncnn-vulkan.cmd")
        with open(exe, "w", encoding="ascii", newline="\r\n") as f:
            f.write(f'@echo off\n"{sys.executable}" -I "{script}" %*\n')
    else:
        exe = os.path.join(root, "realesrgan-ncnn-vulkan")
        with open(exe, "w", encoding="utf-8", newline="\n") as f:
            f.write(f"#!{sys.executable}\n" + FAKE_REALESRGAN)
        os.chmod(exe, 0o755)
    return exe, models


class CommandAndFailureTests(unittest.TestCase):
    def test_bare_command_line_is_unchanged_without_a_profile(self) -> None:
        cmd = hu.build_command("bin/realesrgan-ncnn-vulkan.exe", "realesrgan-x4plus-anime",
                               "bin/models", "in", "out")
        self.assertEqual(cmd, [os.path.abspath("bin/realesrgan-ncnn-vulkan.exe"),
                               "-i", os.path.abspath("in"), "-o", os.path.abspath("out"),
                               "-n", "realesrgan-x4plus-anime", "-s", "4", "-f", "png",
                               "-m", os.path.abspath("bin/models")])
        main = hu.build_command("x.exe", "m", "md", "in", "out", hu.MAIN_PROFILE)
        self.assertEqual(main[-4:], ["-t", "200", "-j", "1:1:1"])
        reserve = hu.build_command("x.exe", "m", "md", "in", "out", hu.RESERVE_PROFILE)
        self.assertEqual(reserve[-4:], ["-t", "128", "-j", "1:1:1"])

    def test_scale_and_models_folder_are_optional(self) -> None:
        exe = os.path.join("bin", "realesrgan-ncnn-vulkan.exe")
        default = hu.build_command(exe, "m", "md", "in", "out")
        self.assertEqual(default, hu.build_command(exe, "m", "md", "in", "out", None, 4))
        self.assertEqual(default[default.index("-s") + 1], "4")
        scaled = hu.build_command(exe, "m", "md", "in", "out", None, 2)
        self.assertEqual(scaled[scaled.index("-s") + 1], "2")
        expected = list(default)
        expected[expected.index("-s") + 1] = "2"
        self.assertEqual(scaled, expected)
        no_folder = hu.build_command(exe, "m", None, "in", "out")
        self.assertEqual(no_folder[no_folder.index("-m") + 1],
                         os.path.join(os.path.dirname(os.path.abspath(exe)), "models"))
        with self.assertRaises(ValueError):
            hu.build_command(exe, "m", "md", "in", "out", scale=0)

    def test_failure_lines_are_recognised(self) -> None:
        self.assertIsNotNone(hu.FAILURE_RE.search("[0 GPU] vkAllocateMemory failed -2"))
        self.assertIsNone(hu.FAILURE_RE.search("loaded model realesrgan-x4plus-anime"))

    def test_refused_attempt_is_cleared_before_the_fallback(self) -> None:
        # The refused attempt writes every output and then fails: none of them may stay,
        # and the fallback must start from an empty output folder.
        root = scratch_tmp("hdtex_roll_")
        self.addCleanup(root.cleanup)
        captures = os.path.join(root.name, "captura")
        for key in ("a", "b", "c"):
            capture_file(captures, "icones", key, make_capture(16, 16))
        seen_by_fallback: list[list[str]] = []

        def refused(src: str, dst: str) -> None:
            bicubic_upscaler(src, dst)
            raise hu.UpscaleFailed("vkAllocateMemory failed -2")

        def fallback(src: str, dst: str) -> None:
            seen_by_fallback.append(sorted(os.listdir(dst)))
            bicubic_upscaler(src, dst)

        out = os.path.join(root.name, "saida")
        summary = hu.run(captures, out, refused, fallback=fallback,
                         work=os.path.join(root.name, "work"), warn=lambda m: None)
        self.assertEqual(summary["errors"], [])
        self.assertEqual(summary["processed"], 3)
        self.assertEqual(seen_by_fallback, [[]])
        self.assertEqual(files(os.path.join(out, "icones")), ["a.png", "b.png", "c.png"])

    def test_refusal_that_sets_cancel_first_keeps_nothing(self) -> None:
        # Env.upscaler calls abort (which sets cancel) on the upscaler's thread before the
        # refusal reaches the thread that runs the batch. The batch may see cancel while it
        # writes outputs or while it waits: the refused outputs must be removed in both cases.
        for seen_while, after in (("writing", 1), ("waiting", 3)):
            with self.subTest(seen_while=seen_while):
                root = scratch_tmp("hdtex_abort_")
                self.addCleanup(root.cleanup)
                captures = os.path.join(root.name, "captura")
                for key in ("a", "b", "c"):
                    capture_file(captures, "icones", key, make_capture(16, 16))
                out = os.path.join(root.name, "saida")
                cancel, written = threading.Event(), threading.Event()
                before: list[str] = []

                def refused(src: str, dst: str) -> None:
                    bicubic_upscaler(src, dst)
                    written.wait(10)
                    cancel.set()
                    time.sleep(5 * hu.POLL_SECONDS)  # abort() is still at work
                    raise hu.UpscaleFailed("vkAllocateMemory failed -2")

                def progress(stage: str, done: int, total: int) -> None:
                    if stage == "upscale" and done == after:
                        before.extend(files(os.path.join(out, "icones")))
                        written.set()
                        if seen_while == "writing":
                            cancel.wait(10)

                with self.assertRaises(hu.Cancelled):
                    hu.run(captures, out, refused, work=os.path.join(root.name, "work"),
                           warn=lambda m: None, progress=progress, cancel=cancel)
                self.assertTrue(before)  # outputs were there when the attempt was refused
                self.assertEqual(files(os.path.join(out, "icones")), [])


class RealesrganRunnerTests(unittest.TestCase):
    """The realesrgan runner, driven by the stand-in executable: no GPU and no model needed."""

    def setUp(self) -> None:
        self._tmp = scratch_tmp("hdtex_t03_")
        self.root = self._tmp.name
        self.captures = os.path.join(self.root, "captura")
        self.out = os.path.join(self.root, "saida")
        self.work = os.path.join(self.root, "work")
        self.log = os.path.join(self.root, "argv.log")
        self.cancel = threading.Event()
        self.exe, self.models = make_fake_realesrgan(self.root)
        for key in ("a", "b", "c"):
            capture_file(self.captures, "icones", key, make_capture(16, 16))

    def tearDown(self) -> None:
        self._tmp.cleanup()

    @contextlib.contextmanager
    def fake_env(self, **values: str):
        env = {"FAKE_LOG": self.log, "FAKE_FAIL_TILES": "", "FAKE_FAIL_STYLE": "marker",
               "FAKE_SLOW": "0", "FAKE_HANG": "0", "FAKE_DONE": ""}
        env.update(values)
        with mock.patch.dict(os.environ, env):
            yield

    def main_upscaler(self) -> hu.Upscaler:
        return hu.realesrgan_upscaler(self.exe, models_dir=self.models,
                                      profile=hu.MAIN_PROFILE, cancel=self.cancel)

    def reserve_upscaler(self) -> hu.Upscaler:
        return hu.realesrgan_upscaler(self.exe, models_dir=self.models,
                                      profile=hu.RESERVE_PROFILE, cancel=self.cancel)

    def run_batch(self, upscaler: hu.Upscaler, fallback: hu.Upscaler | None = None,
                  out: str | None = None, **kwargs) -> dict:
        return hu.run(self.captures, out or self.out, upscaler, fallback=fallback,
                      work=self.work, cancel=self.cancel, warn=lambda m: None, **kwargs)

    def reference(self) -> dict[str, str]:
        """Digests of the plain bicubic outputs, the same maths as the stand-in."""
        out = os.path.join(self.root, "reference")
        hu.run(self.captures, out, bicubic_upscaler, warn=lambda m: None)
        return digests(os.path.join(out, "icones"))

    def test_scale_reaches_the_realesrgan_command_line(self) -> None:
        # _run_once is replaced: only the command the runner would start is checked.
        with mock.patch.object(hu, "_run_once", return_value=None) as run_once:
            upscale = hu.realesrgan_upscaler(self.exe, models_dir=self.models, scale=2)
            upscale("src", "dst")
        cmd = run_once.call_args.args[0]
        self.assertEqual(cmd[cmd.index("-s") + 1], "2")

    def test_refused_run_is_redone_with_the_reserve_profile(self) -> None:
        expected = self.reference()
        for style in ("marker", "exit"):
            with self.subTest(style=style):
                out = os.path.join(self.root, f"saida_{style}")
                if os.path.exists(self.log):
                    os.remove(self.log)
                with self.fake_env(FAKE_FAIL_TILES="200", FAKE_FAIL_STYLE=style, FAKE_SLOW="0.5"):
                    summary = self.run_batch(self.main_upscaler(), self.reserve_upscaler(), out=out)
                self.assertEqual(summary["errors"], [])
                self.assertEqual(summary["processed"], 3)
                self.assertEqual(digests(os.path.join(out, "icones")), expected)
                with open(self.log, encoding="utf-8") as f:
                    runs = f.read().splitlines()
                self.assertEqual(len(runs), 2)
                self.assertTrue(runs[0].endswith("-t 200 -j 1:1:1"), runs[0])
                self.assertTrue(runs[1].endswith("-t 128 -j 1:1:1"), runs[1])

    def test_when_both_profiles_are_refused_nothing_of_the_batch_is_kept(self) -> None:
        out = os.path.join(self.root, "saida_both")
        with self.fake_env(FAKE_FAIL_TILES="200,128", FAKE_SLOW="0.5"):
            summary = self.run_batch(self.main_upscaler(), self.reserve_upscaler(), out=out)
        self.assertEqual(summary["processed"], 0)
        self.assertEqual(len(summary["errors"]), 3)
        self.assertTrue(all("vkAllocateMemory failed" in m for _, m in summary["errors"]))
        self.assertEqual(files(os.path.join(out, "icones")), [])

    def test_without_a_fallback_a_refused_run_is_an_error(self) -> None:
        out = os.path.join(self.root, "saida_single")
        with self.fake_env(FAKE_FAIL_TILES="200"):
            summary = self.run_batch(self.main_upscaler(), out=out)
        self.assertEqual(summary["processed"], 0)
        self.assertEqual(len(summary["errors"]), 3)
        self.assertIn("vkAllocateMemory failed", summary["errors"][0][1])
        self.assertEqual(files(os.path.join(out, "icones")), [])

    def test_cancel_stops_the_process_and_keeps_what_was_written(self) -> None:
        out = os.path.join(self.root, "saida_cancel")
        started = time.monotonic()

        def stop_after_first(stage: str, done: int, total: int) -> None:
            if stage == "upscale" and done == 1:
                self.cancel.set()

        with self.fake_env(FAKE_HANG="1"):
            with self.assertRaises(hu.Cancelled):
                self.run_batch(self.main_upscaler(), out=out, progress=stop_after_first)
        self.assertLess(time.monotonic() - started, 30)  # the stand-in sleeps 60 s if not stopped
        self.assertEqual(files(os.path.join(out, "icones")), ["a.png"])
        self.assertEqual(os.listdir(self.work), [])  # the batch folder is removed

    def test_outputs_are_written_while_the_upscaler_still_runs(self) -> None:
        out = os.path.join(self.root, "saida_live")
        done_flag = os.path.join(self.root, "done.flag")
        seen: list[tuple[int, bool]] = []

        def watch(stage: str, done: int, total: int) -> None:
            if stage == "upscale":
                seen.append((done, os.path.exists(done_flag)))

        with self.fake_env(FAKE_SLOW="0.5", FAKE_DONE=done_flag):
            summary = self.run_batch(self.main_upscaler(), out=out, progress=watch)
        self.assertEqual(summary["processed"], 3)
        self.assertEqual([done for done, _ in seen], [1, 2, 3])
        self.assertFalse(seen[0][1])  # the first output was written before the upscaler ended

    def test_batch_folders_stay_in_the_work_folder(self) -> None:
        with self.fake_env(), mock.patch.object(
                tempfile, "gettempdir", side_effect=AssertionError("system temp used")):
            summary = self.run_batch(self.main_upscaler(), out=self.out)
        self.assertEqual(summary["errors"], [])
        self.assertEqual(os.listdir(self.work), [])

    def test_process_gets_null_stdin_and_no_window(self) -> None:
        with self.fake_env(), mock.patch("subprocess.Popen", wraps=subprocess.Popen) as popen:
            self.run_batch(self.main_upscaler(), out=self.out)
        self.assertEqual(popen.call_count, 1)
        cmd = popen.call_args.args[0]
        self.assertEqual(cmd[cmd.index("-t"):], ["-t", "200", "-j", "1:1:1"])
        self.assertIs(popen.call_args.kwargs["stdin"], subprocess.DEVNULL)
        if os.name == "nt":
            flags = popen.call_args.kwargs["creationflags"]
            self.assertTrue(flags & subprocess.CREATE_NO_WINDOW)
            self.assertTrue(flags & subprocess.BELOW_NORMAL_PRIORITY_CLASS)

    def test_progress_counts_every_capture_once(self) -> None:
        # A capture whose name does not match its size fails in prepare; it still counts.
        make_capture(16, 16).save(os.path.join(self.captures, "icones", "bad_20x20.png"),
                                  format="PNG")
        events: list[tuple[str, int, int]] = []
        with self.fake_env():
            summary = self.run_batch(self.main_upscaler(), out=self.out,
                                     progress=lambda s, d, t: events.append((s, d, t)))
        self.assertEqual(summary["processed"], 3)
        self.assertEqual(len(summary["errors"]), 1)
        self.assertEqual([e for e in events if e[0] == "prepare"],
                         [("prepare", i, 4) for i in range(1, 5)])
        self.assertEqual([e for e in events if e[0] == "upscale"][-1], ("upscale", 4, 4))
        self.assertEqual(files(os.path.join(self.out, "icones")), ["a.png", "b.png", "c.png"])


def process_alive(pid: int) -> bool:
    """Windows: True while the process runs. A pid that cannot be opened has ended."""
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.OpenProcess.argtypes = [ctypes.c_ulong, ctypes.c_int, ctypes.c_ulong]
    kernel.OpenProcess.restype = ctypes.c_void_p
    kernel.WaitForSingleObject.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
    kernel.WaitForSingleObject.restype = ctypes.c_ulong
    kernel.CloseHandle.argtypes = [ctypes.c_void_p]
    synchronize, query_limited, wait_timeout = 0x00100000, 0x1000, 0x102
    handle = kernel.OpenProcess(synchronize | query_limited, 0, pid)
    if not handle:
        return False
    try:
        return kernel.WaitForSingleObject(handle, 0) == wait_timeout
    finally:
        kernel.CloseHandle(handle)


class KillWithParentTests(unittest.TestCase):
    """The upscaler is held in a Job Object, so it ends with the process that started it."""

    def test_a_refused_job_is_not_an_error(self) -> None:
        proc = subprocess.Popen([sys.executable, "-I", "-c", "import time; time.sleep(30)"],
                                stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL)
        try:
            with mock.patch.object(hu._KillWithParent, "_join_job", side_effect=OSError("refused")):
                self.assertIsNone(hu._KillWithParent.attach(proc))
        finally:
            proc.kill()
            proc.wait()

    @unittest.skipUnless(os.name == "nt", "the Job Object is a Windows feature")
    def test_closing_the_job_ends_the_process_in_it(self) -> None:
        proc = subprocess.Popen([sys.executable, "-I", "-c", "import time; time.sleep(60)"],
                                stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL)
        try:
            guard = hu._KillWithParent.attach(proc)
            self.assertIsNotNone(guard)
            guard.close()
            self.assertIsNotNone(proc.wait(timeout=20))  # ended by the job, not by its own sleep
        finally:
            proc.kill()
            proc.wait()

    @unittest.skipUnless(os.name == "nt", "the Job Object is a Windows feature")
    def test_killing_the_python_process_kills_the_upscaler(self) -> None:
        tmp = scratch_tmp("hdtex_job_")
        self.addCleanup(tmp.cleanup)
        root = tmp.name
        exe, models = make_fake_realesrgan(root)
        src, dst = os.path.join(root, "in"), os.path.join(root, "out")
        os.makedirs(src)
        os.makedirs(dst)
        make_capture(16, 16).save(os.path.join(src, "000000.png"), format="PNG")
        script = os.path.join(root, "parent.py")
        with open(script, "w", encoding="utf-8") as f:
            f.write(f"import sys\nsys.path.insert(0, {str(HERE)!r})\nimport hdtex_upscale as hu\n"
                    f"hu.realesrgan_upscaler({exe!r}, models_dir={models!r})({src!r}, {dst!r})\n")
        pidfile = os.path.join(root, "upscaler.pid")
        # The stand-in writes its first output, then sleeps 60 s: it is still running when we kill.
        env = dict(os.environ, FAKE_PIDFILE=pidfile, FAKE_HANG="1", FAKE_LOG="", FAKE_DONE="")
        parent = subprocess.Popen([sys.executable, "-I", "-B", script], env=env,
                                  stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                  stderr=subprocess.DEVNULL)
        child = None
        try:
            deadline = time.monotonic() + 60
            while child is None and time.monotonic() < deadline:
                if os.path.exists(pidfile):
                    with open(pidfile, encoding="utf-8") as f:
                        child = int(f.read())
                time.sleep(0.1)
            self.assertIsNotNone(child, "the stand-in upscaler never started")
            self.assertTrue(process_alive(child))
            parent.kill()  # TerminateProcess: no finally clause runs in the parent
            parent.wait(timeout=30)
            deadline = time.monotonic() + 20
            while process_alive(child) and time.monotonic() < deadline:
                time.sleep(0.2)
            self.assertFalse(process_alive(child), "the upscaler outlived the process that started it")
        finally:
            if parent.poll() is None:
                parent.kill()
                parent.wait()
            if child is not None and process_alive(child):
                subprocess.run(["taskkill", "/F", "/T", "/PID", str(child)], capture_output=True,
                               stdin=subprocess.DEVNULL, check=False)


if __name__ == "__main__":
    unittest.main()
