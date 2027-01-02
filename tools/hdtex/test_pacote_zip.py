"""Tests for pacote_zip: export, examinar and importar of an HD art pack.

Synthetic PNGs and zips only, made here in temporary folders. No game data, no Pillow and no GPU, so the
checks also run in the Linux CI with the system Python. Run from the repository root:

    python -B -m unittest discover -s tools/hdtex -p "test_pacote_zip.py"
"""

from __future__ import annotations

import contextlib
import io
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile
import zlib
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import pacote_zip as pz  # noqa: E402

PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"

# Items of the test catalogue. Size (2, 2) gives 16 by 16 pixels at scale 4.
BOTAO = pz.Item("botoes", "aaaa", (2, 2))
BOTAO2 = pz.Item("botoes", "bbbb", (2, 2))
ICONE = pz.Item("icones", "cccc", (2, 2))
RETRATO = pz.Item("retratos", "dddd", (2, 2))
CATALOGO = (BOTAO, BOTAO2, ICONE, RETRATO)


def catalogue_total() -> int:
    """The number of images that the real pacote.json says it lists (its total)."""
    return json.loads((HERE / "pacote.json").read_text(encoding="utf-8"))["total"]


def chunk(kind: bytes, body: bytes) -> bytes:
    crc = zlib.crc32(body, zlib.crc32(kind)) & 0xFFFFFFFF
    return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", crc)


def make_png(width: int = 16, height: int = 16, *, mark: object = None, depth: int = 8, colour: int = 6,
             interlace: int = 0, filter_byte: int = 0, raw: bytes | None = None, idat_extra: bytes = b"",
             idat_override: bytes | None = None, after_iend: bytes = b"", extra_chunks: tuple = (),
             split: bool = False, between_idat: bytes = b"") -> bytes:
    """A PNG with the layout the pack expects, unless a parameter breaks it on purpose."""
    if raw is None:
        raw = (bytes([filter_byte]) + bytes([40, 80, 120, 255]) * width) * height
    header = struct.pack(">II", width, height) + bytes([depth, colour, 0, 0, interlace])
    stream = zlib.compress(raw) + idat_extra if idat_override is None else idat_override
    parts = [PNG_SIGNATURE, chunk(b"IHDR", header), *extra_chunks]
    if mark is not None:
        parts.append(chunk(b"tEXt", pz.MARCA_CHAVE.encode("latin-1") + b"\x00" + str(mark).encode("latin-1")))
    if split:
        middle = len(stream) // 2
        parts += [chunk(b"IDAT", stream[:middle]), between_idat, chunk(b"IDAT", stream[middle:])]
    else:
        parts.append(chunk(b"IDAT", stream))
    parts.append(chunk(b"IEND", b""))
    return b"".join(parts) + after_iend


def add(archive: zipfile.ZipFile, name: str, data: bytes, *, compression: int = zipfile.ZIP_STORED,
        attributes: int = 0o644) -> None:
    # ZipInfo(name) turns a backslash into a slash on Windows, so the name is set after the constructor.
    info = zipfile.ZipInfo("placeholder", (1980, 1, 1, 0, 0, 0))
    info.filename = name
    info.compress_type = compression
    info.external_attr = attributes << 16
    archive.writestr(info, data)


def manifest_bytes(images: int, *, recipe: int = 2, format_version: int = 1,
                   fmt: str = pz.PACK_FORMAT) -> bytes:
    return json.dumps({"format": fmt, "format_version": format_version, "game": "test", "recipe": recipe,
                       "images": images, "notice": "test"}).encode("utf-8")


def make_zip(path: Path, entries: list[tuple[str, bytes]], *, manifest: bytes | None = None,
             compression: int = zipfile.ZIP_STORED, attributes: int = 0o644) -> Path:
    with zipfile.ZipFile(path, "w") as archive:
        if manifest is not None:
            add(archive, pz.PACK_MANIFEST, manifest)
        for name, data in entries:
            add(archive, name, data, compression=compression, attributes=attributes)
    return path


def good_zip(path: Path, items_png: list[tuple[str, bytes]], *, recipe: int = 2) -> Path:
    return make_zip(path, items_png, manifest=manifest_bytes(len(items_png), recipe=recipe))


def snapshot(folder: Path) -> dict[str, bytes | None]:
    """Every path under folder: file bytes, or None for a folder. A missing folder gives an empty snapshot."""
    if not folder.exists():
        return {}
    result: dict[str, bytes | None] = {}
    for path in sorted(folder.rglob("*")):
        key = path.relative_to(folder).as_posix()
        if not path.is_file():
            result[key] = None
            continue
        try:
            result[key] = path.read_bytes()
        except PermissionError:
            # Windows does not let another handle read a byte that a held lock covers (trava.lock).
            result[key] = b"<locked>"
    return result


