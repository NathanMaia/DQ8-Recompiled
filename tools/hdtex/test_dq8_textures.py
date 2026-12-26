"""Tests for dq8_textures. Synthetic data, plus a check of pacote.json against the game
data in gamedata/Extracted_Usa. That check skips when the game data is not there."""

from __future__ import annotations

import hashlib
import json
import os
import struct
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import dq8_textures as dt  # noqa: E402


def gradient16() -> bytes:
    """The 16x16 gradient of testFixedKeys in texture_pack_tests.cpp."""
    out = bytearray(16 * 16 * 4)
    for y in range(16):
        for x in range(16):
            t = (y * 16 + x) * 4
            out[t:t + 4] = bytes((x * 16, y * 16, (x ^ y) * 16, 0x80))
    return bytes(out)


def zeros(width: int, height: int) -> bytes:
    return bytes(width * height * 4)


def build_tim2(width: int, height: int, image: bytes, clut: bytes) -> bytes:
    """A TIM2 record with one 8-bit RGBA32 picture: image first, CLUT after."""
    header = b"TIM2" + bytes((3, 0)) + struct.pack("<H", 1) + bytes(8)
    pic = struct.pack("<IIIHH", 0, 1024, width * height, 48, 256)
    pic += struct.pack("<BBBBHH", 0, 1, 3, 5, width, height)
    pic += struct.pack("<QQII", 0, 0, 0, 0)
    return header + pic + image + clut


def build_im3(entries: list[tuple[str, bytes]]) -> bytes:
    """An IM3 block: 16-byte header, 64-byte entries, then the TIM2 records."""
    head = b"IM3\x00" + struct.pack("<III", 0x10, len(entries), 0)
    pos = 16 + 64 * len(entries)
    directory = b""
    records = b""
    for name, record in entries:
        padded = record + b"\x00" * (-len(record) % 16)
        directory += name.encode("ascii").ljust(32, b"\x00")
        directory += struct.pack("<8I", 0x40, pos, 1, 0, 0, len(padded), 5, 0)
        records += padded
        pos += len(padded)
    return head + directory + records


