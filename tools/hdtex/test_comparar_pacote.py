"""Tests for comparar_pacote. Synthetic images only; no game data is used."""

from __future__ import annotations

import contextlib
import io
import json
import sys
import tempfile
import unittest
from pathlib import Path

from PIL import Image

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import comparar_pacote as cp  # noqa: E402
import gerar_pacote as gp  # noqa: E402

FLAT = (100, 100, 100, 255)


def flat(size: tuple[int, int], colour: tuple[int, int, int, int]) -> list[tuple[int, int, int, int]]:
    return [colour] * (size[0] * size[1])


def write_package(root: Path, images: dict[str, tuple[tuple[int, int], list]],
                  regions: bytes | None = b"version 1\n") -> Path:
    """Writes <root>/<grupo>/<chave>.png for each key 'grupo/chave' with its pixels, plus regioes.txt."""
    for key, (size, pixels) in images.items():
        group, name = key.split("/")
        (root / group).mkdir(parents=True, exist_ok=True)
        image = Image.new("RGBA", size)
        image.putdata(pixels)
        image.save(root / group / f"{name}.png")
    if regions is not None:
        (root / "regioes.txt").write_bytes(regions)
    return root


class CompareTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(ignore_cleanup_errors=True)
        self.root = Path(self._tmp.name)
        self.approved = self.root / "aprovado"
        self.generated = self.root / "gerado"

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def compare(self, excluded: frozenset[str] = frozenset()) -> cp.Report:
        return cp.compare(self.generated, self.approved, excluded)

    def test_identical_packages_are_equal(self) -> None:
        images = {"icones/a1": ((4, 4), flat((4, 4), FLAT)), "mapas/b2": ((4, 4), flat((4, 4), (9, 8, 7, 0)))}
        write_package(self.approved, images)
        write_package(self.generated, images)
        report = self.compare()
        self.assertTrue(report.ok)
        self.assertEqual(report.compared, 2)
        self.assertEqual(sorted(report.groups), ["icones", "mapas"])
        self.assertEqual(report.groups["icones"][0].rgb_mean, 0.0)

    def test_a_deliberate_change_is_an_exception(self) -> None:
        write_package(self.approved, {"icones/a1": ((4, 4), flat((4, 4), FLAT))})
        write_package(self.generated, {"icones/a1": ((4, 4), flat((4, 4), (130, 100, 100, 255)))})
        report = self.compare()
        self.assertFalse(report.ok)
        self.assertEqual([key for key, _found, _reason in report.exceptions], ["icones/a1"])
        self.assertIn("RGB mean", report.exceptions[0][2])

    def test_a_changed_alpha_is_an_exception(self) -> None:
        write_package(self.approved, {"icones/a1": ((4, 4), flat((4, 4), FLAT))})
        write_package(self.generated, {"icones/a1": ((4, 4), flat((4, 4), (100, 100, 100, 254)))})
        report = self.compare()
        self.assertEqual(len(report.exceptions), 1)
        self.assertIn("alpha mean", report.exceptions[0][2])

    def test_rgb_limit_of_one_is_inclusive(self) -> None:
        plus_one = [(101, 101, 101, 255)] * 16
        write_package(self.approved, {"icones/a1": ((4, 4), flat((4, 4), FLAT))})
        write_package(self.generated, {"icones/a1": ((4, 4), plus_one)})
        self.assertTrue(self.compare().ok)  # mean 1.0 is within the limit

        plus_two = [(102, 102, 102, 255)] * 16
        write_package(self.generated, {"icones/a1": ((4, 4), plus_two)})
        self.assertFalse(self.compare().ok)  # mean 2.0 is above it

    def test_alpha_limit_of_half_is_inclusive(self) -> None:
        half = [(100, 100, 100, 254)] * 8 + [FLAT] * 8  # alpha mean 0.5
        write_package(self.approved, {"icones/a1": ((4, 4), flat((4, 4), FLAT))})
        write_package(self.generated, {"icones/a1": ((4, 4), half)})
        self.assertTrue(self.compare().ok)

        most = [(100, 100, 100, 254)] * 9 + [FLAT] * 7  # alpha mean 0.5625
        write_package(self.generated, {"icones/a1": ((4, 4), most)})
        self.assertFalse(self.compare().ok)

    def test_missing_extra_size_and_regions_are_reported(self) -> None:
        write_package(self.approved, {"icones/a1": ((4, 4), flat((4, 4), FLAT)),
                                      "icones/a2": ((4, 4), flat((4, 4), FLAT)),
                                      "mapas/b1": ((4, 4), flat((4, 4), FLAT))})
        write_package(self.generated, {"icones/a1": ((4, 4), flat((4, 4), FLAT)),
                                       "icones/a3": ((4, 4), flat((4, 4), FLAT)),
                                       "mapas/b1": ((8, 8), flat((8, 8), FLAT))}, regions=None)
        report = self.compare()
        self.assertEqual(report.missing, ["icones/a2"])
        self.assertEqual(report.extra, ["icones/a3"])
        self.assertEqual(len(report.sizes), 1)
        self.assertTrue(report.regions_differ)
        self.assertFalse(report.ok)

    def test_excluded_images_are_not_expected(self) -> None:
        write_package(self.approved, {"icones/a1": ((4, 4), flat((4, 4), FLAT)),
                                      "paineis/sepia": ((4, 4), flat((4, 4), FLAT))})
        write_package(self.generated, {"icones/a1": ((4, 4), flat((4, 4), FLAT))})
        self.assertFalse(self.compare().ok)
        self.assertTrue(self.compare(frozenset({"paineis/sepia"})).ok)

    def test_the_real_list_excludes_six_images(self) -> None:
        excluded = cp.excluded_keys(gp.MANIFEST)
        self.assertEqual(len(excluded), 6)
        self.assertIn("paineis/1eedbd2a6a99d79e", excluded)
        self.assertIn("moedas/b0dfc9ea2967d6a6", excluded)

    def test_command_line_exit_codes(self) -> None:
        manifest = self.root / "pacote.json"
        manifest.write_text(json.dumps({"total": 0, "imagens": [], "excluidas": []}), encoding="utf-8")
        write_package(self.approved, {"icones/a1": ((4, 4), flat((4, 4), FLAT))})
        write_package(self.generated, {"icones/a1": ((4, 4), flat((4, 4), FLAT))})
        args = ["--gerado", str(self.generated), "--aprovado", str(self.approved), "--pacote", str(manifest)]
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(cp.main(args), 0)

        write_package(self.generated, {"icones/a1": ((4, 4), flat((4, 4), (200, 100, 100, 255)))})
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(cp.main(args), 1)

        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(cp.main(["--gerado", str(self.root / "nao_existe"), "--aprovado",
                                      str(self.approved), "--pacote", str(manifest)]), 2)


if __name__ == "__main__":
    unittest.main()