class PackTestCase(unittest.TestCase):
    """A catalogue, a regions file and empty folders, with the module constants pointed at them."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(ignore_cleanup_errors=True)
        self.addCleanup(self._tmp.cleanup)
        self.root = Path(self._tmp.name)
        self.catalog = self.root / "pacote.json"
        self.catalog.write_text(json.dumps({
            "total": len(CATALOGO),
            "imagens": [{"grupo": i.grupo, "chave": i.chave, "tamanho": list(i.tamanho)} for i in CATALOGO],
        }), encoding="utf-8")
        self.regions = self.root / "regioes.txt"
        self.regions.write_bytes(b"version 1\n")
        for name, value in (("MANIFEST", self.catalog), ("REGIONS", self.regions)):
            patch = mock.patch.object(pz, name, value)
            patch.start()
            self.addCleanup(patch.stop)
        self.pack = self.root / "pacote"
        self.zip = self.root / "pack.zip"

    def patch_constant(self, name: str, value: int) -> None:
        patch = mock.patch.object(pz, name, value)
        patch.start()
        self.addCleanup(patch.stop)

    def run_cli(self, command: str, zip_path: Path, pack: Path | None = None,
                *extra: str) -> tuple[int, list[str]]:
        argv = [command, "--pacote", str(pack or self.pack), "--zip", str(zip_path), *extra]
        buffer = io.StringIO()
        with contextlib.redirect_stdout(buffer):
            code = pz.main(argv)
        return code, buffer.getvalue().splitlines()

    def importar(self, zip_path: Path, mode: str = "completar", pack: Path | None = None) -> tuple[int, list[str]]:
        return self.run_cli("importar", zip_path, pack, "--modo", mode)

    def assert_refused(self, zip_path: Path, *, contains: str = "") -> None:
        code, lines = self.run_cli("examinar", zip_path)
        self.assertEqual(code, pz.EXIT_REFUSED, lines)
        self.assertTrue(lines[-1].startswith("error="), lines)
        self.assertIn(contains, lines[-1])

    def write_image(self, folder: Path, item: pz.Item, data: bytes) -> Path:
        target = item.path(folder)
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)
        return target

    def export_of(self, folder: Path, zip_path: Path) -> None:
        code, lines = self.run_cli("exportar", zip_path, folder)
        self.assertEqual(code, pz.EXIT_OK, lines)

    def assert_no_staging(self) -> None:
        self.assertEqual(list((self.pack / "_trabalho").glob("importar-*")), [])


class PngTests(unittest.TestCase):
    def check(self, data: bytes, item: pz.Item = BOTAO):
        return pz.check_png(data, item)

    def test_accepts_a_valid_image(self) -> None:
        self.assertIsNone(self.check(make_png()))

    def test_accepts_each_scale(self) -> None:
        for size in (8, 16, 32):
            with self.subTest(size=size):
                self.assertIsNone(self.check(make_png(size, size)))

    def test_size_must_fit_the_catalogue_item(self) -> None:
        with self.assertRaisesRegex(pz.Refused, "does not fit"):
            self.check(make_png(17, 16))

    def test_marked_item_without_a_mark_counts_as_one(self) -> None:
        self.assertEqual(self.check(make_png(), ICONE), 1)

    def test_reads_the_recipe_mark(self) -> None:
        self.assertEqual(self.check(make_png(mark=2), ICONE), 2)

    def test_unmarked_item_ignores_the_mark(self) -> None:
        self.assertIsNone(self.check(make_png(mark=5), BOTAO))

    def test_mark_must_be_a_positive_number(self) -> None:
        for mark in ("x", "0", "2a"):
            with self.subTest(mark=mark), self.assertRaisesRegex(pz.Refused, "not a number"):
                self.check(make_png(mark=mark), ICONE)

    def test_refuses_a_file_that_is_not_png(self) -> None:
        with self.assertRaisesRegex(pz.Refused, "not a PNG"):
            self.check(b"GIF89a" + b"\x00" * 40)

    def test_refuses_a_bad_crc(self) -> None:
        data = bytearray(make_png())
        data[19] ^= 0xFF  # last byte of the IHDR width; the CRC no longer matches
        with self.assertRaisesRegex(pz.Refused, "CRC"):
            self.check(bytes(data))

    def test_refuses_a_file_cut_short(self) -> None:
        with self.assertRaisesRegex(pz.Refused, "cut short"):
            self.check(make_png()[:-12])

    def test_refuses_data_after_iend(self) -> None:
        with self.assertRaisesRegex(pz.Refused, "after its end"):
            self.check(make_png(after_iend=b"junk"))

    def test_refuses_a_colour_type_other_than_rgba(self) -> None:
        with self.assertRaisesRegex(pz.Refused, "8-bit RGBA"):
            self.check(make_png(colour=2))

    def test_refuses_16_bit_depth(self) -> None:
        with self.assertRaisesRegex(pz.Refused, "8-bit RGBA"):
            self.check(make_png(depth=16))

    def test_refuses_interlacing(self) -> None:
        with self.assertRaisesRegex(pz.Refused, "8-bit RGBA"):
            self.check(make_png(interlace=1))

    def test_refuses_image_data_longer_than_the_size(self) -> None:
        raw = (bytes([0]) + bytes([40, 80, 120, 255]) * 16) * 16 + b"\x00" * 8
        with self.assertRaisesRegex(pz.Refused, "more image data"):
            self.check(make_png(raw=raw))

    def test_refuses_image_data_shorter_than_the_size(self) -> None:
        raw = (bytes([0]) + bytes([40, 80, 120, 255]) * 16) * 16
        with self.assertRaisesRegex(pz.Refused, "wrong amount"):
            self.check(make_png(raw=raw[:-1]))

    def test_refuses_extra_bytes_after_the_compressed_stream(self) -> None:
        with self.assertRaisesRegex(pz.Refused, "extra bytes"):
            self.check(make_png(idat_extra=b"junk"))

    def test_refuses_damaged_compressed_data(self) -> None:
        with self.assertRaisesRegex(pz.Refused, "damaged image data"):
            self.check(make_png(idat_override=b"this is not zlib"))

    def test_refuses_an_unknown_row_filter(self) -> None:
        with self.assertRaisesRegex(pz.Refused, "row filter"):
            self.check(make_png(filter_byte=5))

    def test_refuses_an_unknown_critical_chunk(self) -> None:
        with self.assertRaisesRegex(pz.Refused, "does not allow"):
            self.check(make_png(extra_chunks=(chunk(b"XYZW", b""),)))

    def test_accepts_ancillary_chunks(self) -> None:
        self.assertIsNone(self.check(make_png(extra_chunks=(chunk(b"gAMA", struct.pack(">I", 45455)),))))

    def test_accepts_image_data_in_several_pieces(self) -> None:
        self.assertIsNone(self.check(make_png(split=True)))

    def test_refuses_image_data_split_by_another_chunk(self) -> None:
        data = make_png(split=True, between_idat=chunk(b"gAMA", struct.pack(">I", 45455)))
        with self.assertRaisesRegex(pz.Refused, "not together"):
            self.check(data)


class ZipRefusalTests(PackTestCase):
    """Each reason for refusing a whole zip. A refused zip is never written into the folder."""

    def good_png(self) -> bytes:
        return make_png()

    def test_refuses_a_file_that_is_not_a_zip(self) -> None:
        self.zip.write_bytes(b"this is not a zip archive")
        self.assert_refused(self.zip, contains="not a valid zip")

    def test_refuses_a_zip_without_a_manifest(self) -> None:
        make_zip(self.zip, [("botoes/aaaa.png", self.good_png())])
        self.assert_refused(self.zip, contains="no pack manifest")

    def test_refuses_a_manifest_that_is_not_json(self) -> None:
        make_zip(self.zip, [], manifest=b"{not json")
        self.assert_refused(self.zip, contains="not valid JSON")

    def test_refuses_a_zip_that_is_not_a_pack(self) -> None:
        make_zip(self.zip, [], manifest=manifest_bytes(0, fmt="other-pack"))
        self.assert_refused(self.zip, contains="not a DQ8Recomp HD pack")

    def test_refuses_a_newer_format_version(self) -> None:
        make_zip(self.zip, [], manifest=manifest_bytes(0, format_version=2))
        self.assert_refused(self.zip, contains="newer format")

    def test_refuses_a_manifest_count_that_does_not_match(self) -> None:
        make_zip(self.zip, [("botoes/aaaa.png", self.good_png())], manifest=manifest_bytes(5))
        self.assert_refused(self.zip, contains="counts 5 images")

    def test_refuses_an_absolute_name(self) -> None:
        make_zip(self.zip, [("/botoes/aaaa.png", self.good_png())], manifest=manifest_bytes(0))
        self.assert_refused(self.zip, contains="unsafe entry name")

    def test_refuses_a_parent_folder_name(self) -> None:
        make_zip(self.zip, [("../botoes/aaaa.png", self.good_png())], manifest=manifest_bytes(0))
        self.assert_refused(self.zip, contains="unsafe entry name")

    def test_refuses_a_backslash_in_a_name(self) -> None:
        make_zip(self.zip, [("botoes\\aaaa.png", self.good_png())], manifest=manifest_bytes(0))
        self.assert_refused(self.zip, contains="unsafe entry name")

    def test_refuses_a_drive_colon_in_a_name(self) -> None:
        make_zip(self.zip, [("C:botoes.png", self.good_png())], manifest=manifest_bytes(0))
        self.assert_refused(self.zip, contains="unsafe entry name")

    def test_refuses_a_symbolic_link(self) -> None:
        make_zip(self.zip, [("botoes/aaaa.png", b"botoes/outro.png")], manifest=manifest_bytes(0),
                 attributes=0o120777)
        self.assert_refused(self.zip, contains="is a link")

    def test_refuses_an_encrypted_entry(self) -> None:
        make_zip(self.zip, [("botoes/aaaa.png", self.good_png())])
        raw = bytearray(self.zip.read_bytes())
        raw[raw.find(b"PK\x03\x04") + 6] |= 1      # general purpose flag in the local header
        raw[raw.rfind(b"PK\x01\x02") + 8] |= 1     # and in the central directory
        self.zip.write_bytes(bytes(raw))
        self.assert_refused(self.zip, contains="encrypted")

    def test_refuses_a_compression_the_format_does_not_allow(self) -> None:
        make_zip(self.zip, [("botoes/aaaa.png", self.good_png())], manifest=manifest_bytes(0),
                 compression=zipfile.ZIP_BZIP2)
        self.assert_refused(self.zip, contains="compression")

    def test_refuses_names_that_differ_only_in_letter_case(self) -> None:
        make_zip(self.zip, [("botoes/aaaa.png", self.good_png()), ("BOTOES/AAAA.PNG", self.good_png())],
                 manifest=manifest_bytes(0))
        self.assert_refused(self.zip, contains="letter case")

    def test_refuses_a_name_repeated_by_the_unicode_path_field(self) -> None:
        name = "botoes/aaaa.png".encode("utf-8")
        # Version 1 and the CRC of the name as written (other.bin); the field gives the name the script uses.
        extra = struct.pack("<HHBL", 0x7075, 5 + len(name), 1, zlib.crc32(b"other.bin")) + name
        with zipfile.ZipFile(self.zip, "w") as archive:
            add(archive, pz.PACK_MANIFEST, manifest_bytes(1))
            add(archive, "botoes/aaaa.png", self.good_png())
            info = zipfile.ZipInfo("other.bin", (1980, 1, 1, 0, 0, 0))
            info.compress_type = zipfile.ZIP_STORED
            info.extra = extra
            archive.writestr(info, b"other")
        with zipfile.ZipFile(self.zip) as archive:
            if archive.infolist()[-1].filename == "other.bin":
                self.skipTest("this Python keeps the name as written (zipfile before 3.12)")
        self.assert_refused(self.zip, contains="two entries")

    def test_damaged_zip_is_refused(self) -> None:
        good_zip(self.zip, [("botoes/aaaa.png", self.good_png())])
        original = self.zip.read_bytes()

        def offsets(data: bytearray) -> tuple[int, int]:
            return data.index(b"PK\x01\x02"), data.rindex(b"PK\x05\x06")

        def version(data: bytearray) -> None:
            data[offsets(data)[0] + 6] = 64

        def patched_data(data: bytearray) -> None:
            data[offsets(data)[0] + 8] |= 0x20

        def strong_encryption(data: bytearray) -> None:
            data[offsets(data)[0] + 8] |= 0x40

        def central_directory_offset(data: bytearray) -> None:
            end = offsets(data)[1]
            (offset,) = struct.unpack_from("<I", data, end + 16)
            struct.pack_into("<I", data, end + 16, offset + 100)

        for label, damage in (("version", version), ("patched data", patched_data),
                              ("strong encryption", strong_encryption),
                              ("central directory offset", central_directory_offset)):
            with self.subTest(damage=label):
                data = bytearray(original)
                damage(data)
                self.zip.write_bytes(bytes(data))
                self.assert_refused(self.zip)

    def test_refuses_more_entries_than_the_limit(self) -> None:
        self.patch_constant("MAX_ENTRIES", 2)
        make_zip(self.zip, [("a.txt", b"1"), ("b.txt", b"2")], manifest=manifest_bytes(0))
        self.assert_refused(self.zip, contains="more than 2 entries")

    def test_refuses_a_zip_larger_than_the_limit(self) -> None:
        self.patch_constant("MAX_ZIP_BYTES", 100)
        make_zip(self.zip, [("a.txt", bytes(range(256)) * 4)], manifest=manifest_bytes(0))
        self.assert_refused(self.zip, contains="larger than 1 GB")

    def test_refuses_more_content_than_the_limit_while_reading(self) -> None:
        self.patch_constant("MAX_CONTENT_BYTES", 500)
        make_zip(self.zip, [("a.txt", b"x" * 2000)], manifest=manifest_bytes(0))
        self.assert_refused(self.zip, contains="more than 2 GB")

    def test_refuses_an_image_larger_than_the_limit(self) -> None:
        self.patch_constant("MAX_PNG_BYTES", 50)
        make_zip(self.zip, [("botoes/aaaa.png", self.good_png())], manifest=manifest_bytes(1))
        self.assert_refused(self.zip, contains="too large")

    def test_refuses_an_invalid_image_inside_the_zip(self) -> None:
        bad = bytearray(self.good_png())
        bad[19] ^= 0xFF
        make_zip(self.zip, [("botoes/aaaa.png", bytes(bad))], manifest=manifest_bytes(1))
        self.assert_refused(self.zip, contains="CRC")

    def test_refused_zip_leaves_the_folder_and_its_status_untouched(self) -> None:
        self.write_image(self.pack, BOTAO, make_png(filter_byte=1))
        status = self.pack / "_trabalho" / "status.txt"
        status.parent.mkdir(parents=True)
        status.write_text("state=done\nrecipe=1\n", encoding="utf-8")
        before = snapshot(self.pack)
        bad = self.root / "bad.zip"
        make_zip(bad, [("botoes/aaaa.png", make_png()), ("icones/cccc.png", b"not a png")],
                 manifest=manifest_bytes(2))
        code, lines = self.importar(bad, "substituir")
        self.assertEqual(code, pz.EXIT_REFUSED, lines)
        self.assertEqual(snapshot(self.pack), before)

    def test_missing_zip_is_a_failure_not_a_refusal(self) -> None:
        code, lines = self.run_cli("examinar", self.root / "nao-existe.zip")
        self.assertEqual(code, pz.EXIT_FAILED, lines)
        self.assertTrue(lines[-1].startswith("error="), lines)


class ExportTests(PackTestCase):
    def test_export_writes_a_stored_zip_with_the_manifest_keys(self) -> None:
        self.write_image(self.pack, BOTAO, make_png())
        self.write_image(self.pack, ICONE, make_png(mark=2))
        self.write_image(self.pack, RETRATO, make_png(mark=2))
        code, lines = self.run_cli("exportar", self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertIn("images=3", lines)
        self.assertIn("recipe=2", lines)
        self.assertIn("recipe_state=older", lines)  # one image is missing, so the pack is not the current one
        self.assertIn("missing=1", lines)
        self.assertEqual(lines[-1], "result=ok")
        with zipfile.ZipFile(self.zip) as archive:
            names = [info.filename for info in archive.infolist()]
            self.assertEqual(names, ["botoes/aaaa.png", "icones/cccc.png", "retratos/dddd.png",
                                     pz.PACK_MANIFEST])
            for info in archive.infolist():
                self.assertEqual(info.compress_type, zipfile.ZIP_STORED)
                self.assertEqual(info.date_time, (1980, 1, 1, 0, 0, 0))
            manifest = json.loads(archive.read(pz.PACK_MANIFEST).decode("utf-8"))
        self.assertEqual(set(manifest), {"format", "format_version", "game", "recipe", "images", "notice"})
        self.assertEqual((manifest["format"], manifest["format_version"], manifest["images"]),
                         (pz.PACK_FORMAT, 1, 3))
        self.assertEqual(manifest["recipe"], 2)
        self.assertNotIn(str(self.root), json.dumps(manifest))

    def test_complete_folder_exports_the_package_recipe_and_examinar_agrees(self) -> None:
        self.write_image(self.pack, BOTAO, make_png())
        self.write_image(self.pack, BOTAO2, make_png())
        self.write_image(self.pack, ICONE, make_png(mark=2))
        self.write_image(self.pack, RETRATO, make_png(mark=2))
        code, lines = self.run_cli("exportar", self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertIn("images=4", lines)
        self.assertIn("recipe=3", lines)
        self.assertIn("recipe_state=current", lines)
        with zipfile.ZipFile(self.zip) as archive:
            self.assertEqual(json.loads(archive.read(pz.PACK_MANIFEST).decode("utf-8"))["recipe"], 3)
        code, lines = self.run_cli("examinar", self.zip, self.root / "vazia")
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertIn("recipe=3", lines)
        self.assertIn("recipe_state=current", lines)

    def test_export_is_the_same_bytes_every_time(self) -> None:
        self.write_image(self.pack, BOTAO, make_png())
        self.write_image(self.pack, ICONE, make_png(mark=2))
        self.export_of(self.pack, self.zip)
        first = self.zip.read_bytes()
        self.export_of(self.pack, self.zip)
        self.assertEqual(self.zip.read_bytes(), first)

    def test_export_leaves_out_missing_invalid_and_unlisted_files(self) -> None:
        self.write_image(self.pack, BOTAO, make_png())
        broken = bytearray(make_png())
        broken[19] ^= 0xFF
        self.write_image(self.pack, BOTAO2, bytes(broken))
        self.write_image(self.pack, pz.Item("botoes", "extra", (2, 2)), make_png())
        (self.pack / "_trabalho").mkdir()
        (self.pack / "_trabalho" / "status.txt").write_text("recipe=1\n", encoding="utf-8")
        code, lines = self.run_cli("exportar", self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertIn("images=1", lines)
        self.assertIn("missing=3", lines)
        with zipfile.ZipFile(self.zip) as archive:
            self.assertEqual([i.filename for i in archive.infolist()], ["botoes/aaaa.png", pz.PACK_MANIFEST])

    def test_export_recipe_is_the_lowest_mark(self) -> None:
        self.write_image(self.pack, ICONE, make_png(mark=2))
        self.write_image(self.pack, RETRATO, make_png())
        code, lines = self.run_cli("exportar", self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertIn("recipe=1", lines)
        self.assertIn("recipe_state=older", lines)

    def test_export_without_marked_images_uses_the_recipe_of_the_last_run(self) -> None:
        self.write_image(self.pack, BOTAO, make_png())
        (self.pack / "_trabalho").mkdir()
        (self.pack / "_trabalho" / "status.txt").write_text("recipe=2\n", encoding="utf-8")
        code, lines = self.run_cli("exportar", self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertIn("recipe=2", lines)

    def test_export_without_any_run_record_counts_as_recipe_one(self) -> None:
        self.write_image(self.pack, BOTAO, make_png())
        code, lines = self.run_cli("exportar", self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertIn("recipe=1", lines)

    def test_export_of_an_empty_folder_fails_and_leaves_no_zip(self) -> None:
        self.pack.mkdir()
        code, lines = self.run_cli("exportar", self.zip)
        self.assertEqual(code, pz.EXIT_FAILED, lines)
        self.assertIn("no finished images", lines[-1])
        self.assertFalse(self.zip.exists())
        self.assertFalse(self.zip.with_name(self.zip.name + ".partial").exists())

    def test_export_cancelled_leaves_no_zip(self) -> None:
        self.write_image(self.pack, BOTAO, make_png())
        (self.pack / "_trabalho").mkdir()
        (self.pack / "_trabalho" / pz.CANCEL_FILE).write_bytes(b"")
        code, lines = self.run_cli("exportar", self.zip)
        self.assertEqual(code, pz.EXIT_CANCELLED, lines)
        self.assertFalse(self.zip.exists())
        self.assertFalse((self.pack / "_trabalho" / pz.CANCEL_FILE).exists())


class ImportTests(PackTestCase):
    def make_source_zip(self, recipe_items: tuple[tuple[pz.Item, bytes], ...]) -> Path:
        source = self.root / "origem"
        for item, data in recipe_items:
            self.write_image(source, item, data)
        self.export_of(source, self.zip)
        return self.zip

    def test_round_trip_into_an_empty_folder_gives_identical_files(self) -> None:
        source = self.root / "origem"
        self.write_image(source, BOTAO, make_png())
        self.write_image(source, ICONE, make_png(mark=2))
        self.write_image(source, RETRATO, make_png(mark=2))
        self.export_of(source, self.zip)
        code, lines = self.importar(self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        for item in (BOTAO, ICONE, RETRATO):
            with self.subTest(item=item.name):
                self.assertEqual(item.path(self.pack).read_bytes(), item.path(source).read_bytes())
        self.assertFalse(BOTAO2.path(self.pack).exists())
        self.assertEqual((self.pack / "regioes.txt").read_bytes(), self.regions.read_bytes())
        self.assertIn("new=3", lines)
        self.assertIn("missing=1", lines)
        self.assertEqual(lines[-1], "result=ok")
        status = dict(line.split("=", 1) for line in
                      (self.pack / "_trabalho" / "status.txt").read_text(encoding="utf-8").splitlines())
        self.assertEqual(status["state"], "done")
        self.assertEqual(status["recipe"], "2")
        self.assertEqual((status["done"], status["total"], status["failed"]), ("3", "4", "1"))
        self.assert_no_staging()

    def test_second_import_finds_the_same_images(self) -> None:
        self.make_source_zip(((BOTAO, make_png()),))
        self.assertEqual(self.importar(self.zip)[0], pz.EXIT_OK)
        code, lines = self.importar(self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertIn("same=1", lines)
        self.assertIn("new=0", lines)

    def test_completar_keeps_a_different_image_and_substituir_replaces_it(self) -> None:
        self.make_source_zip(((BOTAO, make_png()),))
        kept = self.write_image(self.pack, BOTAO, make_png(filter_byte=1))
        before = kept.read_bytes()
        code, lines = self.importar(self.zip, "completar")
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertIn("different=1", lines)
        self.assertEqual(kept.read_bytes(), before)
        code, lines = self.importar(self.zip, "substituir")
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertEqual(kept.read_bytes(), make_png())

    def test_lowest_mark_becomes_the_recipe_of_the_pack(self) -> None:
        self.make_source_zip(((ICONE, make_png(mark=1)), (RETRATO, make_png(mark=2))))
        code, lines = self.importar(self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertIn("recipe=1", lines)
        self.assertIn("recipe_state=older", lines)
        status = (self.pack / "_trabalho" / "status.txt").read_text(encoding="utf-8")
        self.assertIn("recipe=1\n", status)

    def test_pack_without_marked_images_uses_the_manifest_recipe(self) -> None:
        self.write_image(self.root / "origem", BOTAO, make_png())
        (self.root / "origem" / "_trabalho").mkdir()
        (self.root / "origem" / "_trabalho" / "status.txt").write_text("recipe=2\n", encoding="utf-8")
        self.export_of(self.root / "origem", self.zip)
        code, lines = self.importar(self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertIn("recipe=2", lines)
        self.assertIn("recipe_state=older", lines)

    def test_newer_recipe_is_reported_as_newer(self) -> None:
        self.make_source_zip(((ICONE, make_png(mark=4)),))
        code, lines = self.importar(self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertIn("recipe_state=newer", lines)

    def test_complete_catalogue_imports_as_the_package_recipe(self) -> None:
        self.make_source_zip(((BOTAO, make_png()), (BOTAO2, make_png()), (ICONE, make_png(mark=2)),
                              (RETRATO, make_png(mark=2))))
        code, lines = self.importar(self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertIn("images=4", lines)
        self.assertIn("recipe=3", lines)
        self.assertIn("recipe_state=current", lines)
        status = (self.pack / "_trabalho" / "status.txt").read_text(encoding="utf-8")
        self.assertIn("recipe=3\n", status)

    def test_a_missing_image_is_recipe_two_and_older(self) -> None:
        self.make_source_zip(((BOTAO, make_png()), (ICONE, make_png(mark=2)), (RETRATO, make_png(mark=2))))
        code, lines = self.run_cli("examinar", self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertIn("recipe=2", lines)
        self.assertIn("recipe_state=older", lines)
        code, lines = self.importar(self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        status = (self.pack / "_trabalho" / "status.txt").read_text(encoding="utf-8")
        self.assertIn("recipe=2\n", status)

    def test_foreign_entries_are_skipped_and_the_zip_regions_are_ignored(self) -> None:
        self.make_source_zip(((ICONE, make_png(mark=2)),))
        with zipfile.ZipFile(self.zip, "a") as archive:
            add(archive, "regioes.txt", b"from the zip\n")
            add(archive, "notas/leia.txt", b"hello")
        code, lines = self.importar(self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertIn("skipped=2", lines)
        self.assertEqual((self.pack / "regioes.txt").read_bytes(), b"version 1\n")

    def test_examinar_writes_nothing(self) -> None:
        self.make_source_zip(((BOTAO, make_png()), (ICONE, make_png(mark=2))))
        self.write_image(self.pack, BOTAO, make_png(filter_byte=1))
        before = snapshot(self.pack)
        code, lines = self.run_cli("examinar", self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertIn("different=1", lines)
        self.assertIn("new=1", lines)
        self.assertEqual(snapshot(self.pack), before)

    def test_busy_folder_exits_3_and_changes_nothing(self) -> None:
        self.make_source_zip(((BOTAO, make_png()),))
        held = pz.FolderLock(self.pack / "_trabalho" / "trava.lock")
        self.assertTrue(held.acquire())
        self.addCleanup(held.release)
        before = snapshot(self.pack)
        code, lines = self.importar(self.zip)
        self.assertEqual(code, pz.EXIT_BUSY, lines)
        self.assertIn("busy", lines[-1])
        self.assertEqual(snapshot(self.pack), before)

    def test_cancel_request_exits_4_and_removes_only_the_request(self) -> None:
        self.make_source_zip(((BOTAO, make_png()),))
        (self.pack / "_trabalho").mkdir(parents=True)
        (self.pack / "_trabalho" / pz.CANCEL_FILE).write_bytes(b"")
        before = snapshot(self.pack)
        code, lines = self.importar(self.zip)
        self.assertEqual(code, pz.EXIT_CANCELLED, lines)
        expected = {key: value for key, value in before.items() if key != "_trabalho/" + pz.CANCEL_FILE}
        self.assertEqual(snapshot(self.pack), expected)
        self.assert_no_staging()

    def test_missing_regions_file_stops_before_anything_is_written(self) -> None:
        self.make_source_zip(((BOTAO, make_png()),))
        self.patch_constant("REGIONS", self.root / "nao-existe.txt")
        code, lines = self.importar(self.zip)
        self.assertEqual(code, pz.EXIT_FAILED, lines)
        self.assertFalse(self.pack.exists())

    def test_folder_name_with_accents(self) -> None:
        self.make_source_zip(((BOTAO, make_png()),))
        pack = self.root / "pasta ção"
        code, lines = self.importar(self.zip, pack=pack)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertEqual(BOTAO.path(pack).read_bytes(), make_png())

    def test_progress_lines_come_before_the_result(self) -> None:
        self.make_source_zip(((BOTAO, make_png()), (ICONE, make_png(mark=2))))
        code, lines = self.importar(self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        progress = [line for line in lines if line.startswith("progress=")]
        self.assertTrue(progress)
        self.assertEqual(progress[-1], "progress=2/2")
        self.assertLess(lines.index(progress[-1]), lines.index("result=ok"))


class FolderRecipeTests(PackTestCase):
    """status.txt names the oldest recipe left in the folder, whatever the zip was."""

    def import_over(self, folder, zipped, mode="completar", recipe=2, pack=None):
        pack = pack or self.pack
        for item, data in folder:
            self.write_image(pack, item, data)
        good_zip(self.zip, [(item.name, data) for item, data in zipped], recipe=recipe)
        code, lines = self.importar(self.zip, mode, pack)
        self.assertEqual(code, pz.EXIT_OK, lines)
        text = (pack / "_trabalho" / "status.txt").read_text(encoding="utf-8")
        return dict(line.split("=", 1) for line in text.splitlines())["recipe"], lines

    def test_completar_keeping_an_old_image_records_its_recipe(self) -> None:
        status, lines = self.import_over([(ICONE, make_png())], [(ICONE, make_png(mark=2))])
        self.assertEqual(status, "1")
        self.assertIn("recipe=2", lines)  # the output still describes the zip

    def test_partial_pack_keeps_the_recipe_of_the_images_it_does_not_bring(self) -> None:
        for mode in ("completar", "substituir"):
            with self.subTest(mode=mode):
                status, _ = self.import_over([(ICONE, make_png()), (RETRATO, make_png())],
                                             [(ICONE, make_png(mark=2))], mode, pack=self.root / mode)
                self.assertEqual(status, "1")

    def test_substituir_of_every_old_image_records_the_current_recipe(self) -> None:
        old = [(ICONE, make_png()), (RETRATO, make_png(mark=1))]
        new = [(ICONE, make_png(mark=2)), (RETRATO, make_png(mark=2))]
        self.assertEqual(self.import_over(old, new, "substituir")[0], "2")

    def test_older_pack_does_not_age_a_current_folder(self) -> None:
        status, lines = self.import_over([(ICONE, make_png(mark=2))], [(ICONE, make_png())], recipe=1)
        self.assertEqual(status, "2")
        self.assertIn("recipe=1", lines)

    def test_pack_without_marked_images_still_sees_an_old_one_in_the_folder(self) -> None:
        self.assertEqual(self.import_over([(ICONE, make_png())], [(BOTAO, make_png())])[0], "1")

    def test_folder_without_marked_images_takes_the_recipe_of_the_pack(self) -> None:
        self.assertEqual(self.import_over([], [(BOTAO, make_png())], recipe=2)[0], "2")

    def test_unfinished_marked_image_in_the_folder_counts_as_one(self) -> None:
        status, _ = self.import_over([(ICONE, make_png(mark=2)[:-12])], [(BOTAO, make_png())])
        self.assertEqual(status, "1")

    def test_folder_that_becomes_complete_records_the_package_recipe(self) -> None:
        status, lines = self.import_over([(BOTAO, make_png()), (BOTAO2, make_png()), (ICONE, make_png(mark=2))],
                                         [(RETRATO, make_png(mark=2))])
        self.assertEqual(status, "3")
        self.assertIn("recipe=2", lines)  # the zip holds one image, so its own count stays at recipe 2

    def test_folder_missing_an_image_keeps_recipe_two(self) -> None:
        status, _ = self.import_over([(BOTAO, make_png()), (ICONE, make_png(mark=2)), (RETRATO, make_png(mark=2))],
                                     [(BOTAO, make_png())])
        self.assertEqual(status, "2")


def files_of(folder: Path) -> dict[str, bytes]:
    """The files under folder. Folders are left out, and so is the lock file, which every import creates."""
    return {key: value for key, value in snapshot(folder).items()
            if value is not None and key != "_trabalho/" + pz.LOCK_FILE}


class PublicationTests(PackTestCase):
    """An import from the locked folder to the last copy: the lock, the cancel points, the rollback, the leftovers."""

    def make_source_zip(self, *items: tuple[pz.Item, bytes]) -> Path:
        source = self.root / "origem"
        for item, data in items:
            self.write_image(source, item, data)
        self.export_of(source, self.zip)
        return self.zip

    def trava(self) -> pz.FolderLock:
        return pz.FolderLock(self.pack / "_trabalho" / pz.LOCK_FILE)

    def request(self) -> Path:
        return self.pack / "_trabalho" / pz.CANCEL_FILE

    def set_up_replacement(self) -> None:
        """A zip with BOTAO and a new ICONE, and a pack folder whose BOTAO differs and whose status.txt is older."""
        self.make_source_zip((BOTAO, make_png()), (ICONE, make_png(mark=2)))
        self.write_image(self.pack, BOTAO, make_png(filter_byte=1))
        status = self.pack / "_trabalho" / "status.txt"
        status.parent.mkdir(parents=True, exist_ok=True)
        status.write_text("state=done\nrecipe=1\n", encoding="utf-8")

    def import_failing_once_at(self, fails) -> tuple[int, list[str]]:
        """Runs a replacing import in which the first publication to a target that fails() names is refused."""
        real = pz.publish
        failed: list[Path] = []

        def publish_or_fail(source: Path, target: Path) -> None:
            if not failed and fails(target):
                failed.append(target)
                raise pz.Failed("the test stops this publication")
            real(source, target)

        with mock.patch.object(pz, "publish", side_effect=publish_or_fail):
            return self.importar(self.zip, "substituir")

    def test_folder_is_locked_during_every_publish(self) -> None:
        self.make_source_zip((BOTAO, make_png()), (ICONE, make_png(mark=2)))
        real = pz.publish
        free: list[bool] = []

        def probe(source: Path, target: Path) -> None:
            other = self.trava()
            free.append(other.acquire())
            other.release()
            real(source, target)

        with mock.patch.object(pz, "publish", side_effect=probe):
            code, lines = self.importar(self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertTrue(free)
        self.assertEqual(free, [False] * len(free))
        self.assert_no_staging()

    def test_folder_taken_while_extracting_exits_3_and_changes_nothing(self) -> None:
        self.make_source_zip((BOTAO, make_png()))
        kept = self.write_image(self.pack, BOTAO, make_png(filter_byte=1))
        before = kept.read_bytes()
        real = pz.extract_to
        held = self.trava()

        def extract_then_hold(*args, **kwargs) -> None:
            real(*args, **kwargs)
            self.assertTrue(held.acquire())
            self.addCleanup(held.release)

        with mock.patch.object(pz, "extract_to", side_effect=extract_then_hold):
            code, lines = self.importar(self.zip, "substituir")
        self.assertEqual(code, pz.EXIT_BUSY, lines)
        self.assertEqual(kept.read_bytes(), before)
        self.assert_no_staging()

    def test_image_added_during_extraction_is_kept(self) -> None:
        self.make_source_zip((BOTAO, make_png()))
        real = pz.extract_to
        added = make_png(filter_byte=1)

        def extract_then_add(*args, **kwargs) -> None:
            real(*args, **kwargs)
            self.write_image(self.pack, BOTAO, added)

        with mock.patch.object(pz, "extract_to", side_effect=extract_then_add):
            code, lines = self.importar(self.zip, "completar")
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertEqual(BOTAO.path(self.pack).read_bytes(), added)
        self.assertIn("different=1", lines)
        self.assertIn("new=0", lines)
        self.assert_no_staging()

    def test_extraction_obeys_a_cancel_request(self) -> None:
        self.make_source_zip((BOTAO, make_png()))
        check = pz.check_zip(self.zip, list(CATALOGO), self.pack)
        self.request().parent.mkdir(parents=True, exist_ok=True)
        self.request().write_bytes(b"")
        with self.assertRaises(pz.Cancelled):
            pz.extract_to(self.zip, check, [BOTAO], self.root / "staging", pz.Cancel(self.pack))

    def test_cancel_after_extraction_exits_4_and_changes_nothing(self) -> None:
        self.make_source_zip((BOTAO, make_png()))
        real = pz.extract_to

        def extract_then_cancel(*args, **kwargs) -> None:
            real(*args, **kwargs)
            self.request().parent.mkdir(parents=True, exist_ok=True)
            self.request().write_bytes(b"")

        with mock.patch.object(pz, "extract_to", side_effect=extract_then_cancel):
            code, lines = self.importar(self.zip)
        self.assertEqual(code, pz.EXIT_CANCELLED, lines)
        self.assertFalse(BOTAO.path(self.pack).exists())
        self.assertFalse(self.request().exists())
        self.assert_no_staging()

    def test_cancel_request_during_publication_is_ignored(self) -> None:
        self.make_source_zip((BOTAO, make_png()), (ICONE, make_png(mark=2)))
        real = pz.publish
        asked: list[bool] = []

        def publish_after_a_cancel(source: Path, target: Path) -> None:
            if not asked:
                asked.append(True)
                self.request().parent.mkdir(parents=True, exist_ok=True)
                self.request().write_bytes(b"")
            real(source, target)

        with mock.patch.object(pz, "publish", side_effect=publish_after_a_cancel):
            code, lines = self.importar(self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertTrue(BOTAO.path(self.pack).is_file())
        self.assertTrue(ICONE.path(self.pack).is_file())
        self.assertFalse(self.request().exists())
        self.assert_no_staging()

    def test_stage_publish_is_printed_before_the_first_publish(self) -> None:
        self.make_source_zip((BOTAO, make_png()))
        real = pz.publish
        output = io.StringIO()
        seen: list[bool] = []

        def publish_checking_output(source: Path, target: Path) -> None:
            seen.append("stage=publish\n" in output.getvalue())
            real(source, target)

        with mock.patch.object(pz, "publish", side_effect=publish_checking_output):
            with contextlib.redirect_stdout(output):
                code = pz.main(["importar", "--pacote", str(self.pack), "--zip", str(self.zip), "--modo", "completar"])
        lines = output.getvalue().splitlines()
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertTrue(seen and all(seen))
        self.assertLess(lines.index("stage=publish"), lines.index("result=ok"))

    def test_failed_image_publication_puts_everything_back(self) -> None:
        # ICONE is moved first and BOTAO second: the refusal comes after BOTAO's original went to antes/.
        self.set_up_replacement()
        before = files_of(self.pack)
        code, lines = self.import_failing_once_at(lambda target: target == BOTAO.path(self.pack))
        self.assertEqual(code, pz.EXIT_FAILED, lines)
        self.assertEqual(files_of(self.pack), before)
        self.assert_no_staging()

    def test_failed_regions_publication_puts_everything_back(self) -> None:
        self.set_up_replacement()
        before = files_of(self.pack)
        code, lines = self.import_failing_once_at(lambda target: target == self.pack / "regioes.txt")
        self.assertEqual(code, pz.EXIT_FAILED, lines)
        self.assertEqual(files_of(self.pack), before)
        self.assert_no_staging()

    def test_failed_status_write_puts_everything_back(self) -> None:
        self.set_up_replacement()
        before = files_of(self.pack)
        with mock.patch.object(pz, "write_status", side_effect=OSError("disk full")):
            code, lines = self.importar(self.zip, "substituir")
        self.assertEqual(code, pz.EXIT_FAILED, lines)
        self.assertEqual(files_of(self.pack), before)
        self.assert_no_staging()

    def test_failed_restore_keeps_the_originals(self) -> None:
        self.set_up_replacement()
        real = pz.publish

        def publish_that_breaks(source: Path, target: Path) -> None:
            if "antes" in source.parts:
                raise pz.Failed("the test stops the restore")
            if target == self.pack / "regioes.txt":
                raise pz.Failed("the test stops this publication")
            real(source, target)

        with mock.patch.object(pz, "publish", side_effect=publish_that_breaks):
            code, lines = self.importar(self.zip, "substituir")
        self.assertEqual(code, pz.EXIT_FAILED, lines)
        self.assertIn("antes", lines[-1])
        kept = list((self.pack / "_trabalho").glob("importar-*/antes/botoes/aaaa.png"))
        self.assertEqual(len(kept), 1)
        self.assertEqual(kept[0].read_bytes(), make_png(filter_byte=1))

    def import_refusing(self, refused) -> tuple[int, list[str]]:
        """Runs a replacing import in which every publication to a target that refused() names is refused."""
        real = pz.publish

        def publish_or_refuse(source: Path, target: Path) -> None:
            if refused(target):
                raise pz.Failed("the test refuses this publication")
            real(source, target)

        with mock.patch.object(pz, "publish", side_effect=publish_or_refuse):
            return self.importar(self.zip, "substituir")

    @contextlib.contextmanager
    def stuck_backups(self):
        """shutil.rmtree, except that antes/ stays whole, as when another program holds one of its files open.
        The rest of the folder is removed."""
        real = shutil.rmtree

        def rmtree(path, ignore_errors: bool = False) -> None:
            folder = Path(path)
            if folder.name == pz.BACKUP_FOLDER:
                return
            if not (folder / pz.BACKUP_FOLDER).is_dir():
                real(path, ignore_errors=ignore_errors)
                return
            for child in folder.iterdir():
                if child.name == pz.BACKUP_FOLDER:
                    continue
                if child.is_dir():
                    real(child, ignore_errors=True)
                else:
                    with contextlib.suppress(OSError):
                        child.unlink()

        with mock.patch.object(shutil, "rmtree", new=rmtree):
            yield

    def test_failed_rename_and_a_stuck_original_do_not_undo_a_complete_import(self) -> None:
        # The rename of antes/ to feito/ fails, and antes/ cannot be removed. The marker completo says the import
        # is complete, so no later run puts the old files back.
        self.set_up_replacement()
        with self.stuck_backups():
            code, lines = self.import_refusing(lambda target: target.name == pz.DONE_FOLDER)
            self.assertEqual(code, pz.EXIT_OK, lines)
            folders = list((self.pack / "_trabalho").glob("importar-*"))
            self.assertEqual(len(folders), 1)
            self.assertTrue((folders[0] / pz.DONE_MARK).is_file())
            self.assertTrue((folders[0] / "antes" / "botoes" / "aaaa.png").is_file())
            before = files_of(self.pack)
            code, lines = self.run_cli("examinar", self.zip)
            self.assertEqual(code, pz.EXIT_OK, lines)
            self.assertFalse(any(line.startswith("recovered=") for line in lines), lines)
            self.assertEqual(files_of(self.pack), before)
            code, lines = self.importar(self.zip, "substituir")
            self.assertEqual(code, pz.EXIT_OK, lines)
            self.assertFalse(any(line.startswith("recovered=") for line in lines), lines)
            self.assertEqual(BOTAO.path(self.pack).read_bytes(), make_png())
        code, lines = self.importar(self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assert_no_staging()

    def test_failed_rename_is_covered_by_the_marker(self) -> None:
        self.set_up_replacement()
        code, lines = self.import_refusing(lambda target: target.name == pz.DONE_FOLDER)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertEqual(BOTAO.path(self.pack).read_bytes(), make_png())
        self.assert_no_staging()

    def test_failed_rename_and_failed_marker_roll_the_import_back(self) -> None:
        # status.txt is rewritten before the import is marked complete, so the rollback must put it back too.
        self.set_up_replacement()
        before = files_of(self.pack)
        code, lines = self.import_refusing(lambda target: target.name in (pz.DONE_FOLDER, pz.DONE_MARK))
        self.assertEqual(code, pz.EXIT_FAILED, lines)
        self.assertEqual(files_of(self.pack), before)
        self.assert_no_staging()

    def test_extraction_refuses_a_zip_changed_after_the_check(self) -> None:
        self.make_source_zip((BOTAO, make_png()))
        check = pz.check_zip(self.zip, list(CATALOGO), self.pack)
        make_zip(self.zip, [("botoes/aaaa.png", make_png(filter_byte=1))], manifest=manifest_bytes(1))
        with self.assertRaisesRegex(pz.Refused, "changed while"):
            pz.extract_to(self.zip, check, [BOTAO], self.root / "staging", pz.Cancel(self.pack))

    def test_busy_target_is_retried_until_it_is_free(self) -> None:
        source = self.root / "novo.png"
        source.write_bytes(b"new")
        target = self.root / "alvo.png"
        target.write_bytes(b"old")
        self.patch_constant("REPLACE_WAIT_SECONDS", 0)
        real_replace = os.replace
        tries: list[Path] = []

        def busy_twice(src, dst) -> None:
            tries.append(dst)
            if len(tries) <= 2:
                raise PermissionError("the file is in use")
            real_replace(src, dst)

        with mock.patch.object(pz.os, "replace", side_effect=busy_twice):
            pz.publish(source, target)
        self.assertEqual(len(tries), 3)
        self.assertEqual(target.read_bytes(), b"new")

    def test_target_busy_for_good_fails(self) -> None:
        source = self.root / "novo.png"
        source.write_bytes(b"new")
        target = self.root / "alvo.png"
        target.write_bytes(b"old")
        self.patch_constant("REPLACE_WAIT_SECONDS", 0)
        self.patch_constant("REPLACE_TRIES", 3)
        with mock.patch.object(pz.os, "replace", side_effect=PermissionError("in use")) as replace:
            with self.assertRaisesRegex(pz.Failed, "in use"):
                pz.publish(source, target)
        self.assertEqual(replace.call_count, 3)
        self.assertEqual(target.read_bytes(), b"old")

    def test_runs_leave_the_generator_cancel_request_alone(self) -> None:
        self.make_source_zip((BOTAO, make_png()))
        generator = self.pack / "_trabalho" / "cancelar"
        generator.parent.mkdir(parents=True)
        generator.write_bytes(b"")
        self.write_image(self.pack, BOTAO, make_png())
        code, lines = self.run_cli("exportar", self.root / "saida.zip")
        self.assertEqual(code, pz.EXIT_OK, lines)
        code, lines = self.run_cli("examinar", self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        code, lines = self.importar(self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        held = self.trava()
        self.assertTrue(held.acquire())
        self.addCleanup(held.release)
        code, lines = self.importar(self.zip)
        self.assertEqual(code, pz.EXIT_BUSY, lines)
        self.assertTrue(generator.exists())

    def test_leftover_staging_folder_is_removed(self) -> None:
        self.make_source_zip((BOTAO, make_png()))
        leftover = self.pack / "_trabalho" / "importar-999-1"
        (leftover / "botoes").mkdir(parents=True)
        (leftover / "botoes" / "aaaa.png").write_bytes(b"junk")
        code, lines = self.importar(self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertFalse(leftover.exists())
        self.assert_no_staging()

    def test_staging_folder_of_a_run_still_going_is_kept(self) -> None:
        self.make_source_zip((BOTAO, make_png()))
        running = self.pack / "_trabalho" / "importar-997-1"
        (running / "botoes").mkdir(parents=True)
        (running / "botoes" / "aaaa.png").write_bytes(b"in progress")
        run_lock = pz.FolderLock(running / pz.RUN_LOCK_FILE)
        self.assertTrue(run_lock.acquire())
        self.addCleanup(run_lock.release)
        code, lines = self.importar(self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        # Windows cannot delete the locked file, so the folder would survive a sweep that ignores the lock;
        # the file that is not locked shows the sweep did not run.
        self.assertEqual((running / "botoes" / "aaaa.png").read_bytes(), b"in progress")


# Runs an import in a child that dies, with no cleanup at all, after a number of publications (or, with -1,
# when it starts to remove the staging folder), as a killed process does.
KILLED_IMPORT = """
import os, sys
sys.path.insert(0, sys.argv[1])
from pathlib import Path
import pacote_zip as pz
pz.MANIFEST, pz.REGIONS = Path(sys.argv[2]), Path(sys.argv[3])
left, real = [int(sys.argv[4])], pz.publish
def publish(source, target):
    if left[0] == 0:
        os._exit(9)
    left[0] -= 1
    real(source, target)