def palette_rgba(index: int) -> bytes:
    return bytes((index, 255 - index, index // 2, 0x80))


def clut_bytes() -> bytes:
    return b"".join(palette_rgba(i) for i in range(256))


def encode_t8(indices: list[int], width: int, height: int) -> bytes:
    """Store palette indices in the disc order; the decoder must undo this."""
    image = bytearray(width * height)
    for y in range(height):
        for x in range(width):
            image[dt.t8_offset(x, y, width)] = dt.csm1_index(indices[y * width + x])
    return bytes(image)


class RegionKeyTests(unittest.TestCase):
    """Port check against the fixed vectors of testFixedKeys."""

    def test_tile_hash_of_gradient(self):
        self.assertEqual(dt._tile_hash(gradient16(), 16, 16, 0, 0),
                         0xbef2c82c47653f60)

    def test_fixed_keys(self):
        self.assertEqual(dt.region_key(gradient16(), 16, 16), "d22ab6e5146d3eda")
        self.assertEqual(dt.region_key(zeros(16, 16), 16, 16), "befca7a065b78518")
        self.assertEqual(dt.region_key(zeros(16, 32), 16, 32), "5bedec262a024077")
        self.assertEqual(dt.region_key(zeros(32, 16), 32, 16), "76379ae505cf40d7")
        self.assertEqual(dt.region_key(b"", 0, 0), "47fe0d7eaf8e51e3")

    def test_same_art_at_other_place_keeps_key(self):
        width = 64
        texture = bytearray(width * width * 4)
        state = 7
        for i in range(len(texture)):
            state = (state * 1664525 + 1013904223) & 0xFFFFFFFF
            texture[i] = state >> 24
        moved = bytearray(texture)
        for y in range(16):
            src = y * width * 4
            dst = (48 + y) * width * 4 + 32 * 4
            moved[dst:dst + 64] = texture[src:src + 64]
        home = self._crop(bytes(texture), width, 0, 0, 16, 16)
        away = self._crop(bytes(moved), width, 32, 48, 16, 16)
        self.assertEqual(home, away)
        self.assertEqual(dt.region_key(home, 16, 16), dt.region_key(away, 16, 16))

    @staticmethod
    def _crop(texture: bytes, width: int, x0: int, y0: int, w: int, h: int) -> bytes:
        out = bytearray()
        for y in range(h):
            start = ((y0 + y) * width + x0) * 4
            out += texture[start:start + w * 4]
        return bytes(out)

    def test_one_texel_change_moves_key(self):
        width, height = 20, 18
        base = bytearray(width * height * 4)
        for i in range(0, len(base), 4):
            base[i:i + 4] = bytes((i & 0xFF, (i >> 3) & 0xFF, 0x33, 0x40 + (i >> 4) % 64))
        key = dt.region_key(bytes(base), width, height)
        for texel in range(width * height):
            changed = bytearray(base)
            changed[texel * 4 + 3] ^= 0x01
            self.assertNotEqual(dt.region_key(bytes(changed), width, height), key,
                                "alpha of texel %d did not move the key" % texel)


class AlphaTests(unittest.TestCase):
    def test_gs_to_png_alpha(self):
        rgba = bytes((1, 2, 3, 0, 4, 5, 6, 1, 7, 8, 9, 64, 10, 11, 12, 127, 13, 14, 15, 128))
        out = dt.gs_to_png_alpha(rgba)
        self.assertEqual([out[i] for i in range(3, len(out), 4)], [0, 2, 128, 254, 255])
        self.assertEqual(out[0:3], bytes((1, 2, 3)))

    def test_png_to_gs_alpha_inverts_capture_alpha(self):
        gs = bytes((0, 1, 64, 127, 128))
        png = dt.gs_to_png_alpha(b"".join(bytes((0, 0, 0, a)) for a in gs))
        back = dt.png_to_gs_alpha(png)
        self.assertEqual([back[i] for i in range(3, len(back), 4)], list(gs))


class SwizzleTests(unittest.TestCase):
    def test_csm1_is_an_involution_and_permutation(self):
        mapped = [dt.csm1_index(i) for i in range(256)]
        self.assertEqual(sorted(mapped), list(range(256)))
        self.assertEqual([dt.csm1_index(m) for m in mapped], list(range(256)))

    def test_csm1_swaps_bits_3_and_4_only(self):
        self.assertEqual(dt.csm1_index(8), 16)
        self.assertEqual(dt.csm1_index(16), 8)
        self.assertEqual(dt.csm1_index(24), 24)
        self.assertEqual(dt.csm1_index(3), 3)
        self.assertEqual(dt.csm1_index(0xE7), 0xE7)


class LayoutTests(unittest.TestCase):
    def test_offsets_are_a_bijection(self):
        for width in (16, 64, 256, 512):
            for height in (4, 8, 12):
                offs = sorted(dt.t8_offset(x, y, width)
                              for y in range(height) for x in range(width))
                self.assertEqual(offs, list(range(width * height)),
                                 "%dx%d is not a bijection" % (width, height))

    def test_known_offsets_width_512(self):
        w = 512
        self.assertEqual(dt.t8_offset(1, 0, w), 4)      # x0 -> bit 2
        self.assertEqual(dt.t8_offset(2, 0, w), 8)      # x1 -> bit 3
        self.assertEqual(dt.t8_offset(4, 0, w), 16)     # x2 -> bit 4
        self.assertEqual(dt.t8_offset(8, 0, w), 2)      # x3 -> bit 1
        self.assertEqual(dt.t8_offset(16, 0, w), 32)    # x4 -> bit 5
        self.assertEqual(dt.t8_offset(0, 1, w), 1024)   # y0 -> bit 10
        self.assertEqual(dt.t8_offset(0, 2, w), 1 + 16)  # y1 -> bit 0, and y1 ^ x2 -> bit 4
        self.assertEqual(dt.t8_offset(0, 4, w), 2048 + 16)  # band 1, parity term

    def test_known_offsets_width_256(self):
        w = 256
        self.assertEqual(dt.t8_offset(16, 0, w), 32)
        self.assertEqual(dt.t8_offset(128, 0, w), 256)  # x7 -> bit 8
        self.assertEqual(dt.t8_offset(0, 1, w), 512)    # y0 -> bit 9
        self.assertEqual(dt.t8_offset(0, 4, w), 1024 + 16)

    def test_rejects_widths_that_are_not_powers_of_two(self):
        with self.assertRaises(dt.Dq8TextureError):
            dt.t8_offset(0, 0, 100)

    def test_decode_applies_layout_and_csm1(self):
        width, height = 16, 4
        image = bytearray(width * height)
        image[dt.t8_offset(1, 0, width)] = 8   # csm1(8) = 16 picks palette 16
        image[dt.t8_offset(2, 3, width)] = 5   # csm1(5) = 5
        gs = dt.decode_t8(bytes(image), clut_bytes(), width, height)
        self.assertEqual(gs[4:8], palette_rgba(16))
        self.assertEqual(gs[(3 * width + 2) * 4:(3 * width + 2) * 4 + 4], palette_rgba(5))
        self.assertEqual(gs[0:4], palette_rgba(0))


class ContainerTests(unittest.TestCase):
    def setUp(self):
        self.w, self.h = 32, 8
        self.idx_a = [(x * 7 + y * 13) & 0xFF for y in range(self.h) for x in range(self.w)]
        self.idx_b = [(x * 3 + y * 5 + 1) & 0xFF for y in range(self.h) for x in range(self.w)]
        image_a = encode_t8(self.idx_a, self.w, self.h)
        image_b = encode_t8(self.idx_b, self.w, self.h)
        self.rec_a = build_tim2(self.w, self.h, image_a, clut_bytes())
        self.rec_b = build_tim2(self.w, self.h, image_b, clut_bytes())
        self.block = build_im3([("tex_a", self.rec_a), ("tex_b", self.rec_b)])
        self.container = b"\x11" * 37 + self.block + b"\x22" * 20

    def expected_gs(self, idx: list[int]) -> bytes:
        return b"".join(palette_rgba(p) for p in idx)

    def test_im3_directory_and_tim2_are_found(self):
        blocks = list(dt.iter_im3_blocks(self.container))
        self.assertEqual(len(blocks), 1)
        base, entries = blocks[0]
        self.assertEqual(base, 37)
        self.assertEqual([e.name for e in entries], ["tex_a", "tex_b"])

    def test_refs_decode_to_the_stored_palette_indices(self):
        refs = dt.refs_in_container("menu/test.pak", 5000, self.container)
        self.assertEqual([r.name for r in refs], ["tex_a", "tex_b"])
        self.assertEqual((refs[0].width, refs[0].height), (self.w, self.h))
        record = self.container[refs[0].offset:refs[0].offset + refs[0].size]
        width, height, gs = dt.decode_picture(record)
        self.assertEqual((width, height), (self.w, self.h))
        self.assertEqual(gs, self.expected_gs(self.idx_a))
        self.assertEqual(refs[1].container_offset, 5000)

    def test_garbage_after_magic_is_not_a_directory(self):
        bogus = b"IM3\x00" + struct.pack("<III", 0x10, 2, 0) + b"\x00" * 128
        self.assertEqual(list(dt.iter_im3_blocks(bogus)), [])

    def test_map_selection_and_inventory_groups(self):
        base = dict(container_offset=0, container_size=0, offset=0, size=0,
                    image_type=5, clut_type=3)
        navi = dt.TextureRef("menu/navi_frm/c02_navi.pak", name="c02_navi1",
                             width=512, height=448, **base)
        other = dt.TextureRef("menu/navi_frm/c02_navi.pak", name="navimark02",
                              width=128, height=128, **base)
        self.assertTrue(dt.is_map_ref(navi))
        self.assertFalse(dt.is_map_ref(other))
        self.assertEqual(dt.inventory_group(
            dt.TextureRef("menu/csn_1.pak", name="nmlcmd3", width=256, height=256, **base)),
            "painel nmlcmd")
        self.assertEqual(dt.inventory_group(
            dt.TextureRef("map/c01/c01i01.nav", name="nabibase", width=64, height=64, **base)),
            "nabibase")
        self.assertEqual(dt.inventory_group(
            dt.TextureRef("menu/wmap/b01.img", name="b01", width=512, height=448, **base)),
            "mapa-mundi")
        self.assertIsNone(dt.inventory_group(
            dt.TextureRef("menu/ctrl.img", name="ctrl_g1", width=256, height=128, **base)))


class CaptureCompareTests(unittest.TestCase):
    def test_capture_check_counts_differing_texels(self):
        from PIL import Image

        width, height = 8, 4
        gs = bytes(b for i in range(width * height) for b in (i, 255 - i, 9, 0x40))
        png_alpha = dt.gs_to_png_alpha(gs)
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "cap.png")
            Image.frombytes("RGBA", (width, height), png_alpha).save(path)
            diff, key = dt.capture_mismatches(gs, width, height, path)
            self.assertEqual(diff, 0)
            self.assertEqual(key, dt.region_key(gs, width, height))
            changed = bytearray(png_alpha)
            changed[0] ^= 1
            Image.frombytes("RGBA", (width, height), bytes(changed)).save(path)
            diff, key = dt.capture_mismatches(gs, width, height, path)
            self.assertEqual(diff, 1)
            self.assertNotEqual(key, dt.region_key(gs, width, height))


def build_tim2_typed(width: int, height: int, image: bytes, image_type: int,
                     clut: bytes, clut_colours: int) -> bytes:
    """A TIM2 record with one picture of any type; clut may be empty."""
    header = b"TIM2" + bytes((3, 0)) + struct.pack("<H", 1) + bytes(8)
    pic = struct.pack("<IIIHH", 0, len(clut), len(image), 48, clut_colours)
    pic += struct.pack("<BBBBHH", 0, 1, 3 if clut else 0, image_type, width, height)
    pic += struct.pack("<QQII", 0, 0, 0, 0)
    return header + pic + image + clut


class FormatTests(unittest.TestCase):
    """4-bit pictures, stored order and direct colour. Synthetic data."""

    def test_t4_transfer_is_a_bijection(self):
        for width, height in ((64, 64), (128, 128), (256, 128)):
            tab = dt._t4_table(width, height)
            self.assertTrue(all(k >= 0 for k in tab), (width, height))
            self.assertEqual(sorted(tab), list(range(width * height)), (width, height))

    def test_t4_round_trip_through_the_transfer(self):
        width, height = 64, 64
        tab = dt._t4_table(width, height)
        indices = [(i * 5 + i // 7) & 15 for i in range(width * height)]
        image = bytearray(width * height // 2)
        for texel, k in enumerate(tab):
            image[k >> 1] |= indices[texel] << (4 if k & 1 else 0)
        clut = b"".join(palette_rgba(i) for i in range(16))
        gs = dt.decode_t4(bytes(image), clut, width, height)
        self.assertEqual(gs, b"".join(palette_rgba(i) for i in indices))

    def test_t4_stored_order_is_low_nibble_first(self):
        clut = b"".join(palette_rgba(i) for i in range(16))
        gs = dt.decode_t4_linear(bytes([0x21, 0xF0, 0x43, 0x65]), clut, 4, 2)
        self.assertEqual(gs, b"".join(palette_rgba(i) for i in (1, 2, 0, 15, 3, 4, 5, 6)))

    def test_t8_stored_order_applies_csm1(self):
        image = bytes(range(32))
        gs = dt.decode_t8_linear(image, clut_bytes(), 16, 2)
        self.assertEqual(gs, b"".join(palette_rgba(dt.csm1_index(i)) for i in range(32)))

    def test_rgb24_and_rgba32_pictures(self):
        rgb = bytes((10, 20, 30, 40, 50, 60))
        self.assertEqual(dt.decode_record(build_tim2_typed(2, 1, rgb, 2, b"", 0)),
                         (2, 1, bytes((10, 20, 30, 0x80, 40, 50, 60, 0x80))))
        rgba = bytes((1, 2, 3, 0x40, 4, 5, 6, 0x80))
        self.assertEqual(dt.decode_record(build_tim2_typed(2, 1, rgba, 3, b"", 0)),
                         (2, 1, rgba))

    def test_decode_record_modes(self):
        width, height = 64, 64
        image = bytes((i * 37) & 0xFF for i in range(width * height // 2))
        clut16 = b"".join(palette_rgba(i) for i in range(16))
        rec = build_tim2_typed(width, height, image, 4, clut16, 16)
        self.assertEqual(dt.decode_record(rec, "auto"),
                         (width, height, dt.decode_t4(image, clut16, width, height)))
        self.assertEqual(dt.decode_record(rec, "linear")[2],
                         dt.decode_t4_linear(image, clut16, width, height))
        with self.assertRaises(dt.Dq8TextureError):
            dt.decode_record(rec, "nada")

    def test_8bit_record_through_decode_record(self):
        width, height = 16, 4
        image = encode_t8([(x + y) & 0xFF for y in range(height) for x in range(width)],
                          width, height)
        rec = build_tim2(width, height, image, clut_bytes())
        self.assertEqual(dt.decode_record(rec), dt.decode_picture(rec))


# ---------------------------------------------------------------------------
# pacote.json: the approved HD package as recipes over the game data

HERE_PACOTE = HERE / "pacote.json"
GAME = HERE.parents[2] / "Extracted_Usa"
MODS = GAME / "mods" / "textures"
EXCLUIDAS = {
    ("paineis", "1eedbd2a6a99d79e"), ("paineis", "76f3fa6618438bf4"),
    ("paineis", "e986ac9c4c3becbd"), ("paineis", "f3b0735207ea53f7"),
    ("paineis", "f3ced21047b280fd"), ("moedas", "b0dfc9ea2967d6a6"),
}
ETAPAS = {"icones": 1, "retratos": 1, "botoes": 1, "moedas": 1,
          "glifos": 2, "paineis": 2, "mapas": 3, "mapaicones": 3, "marcador": 3}
REGIOES_ANTES_SHA256 = "4b8a20214a1458aafcf0ea02c1078e3456b4dc51e612d1284e5f90034aeff6b4"


def carregar_pacote() -> dict:
    return json.loads(HERE_PACOTE.read_text(encoding="utf-8"))


class PacoteEstruturaTests(unittest.TestCase):
    """pacote.json without the game data."""

    @classmethod
    def setUpClass(cls):
        cls.doc = carregar_pacote()

    def test_total_unique_and_exclusions(self):
        imagens = self.doc["imagens"]
        self.assertEqual(self.doc["total"], 853)
        self.assertEqual(len(imagens), 853)
        pares = [(i["grupo"], i["chave"]) for i in imagens]
        self.assertEqual(len(set(pares)), 853)
        self.assertFalse(set(pares) & EXCLUIDAS)
        self.assertEqual({(e["grupo"], e["chave"]) for e in self.doc["excluidas"]}, EXCLUIDAS)

    def test_regioes_state_is_the_one_before_phase_5(self):
        linhas = self.doc["regioes_antes_fase5"]
        self.assertEqual(linhas[0], "version 1")
        self.assertEqual(len(linhas), 33)
        texto = "\r\n".join(linhas) + "\r\n"
        self.assertEqual(hashlib.sha256(texto.encode("utf-8")).hexdigest(),
                         REGIOES_ANTES_SHA256)

    def test_recipes_match_their_declared_grids(self):
        linhas = self.doc["regioes_antes_fase5"]
        for item in self.doc["imagens"]:
            cw, ch = item["tamanho"]
            tex_w, tex_h = item["textura"]
            x, y, w, h = item["retangulo"]
            self.assertEqual(item["etapa"], ETAPAS[item["grupo"]])
            self.assertRegex(item["chave"], r"^[0-9a-f]{16}$")
            self.assertEqual(item["fonte"]["paleta"], "embutida")
            self.assertEqual((w, h), (cw, ch))
            self.assertLessEqual(x + w, tex_w)
            self.assertLessEqual(y + h, tex_h)
            receita = item["receita"]
            self.assertIn(receita["modo"], ("auto", "linear"))
            if receita["tipo"] == "celula":
                campos = linhas[receita["linha_regioes"] - 1].split()
                self.assertEqual(campos[0], item["grupo"])
                gtw, gth, gx, gy, gw, gh, ccw, cch = [int(v) for v in campos[1:9]]
                col, row = receita["celula"]
                self.assertEqual((ccw, cch), (cw, ch))
                self.assertLess(col, gw // ccw)
                self.assertLess(row, gh // cch)
                self.assertEqual([x, y], [gx + col * ccw, gy + row * cch])
            elif receita["tipo"] == "recorte":
                self.assertNotIn("linha_regioes", receita)
            else:
                self.fail("receita desconhecida: %r" % receita)


class PacoteDiscoTests(unittest.TestCase):
    """Recomputes every key of pacote.json from DATA.DAT, without a GPU."""

    @classmethod
    def setUpClass(cls):
        needed = [GAME / "DATA.DAT", GAME / "DATA.HD6", MODS]
        if not all(p.exists() for p in needed):
            raise unittest.SkipTest("dados do jogo ausentes em %s" % GAME)
        cls.doc = carregar_pacote()

    def test_keys_from_disk_match_the_approved_set(self):
        archive = dt.Archive(GAME / "DATA.HD6", GAME / "DATA.DAT")
        containers, refs_por_arquivo, cache = {}, {}, {}
        computadas = set()
        for item in self.doc["imagens"]:
            fonte = item["fonte"]
            modo = item["receita"]["modo"]
            chave_cache = (fonte["arquivo"], fonte["deslocamento"], modo)
            if chave_cache not in cache:
                arquivo = fonte["arquivo"]
                if arquivo not in containers:
                    containers[arquivo] = archive.read_container(arquivo)
                    refs_por_arquivo[arquivo] = dt.refs_in_container(arquivo, 0, containers[arquivo])
                refs = [r for r in refs_por_arquivo[arquivo]
                        if r.name == fonte["entrada"] and r.offset == fonte["deslocamento"]]
                self.assertEqual(len(refs), 1, (arquivo, fonte["entrada"]))
                ref = refs[0]
                registro = containers[arquivo][ref.offset:ref.offset + ref.size]
                cache[chave_cache] = dt.decode_record(registro, modo)
            w, h, gs = cache[chave_cache]
            x, y, cw, ch = item["retangulo"]
            self.assertEqual([w, h], item["textura"], item["chave"])
            recorte = b"".join(gs[((y + r) * w + x) * 4:((y + r) * w + x + cw) * 4]
                               for r in range(ch))
            chave = dt.region_key(recorte, cw, ch)
            self.assertEqual(chave, item["chave"], (item["grupo"], item["fonte"]))
            computadas.add((item["grupo"], chave))
        aprovadas = {(g, p.stem) for g in os.listdir(MODS) if (MODS / g).is_dir()
                     for p in (MODS / g).glob("*.png")}
        esperado = aprovadas - EXCLUIDAS
        self.assertEqual(len(aprovadas), 858)
        self.assertEqual(len(computadas), 853)
        self.assertEqual(computadas, esperado)


if __name__ == "__main__":
    unittest.main()
