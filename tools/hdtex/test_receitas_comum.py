"""Tests for receitas_comum: the recipe mark (Env.save and Env.done), the save retries, Env.upscaler,
and the recipe=<n> line of status.txt. Synthetic PNGs only; no game data and no GPU are needed.
"""

from __future__ import annotations

import os
import struct
import sys
import tempfile
import unittest
import zlib
from pathlib import Path
from unittest import mock

from PIL import Image
from PIL.PngImagePlugin import PngInfo

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import hdtex_upscale as hu  # noqa: E402
import receitas_comum as rc  # noqa: E402
import trabalho as tb  # noqa: E402

GB = 1024 ** 3
ICONE = {"grupo": "icones", "chave": "a1"}
RETRATO = {"grupo": "retratos", "chave": "b2"}
SYSCMD2 = {"grupo": "paineis", "chave": "cb8874eb4e6866c8"}
MAPA = {"grupo": "mapas", "chave": "m1"}


def chunks(data: bytes) -> list[tuple[bytes, bytes]]:
    """(type, body) of each chunk of a PNG. Raises AssertionError on a bad signature or CRC."""
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise AssertionError("bad PNG signature")
    found = []
    pos = 8
    while pos < len(data):
        (length,) = struct.unpack(">I", data[pos:pos + 4])
        kind = data[pos + 4:pos + 8]
        body = data[pos + 8:pos + 8 + length]
        (crc,) = struct.unpack(">I", data[pos + 8 + length:pos + 12 + length])
        if zlib.crc32(kind + body) & 0xFFFFFFFF != crc:
            raise AssertionError(f"bad CRC in chunk {kind!r}")
        found.append((kind, body))
        pos += 12 + length
    return found


class EnvSaveTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory(ignore_cleanup_errors=True)
        self.addCleanup(self.tmp.cleanup)
        base = Path(self.tmp.name)
        self.env = rc.Env(game=base / "jogo", out=base / "out", work=base / "work",
                          upscaler_exe=base / "x.exe", models=base / "models")

    def write_plain(self, item: dict, colour=(1, 2, 3, 255), info: PngInfo | None = None) -> Path:
        """A finished PNG written without Env.save; info adds text chunks to it."""
        path = self.env.path(item)
        path.parent.mkdir(parents=True, exist_ok=True)
        Image.new("RGBA", (4, 4), colour).save(path, format="PNG", pnginfo=info)
        return path

    def test_save_writes_the_mark_and_a_valid_png(self) -> None:
        self.env.save(MAPA, Image.new("RGBA", (3, 2), (9, 8, 7, 255)))
        data = self.env.path(MAPA).read_bytes()
        found = chunks(data)
        self.assertEqual(found[-1][0], b"IEND")
        self.assertIn((b"tEXt", b"hdtex-receita\x002"), found)
        self.assertTrue(data.endswith(rc._PNG_END))
        with Image.open(self.env.path(MAPA)) as im:
            self.assertEqual(im.size, (3, 2))
            self.assertEqual(im.getpixel((0, 0)), (9, 8, 7, 255))

    def test_marked_items_need_the_mark_to_be_done(self) -> None:
        for item in (ICONE, RETRATO, SYSCMD2):
            with self.subTest(item=item):
                self.write_plain(item)
                self.assertFalse(self.env.done(item))
                self.env.save(item, Image.new("RGBA", (4, 4), (5, 5, 5, 255)))
                self.assertTrue(self.env.done(item))

    def test_other_items_keep_the_iend_rule(self) -> None:
        self.write_plain(MAPA)
        self.assertTrue(self.env.done(MAPA))
        self.write_plain({"grupo": "paineis", "chave": "outra"})
        self.assertTrue(self.env.done({"grupo": "paineis", "chave": "outra"}))

    def test_missing_or_truncated_files_are_not_done(self) -> None:
        self.assertFalse(self.env.done(MAPA))
        self.env.save(MAPA, Image.new("RGBA", (4, 4)))
        self.env.save(ICONE, Image.new("RGBA", (4, 4)))
        for item in (MAPA, ICONE):
            path = self.env.path(item)
            path.write_bytes(path.read_bytes()[:-12])
            self.assertFalse(self.env.done(item), item)
        self.env.path(ICONE).write_bytes(b"abc")
        self.assertFalse(self.env.done(ICONE))

    def test_a_mark_with_another_value_or_keyword_does_not_count(self) -> None:
        wrong_value = PngInfo()
        wrong_value.add_text("hdtex-receita", "1")
        self.write_plain(ICONE, info=wrong_value)
        self.assertFalse(self.env.done(ICONE))
        other_key = PngInfo()
        other_key.add_text("outra-marca", "2")
        self.write_plain(RETRATO, info=other_key)
        self.assertFalse(self.env.done(RETRATO))

    def test_save_replaces_an_existing_file(self) -> None:
        self.write_plain(MAPA, colour=(10, 10, 10, 255))
        self.env.save(MAPA, Image.new("RGBA", (4, 4), (200, 100, 50, 255)))
        with Image.open(self.env.path(MAPA)) as im:
            self.assertEqual(im.getpixel((1, 1)), (200, 100, 50, 255))

    def test_save_retries_while_the_target_is_held(self) -> None:
        real_replace = os.replace
        calls: list[int] = []

        def held_twice(source, target):
            calls.append(1)
            if len(calls) <= 2:
                raise PermissionError(13, "held open by another program")
            return real_replace(source, target)

        with mock.patch.object(rc.os, "replace", side_effect=held_twice), \
                mock.patch.object(rc.time, "sleep") as sleep:
            self.env.save(MAPA, Image.new("RGBA", (4, 4)))
        self.assertEqual(len(calls), 3)
        self.assertEqual(sleep.call_count, 2)
        self.assertTrue(self.env.done(MAPA))

    def test_save_gives_up_after_the_last_try(self) -> None:
        calls: list[int] = []

        def always_held(source, target):
            calls.append(1)
            raise PermissionError(13, "held open by another program")

        with mock.patch.object(rc.os, "replace", side_effect=always_held), \
                mock.patch.object(rc.time, "sleep"):
            with self.assertRaises(PermissionError):
                self.env.save(MAPA, Image.new("RGBA", (4, 4)))
        self.assertEqual(len(calls), rc.SAVE_TRIES)