if left[0] < 0:
    pz.shutil.rmtree = lambda *args, **kwargs: os._exit(9)
else:
    pz.publish = publish
pz.main(["importar", "--pacote", sys.argv[5], "--zip", sys.argv[6], "--modo", "substituir"])
"""


class RecoveryTests(PackTestCase):
    """An import killed while it wrote into the folder is undone by the next run."""

    OLD_REGIONS = b"version 0\n"

    def set_up_replacement(self, pack: Path | None = None) -> Path:
        """A zip with BOTAO and a new ICONE; a folder whose BOTAO, regioes.txt and status.txt are older."""
        pack = pack or self.pack
        source = self.root / "origem"
        self.write_image(source, BOTAO, make_png())
        self.write_image(source, ICONE, make_png(mark=2))
        self.export_of(source, self.zip)
        self.write_image(pack, BOTAO, make_png(filter_byte=1))
        (pack / "regioes.txt").write_bytes(self.OLD_REGIONS)
        (pack / "_trabalho").mkdir()
        (pack / "_trabalho" / "status.txt").write_text("state=done\nrecipe=1\n", encoding="utf-8")
        return pack

    def kill_import(self, after: int, pack: Path | None = None) -> None:
        done = subprocess.run(
            [sys.executable, "-I", "-B", "-c", KILLED_IMPORT, str(HERE), str(self.catalog), str(self.regions),
             str(after), str(pack or self.pack), str(self.zip)], capture_output=True, timeout=120)
        self.assertEqual(done.returncode, 9, done.stdout + done.stderr)

    def assert_originals(self, pack: Path | None = None) -> None:
        pack = pack or self.pack
        self.assertEqual(BOTAO.path(pack).read_bytes(), make_png(filter_byte=1))
        self.assertEqual((pack / "regioes.txt").read_bytes(), self.OLD_REGIONS)
        self.assertEqual(list((pack / "_trabalho").glob("importar-*")), [])

    def test_import_killed_at_any_step_is_recovered(self) -> None:
        # 2: BOTAO is in antes/; 3: the new one is in place; 4 and 5: the same for regioes.txt; 6: status.txt
        # is written and the import is not yet marked complete.
        for after in range(2, 7):
            with self.subTest(after=after):
                pack = self.set_up_replacement(self.root / f"morto-{after}")
                self.kill_import(after, pack)
                code, lines = self.run_cli("examinar", self.zip, pack)
                self.assertEqual(code, pz.EXIT_OK, lines)
                self.assertTrue(any(line.startswith("recovered=") for line in lines), lines)
                self.assertIn("different=1", lines)
                self.assert_originals(pack)

    def test_import_and_export_recover_too(self) -> None:
        self.set_up_replacement()
        self.kill_import(2)
        code, lines = self.importar(self.zip, "completar")
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertIn("recovered=1", lines)
        self.assertEqual(BOTAO.path(self.pack).read_bytes(), make_png(filter_byte=1))
        other = self.set_up_replacement(self.root / "outra")
        self.kill_import(2, other)
        code, lines = self.run_cli("exportar", self.root / "saida.zip", other)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assert_originals(other)

    def test_recovery_keeps_the_published_copy_and_fixes_the_recipe(self) -> None:
        # An old icon (recipe 1) is replaced by one of recipe 2, and the import is killed after it wrote status.txt
        # with recipe 2. The recovery puts the old icon back, so status.txt must name recipe 1 again.
        self.set_up_replacement()
        self.write_image(self.pack, ICONE, make_png(mark=1, filter_byte=1))
        self.kill_import(7)
        status = self.pack / "_trabalho" / "status.txt"
        self.assertIn("recipe=2\n", status.read_text(encoding="utf-8"))
        code, lines = self.run_cli("examinar", self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assert_originals()
        self.assertEqual(ICONE.path(self.pack).read_bytes(), make_png(mark=1, filter_byte=1))
        self.assertIn("recipe=1\n", status.read_text(encoding="utf-8"))
        kept = list((self.pack / "_trabalho" / "recuperados").glob("importar-*/botoes/aaaa.png"))
        self.assertEqual([path.read_bytes() for path in kept], [make_png()])
        kept = list((self.pack / "_trabalho" / "recuperados").glob("importar-*/icones/cccc.png"))
        self.assertEqual([path.read_bytes() for path in kept], [make_png(mark=2)])

    def test_recovery_never_overwrites_a_file_already_in_recuperados(self) -> None:
        self.set_up_replacement()
        self.kill_import(3)  # the new BOTAO is in place, and the original is in antes/
        folders = list((self.pack / "_trabalho").glob("importar-*"))
        self.assertEqual(len(folders), 1)
        earlier = self.pack / "_trabalho" / "recuperados" / folders[0].name / "botoes" / "aaaa.png"
        earlier.parent.mkdir(parents=True)
        earlier.write_bytes(b"from an earlier recovery")
        code, lines = self.run_cli("examinar", self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assert_originals()
        self.assertEqual(earlier.read_bytes(), b"from an earlier recovery")
        self.assertEqual(earlier.with_name("aaaa.1.png").read_bytes(), make_png())

    def test_recovery_keeps_a_file_made_since_the_kill(self) -> None:
        self.set_up_replacement()
        self.kill_import(2)
        self.write_image(self.pack, BOTAO, make_png(filter_byte=2))
        code, lines = self.run_cli("examinar", self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assert_originals()
        kept = list((self.pack / "_trabalho" / "recuperados").glob("importar-*/botoes/aaaa.png"))
        self.assertEqual([path.read_bytes() for path in kept], [make_png(filter_byte=2)])

    def test_complete_import_killed_before_its_cleanup_is_not_undone(self) -> None:
        self.set_up_replacement()
        self.kill_import(-1)
        code, lines = self.importar(self.zip, "completar")
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertFalse(any(line.startswith("recovered=") for line in lines), lines)
        self.assertEqual(BOTAO.path(self.pack).read_bytes(), make_png())
        self.assert_no_staging()

    def test_recovery_that_fails_stops_the_run_and_is_tried_again(self) -> None:
        self.set_up_replacement()
        self.kill_import(5)
        real = pz.publish

        def disk_fails_for_the_image(source: Path, target: Path) -> None:
            if "antes" in source.parts and source.name == "aaaa.png":
                raise OSError("disk failure")
            real(source, target)

        with mock.patch.object(pz, "publish", side_effect=disk_fails_for_the_image):
            code, lines = self.importar(self.zip, "substituir")
        self.assertEqual(code, pz.EXIT_FAILED, lines)
        self.assertIn("could not be put back", lines[-1])
        self.assertNotIn("stage=publish", lines)
        self.assertEqual(len(list((self.pack / "_trabalho").glob("importar-*/antes/botoes/aaaa.png"))), 1)
        code, lines = self.run_cli("examinar", self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assert_originals()

    def test_originals_that_cannot_be_listed_are_kept(self) -> None:
        self.set_up_replacement()
        self.kill_import(3)
        with mock.patch.object(pz, "files_under", side_effect=OSError("disk failure")):
            code, lines = self.run_cli("examinar", self.zip)
        self.assertEqual(code, pz.EXIT_FAILED, lines)
        self.assertEqual(len(list((self.pack / "_trabalho").glob("importar-*/antes/botoes/aaaa.png"))), 1)

    def test_recovery_waits_for_a_busy_folder(self) -> None:
        self.set_up_replacement()
        self.kill_import(2)
        held = pz.FolderLock(self.pack / "_trabalho" / pz.LOCK_FILE)
        self.assertTrue(held.acquire())
        self.addCleanup(held.release)
        before = snapshot(self.pack)
        for code, lines in (self.run_cli("examinar", self.zip), self.importar(self.zip)):
            self.assertEqual(code, pz.EXIT_BUSY, lines)
        self.assertEqual(snapshot(self.pack), before)

    def test_originals_of_a_run_still_going_are_left_alone(self) -> None:
        running = self.pack / "_trabalho" / "importar-996-1"
        kept = running / "antes" / "botoes" / "aaaa.png"
        kept.parent.mkdir(parents=True)
        kept.write_bytes(b"original")
        run_lock = pz.FolderLock(running / pz.RUN_LOCK_FILE)
        self.assertTrue(run_lock.acquire())
        self.addCleanup(run_lock.release)
        good_zip(self.zip, [("botoes/aaaa.png", make_png())])
        code, lines = self.importar(self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertEqual(kept.read_bytes(), b"original")

    def test_staging_folder_is_created_and_locked_under_the_folder_lock(self) -> None:
        good_zip(self.zip, [("botoes/aaaa.png", make_png())])
        real = pz.take_lock
        seen: list[tuple[bool, bool]] = []

        def watched(path: Path):
            if path.name != pz.RUN_LOCK_FILE:
                return real(path)
            other = pz.FolderLock(self.pack / "_trabalho" / pz.LOCK_FILE)
            free = other.acquire()
            other.release()
            seen.append((free, path.parent.exists()))
            return real(path)

        with mock.patch.object(pz, "take_lock", side_effect=watched):
            code, lines = self.importar(self.zip)
        self.assertEqual(code, pz.EXIT_OK, lines)
        self.assertEqual(seen, [(False, False)])


class RecipeRuleTests(unittest.TestCase):
    """pack_recipe: the recipe of a zip or folder from its marks, and recipe_state against RECEITA_PACOTE."""

    def test_the_oldest_mark_is_the_recipe_unless_it_is_the_mark(self) -> None:
        self.assertEqual(pz.pack_recipe([1, 2], True, 3), 1)
        self.assertEqual(pz.pack_recipe([4, 2], False, 2), 2)
        self.assertEqual(pz.pack_recipe([4], False, 2), 4)

    def test_without_marks_the_fallback_is_the_recipe(self) -> None:
        self.assertEqual(pz.pack_recipe([], False, 1), 1)
        self.assertEqual(pz.pack_recipe([], True, 2), pz.RECEITA_PACOTE)

    def test_the_mark_is_the_package_recipe_only_when_every_image_is_there(self) -> None:
        self.assertEqual(pz.pack_recipe([2, 2], True, 1), pz.RECEITA_PACOTE)
        self.assertEqual(pz.pack_recipe([2, 2], False, 1), pz.RECEITA_MARCA)

    def test_recipe_state_compares_with_the_package_recipe(self) -> None:
        self.assertEqual(pz.recipe_state(pz.RECEITA_MARCA), "older")
        self.assertEqual(pz.recipe_state(pz.RECEITA_PACOTE), "current")
        self.assertEqual(pz.recipe_state(pz.RECEITA_PACOTE + 1), "newer")


class CatalogTests(unittest.TestCase):
    def test_real_catalogue_lists_every_image_of_its_total_once(self) -> None:
        total = catalogue_total()
        items = pz.load_items(HERE / "pacote.json")
        self.assertEqual(len(items), total)
        self.assertEqual(len({item.name for item in items}), total)


class CommandLineTests(unittest.TestCase):
    """Runs the script the way the launcher does: python -I -X utf8 pacote_zip.py <comando> ..."""

    def run_script(self, *args: str) -> tuple[int, list[str]]:
        done = subprocess.run(
            [sys.executable, "-I", "-X", "utf8", str(HERE / "pacote_zip.py"), *args],
            capture_output=True, text=True, encoding="utf-8", timeout=120,
        )
        return done.returncode, done.stdout.splitlines()

    def test_missing_argument_is_reported_in_the_protocol(self) -> None:
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
            code, lines = self.run_script("exportar", "--pacote", tmp)
        self.assertEqual(code, pz.EXIT_FAILED)
        self.assertTrue(lines[-1].startswith("error="), lines)

    def test_real_catalogue_export_and_examine(self) -> None:
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
            root = Path(tmp)
            pack = root / "pacote"
            aaaa = pz.Item("botoes", "19492ee6106f0e77", (22, 22))
            aaaa.path(pack).parent.mkdir(parents=True)
            aaaa.path(pack).write_bytes(make_png(96, 96))
            zip_path = root / "pack.zip"
            code, lines = self.run_script("exportar", "--pacote", str(pack), "--zip", str(zip_path))
            self.assertEqual(code, pz.EXIT_OK, lines)
            self.assertIn("images=1", lines)
            self.assertIn(f"missing={catalogue_total() - 1}", lines)
            code, lines = self.run_script("examinar", "--pacote", str(root / "vazia"), "--zip", str(zip_path))
            self.assertEqual(code, pz.EXIT_OK, lines)
            self.assertIn("new=1", lines)
            self.assertIn("recipe_state=older", lines)  # no marked image and no run record: recipe 1
            self.assertEqual(lines[-1], "result=ok")


if __name__ == "__main__":
    unittest.main()