class RecipeConstantTests(unittest.TestCase):
    def test_recipe_number_and_the_items_that_need_the_mark(self) -> None:
        self.assertEqual(rc.RECEITA_MARCA, 2)
        self.assertEqual(rc.RECEITA_PACOTE, 3)
        self.assertTrue(rc.needs_mark(ICONE))
        self.assertTrue(rc.needs_mark(RETRATO))
        self.assertTrue(rc.needs_mark(SYSCMD2))
        self.assertFalse(rc.needs_mark(MAPA))

    def test_status_repeats_the_recipe(self) -> None:
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
            trab = tb.Trabalho(Path(tmp) / "pacote", 7, free_space=lambda path: GB, clock=lambda: 0.0)
            self.assertIn("recipe=3", trab.render(0.0).splitlines())


class EnvUpscalerTests(unittest.TestCase):
    def test_upscaler_passes_scale_and_models_on(self) -> None:
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
            base = Path(tmp)
            env = rc.Env(game=base, out=base / "out", work=base / "work",
                         upscaler_exe=base / "x.exe", models=base / "models")
            with mock.patch.object(hu, "realesrgan_upscaler", return_value=None) as fake:
                env.upscaler("m1")
                fake.assert_called_once_with(env.upscaler_exe, "m1", env.models,
                                             profile=hu.MAIN_PROFILE, cancel=env.cancel, scale=hu.FACTOR)
                fake.reset_mock()
                alternativa = base / "alt"
                env.upscaler("m2", hu.RESERVE_PROFILE, scale=2, models=alternativa)
                fake.assert_called_once_with(env.upscaler_exe, "m2", alternativa,
                                             profile=hu.RESERVE_PROFILE, cancel=env.cancel, scale=2)


if __name__ == "__main__":
    unittest.main()
