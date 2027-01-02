"""Tests for receitas_controles. Synthetic base pictures and the real layers of controles/: no GPU and
no game data. The pictures are 2056 x 1800 RGBA, the size of the mapas pictures of the package.

The tests check what each variant paints, not only that it is made: the face buttons where their layer
is opaque, each platform's own layers, the words that change places on the Xbox and Switch 2 Pro
pads, the PS2 picture of the four keys, and the old PS2 pad that is erased where the pad layer is
transparent.
"""

from __future__ import annotations

import hashlib
import random
import shutil
import tempfile
import threading
import unittest
from pathlib import Path
from unittest import mock

from PIL import Image, ImageChops, ImageDraw

import hdtex_upscale as hu
import receitas_controles as rc
from receitas_comum import Env

TAMANHO = (2056, 1800)
CAIXA = rc.CAIXA
CHAVES = tuple(rc.VARIANTES)
GRUPOS = ("mapas_xbox", "mapas_nintendo")
OPM01, OPM02, OPM03, TORISETSU = "f27d986bc545a8d3", "25674b2394f5ea2e", "86dab6f3f9d84560", "b606bc74f107427a"
CAMADAS = ("ps2-controls.png", "ps2-action.png", "ps2-flight.png",
           "xbox-controls.png", "xbox-action.png", "xbox-flight.png",
           "nintendo-controls.png", "nintendo-action.png", "nintendo-flight.png")
# The end of every finished PNG (see Env.done in receitas_comum).
FIM_PNG = b"IEND\xaeB`\x82"
# The two words that change places on the Xbox and Switch 2 Pro controls screens, in the layer's
# coordinates. The badges are in the layers, so they are not excluded.
EXCLUIDOS_TELA = (
    ("rectangle", (312, 786, 449, 841)),
    ("rectangle", (443, 1254, 580, 1309)),
)
# The eleven discs of the controls screen (centre and radius), as controles.py draws them.
DISCOS = ((820, 392, 66), (1236, 392, 66), (696, 543, 66), (1363, 543, 66), (1408, 695, 66),
          (1424, 847, 66), (1416, 1000, 66), (1363, 1150, 66), (624, 848, 66), (792, 1316, 80),
          (1266, 1316, 80))
COR_PAINEL = (188, 160, 136)  # the colour of the old panel, in the synthetic pictures
PALAVRA_A = (240, 240, 10)    # the word at (312, 786)
PALAVRA_B = (10, 240, 240)    # the word at (443, 1254)
# A 12 x 12 square inside the erased area, where none of the three pad layers paints (checked by the
# tests), so the panel under it must be repainted.
QUADRADO_PS2 = (869, 1050, 881, 1062)
# 8 x 8 squares inside the erased area, one on each side of the pad and one by the D-pad badge, also
# transparent in the three layers.
QUADRADOS_PS2 = (QUADRADO_PS2,) + tuple((x - 4, y - 4, x + 4, y + 4)
                                        for x, y in ((815, 573), (1237, 480), (700, 850)))
MARCA = (255, 0, 255)


def _base(semente: int) -> Image.Image:
    """A synthetic base picture: random rectangles of random colour and alpha (0..254, the range of the
    package) over a transparent background, so the picture is small when it is saved."""
    rng = random.Random(semente)
    im = Image.new("RGBA", TAMANHO, (0, 0, 0, 0))
    desenho = ImageDraw.Draw(im)
    for _ in range(300):
        x0, y0 = rng.randrange(TAMANHO[0]), rng.randrange(TAMANHO[1])
        x1 = min(TAMANHO[0] - 1, x0 + rng.randrange(20, 400))
        y1 = min(TAMANHO[1] - 1, y0 + rng.randrange(20, 300))
        cor = (rng.randrange(256), rng.randrange(256), rng.randrange(256), rng.randrange(255))
        desenho.rectangle((x0, y0, x1, y1), fill=cor)
    return im


def _base_das_palavras() -> Image.Image:
    """A synthetic base with one distinct colour per word the screen swaps, and the panel colour
    everywhere else."""
    im = Image.new("RGBA", TAMANHO, COR_PAINEL + (255,))
    desenho = ImageDraw.Draw(im)
    desenho.rectangle((312, 786, 449, 841), fill=PALAVRA_A + (255,))
    desenho.rectangle((443, 1254, 580, 1309), fill=PALAVRA_B + (255,))
    return im


def _itens(chaves=CHAVES) -> list[dict]:
    return [{"grupo": grupo, "chave": chave, "etapa": 3, "tamanho": [512, 448]}
            for grupo in GRUPOS for chave in chaves]


def _diferenca(a: Image.Image, b: Image.Image) -> Image.Image:
    """The largest difference of the four channels of two RGBA pictures, as an L picture."""
    d = ImageChops.difference(a, b).split()
    return ImageChops.lighter(ImageChops.lighter(d[0], d[1]), ImageChops.lighter(d[2], d[3]))


def _dentro(bbox, caixa) -> bool:
    """True when a bounding box (or None) lies inside a box (x0, y0, x1, y1)."""
    return bbox is None or (bbox[0] >= caixa[0] and bbox[1] >= caixa[1]
                            and bbox[2] <= caixa[2] and bbox[3] <= caixa[3])


def _camada_opaca(camada: Image.Image, exclusoes=(), caixa=None) -> Image.Image:
    """An L mask: 255 where the layer is fully opaque, 0 inside the excluded shapes and, when caixa is
    given, 0 outside that box (x0, y0, x1, y1)."""
    mascara = camada.getchannel("A").point(lambda v: 255 if v == 255 else 0)
    desenho = ImageDraw.Draw(mascara)
    for forma, forma_caixa in exclusoes:
        if forma == "ellipse":
            desenho.ellipse(forma_caixa, fill=0)
        else:
            desenho.rectangle(forma_caixa, fill=0)
    if caixa is not None:
        recorte = Image.new("L", camada.size, 0)
        ImageDraw.Draw(recorte).rectangle((caixa[0], caixa[1], caixa[2] - 1, caixa[3] - 1), fill=255)
        mascara = ImageChops.multiply(mascara, recorte)
    return mascara


def _sem_diferenca(a: Image.Image, b: Image.Image, mascara: Image.Image) -> bool:
    """True when a and b are equal on every pixel where the mask is 255."""
    return ImageChops.multiply(_diferenca(a, b), mascara).getbbox() is None


def _em_discos(margem: int) -> Image.Image:
    """An L mask, 255 inside the eleven discs of DISCOS, each one shrunk by margem px (grown when
    margem is negative)."""
    mascara = Image.new("L", TAMANHO, 0)
    desenho = ImageDraw.Draw(mascara)
    for x, y, r in DISCOS:
        desenho.ellipse((x - r + margem, y - r + margem, x + r - margem, y + r - margem), fill=255)
    return mascara


def _longe(im: Image.Image, cor, limite: int = 60) -> bool:
    """True when every pixel of im differs from the colour cor by more than limite on some channel."""
    return _diferenca(im, Image.new("RGBA", im.size, cor + (255,))).getextrema()[0] > limite


class ControlesTestCase(unittest.TestCase):
    """Each test has its own package folder, with the bases it needs, and its own Env."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(ignore_cleanup_errors=True)
        self.raiz = Path(self._tmp.name)
        self.out = self.raiz / "pacote"
        self.emitidos: list[dict] = []
        self.falhas: list[tuple[dict, str]] = []

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def env(self, cancel: threading.Event | None = None, emit=None) -> Env:
        return Env(game=self.raiz, out=self.out, work=self.raiz / "work",
                   upscaler_exe=self.raiz / "upscaler.exe", models=self.raiz,
                   emit=emit or self.emitidos.append,
                   fail=lambda item, message: self.falhas.append((item, message)),
                   cancel=cancel or threading.Event())

    def grava_bases(self, chaves=CHAVES, semente: int = 1) -> dict[str, Image.Image]:
        """Writes a base picture for each key in chaves (as receitas_mapas would) and returns them."""
        bases = {}
        for n, chave in enumerate(chaves):
            bases[chave] = _base(semente + n)
            self.grava_imagem_base(chave, bases[chave])
        return bases

    def grava_imagem_base(self, chave: str, imagem: Image.Image) -> None:
        destino = self.out / "mapas" / f"{chave}.png"
        destino.parent.mkdir(parents=True, exist_ok=True)
        imagem.save(destino, format="PNG")

    def saida(self, grupo: str, chave: str) -> Image.Image:
        with Image.open(self.out / grupo / f"{chave}.png") as im:
            return im.convert("RGBA")


class LayerAndDeclarationTests(unittest.TestCase):
    def test_the_nine_layers_are_rgba_2056_by_1800(self) -> None:
        for nome in CAMADAS:
            with Image.open(rc.CAMADAS / nome) as im:
                self.assertEqual(im.mode, "RGBA", nome)
                self.assertEqual(im.size, TAMANHO, nome)

    def test_the_folder_holds_pngs_and_the_script_and_no_svg(self) -> None:
        nomes = sorted(p.name for p in rc.CAMADAS.iterdir())
        self.assertEqual(sorted(CAMADAS + ("controles.py",)), nomes)

    def test_atende_declares_the_eight_variants_only(self) -> None:
        self.assertEqual(sum(rc.atende(item) for item in _itens()), 8)
        self.assertFalse(rc.atende({"grupo": "mapas", "chave": OPM02}))
        self.assertFalse(rc.atende({"grupo": "mapas_xbox", "chave": "0" * 16}))

    def test_peso_is_the_measured_weight_of_each_kind(self) -> None:
        tela = {"grupo": "mapas_xbox", "chave": OPM02}
        camada = {"grupo": "mapas_nintendo", "chave": TORISETSU}
        self.assertEqual(rc.peso(tela), rc.PESO_TELA)
        self.assertEqual(rc.peso(camada), rc.PESO_CAMADA)
        self.assertGreater(rc.PESO_TELA, rc.PESO_CAMADA)

    def test_the_action_and_flight_layers_have_the_same_alpha_on_the_three_pads(self) -> None:
        for camada in ("action", "flight"):
            alfas = [rc._camada(plataforma, camada).getchannel("A")
                     for plataforma in ("ps2", "xbox", "nintendo")]
            for outra in alfas[1:]:
                diferenca = ImageChops.difference(alfas[0], outra).getextrema()[1]
                self.assertLessEqual(diferenca, 1, camada)


class VariantTests(ControlesTestCase):
    def test_eight_variants_are_made_from_their_bases(self) -> None:
        self.grava_bases()
        rc.run(_itens(), self.env())
        self.assertEqual(self.falhas, [])
        self.assertEqual(len(self.emitidos), 8)
        for grupo in GRUPOS:
            for chave in CHAVES:
                with Image.open(self.out / grupo / f"{chave}.png") as im:
                    self.assertEqual((im.mode, im.size), ("RGBA", TAMANHO), (grupo, chave))

    def test_the_controls_screen_changes_only_inside_the_box(self) -> None:
        bases = self.grava_bases()
        rc.run(_itens(), self.env())
        for grupo in GRUPOS:
            diff = _diferenca(self.saida(grupo, OPM02), bases[OPM02])
            self.assertTrue(diff.getbbox() is not None, grupo)  # the pad is drawn
            self.assertTrue(_dentro(diff.getbbox(), CAIXA), (grupo, diff.getbbox()))

    def test_opm01_is_the_opm02_screen_moved_down_108_px(self) -> None:
        base02 = _base(2)
        topo = _base(3).crop((0, 0, TAMANHO[0], 108))
        base01 = Image.new("RGBA", TAMANHO, (0, 0, 0, 0))
        base01.paste(topo, (0, 0))
        base01.paste(base02.crop((0, 0, TAMANHO[0], TAMANHO[1] - 108)), (0, 108))
        destino = self.out / "mapas"
        destino.mkdir(parents=True)
        base02.save(destino / f"{OPM02}.png", format="PNG")
        base01.save(destino / f"{OPM01}.png", format="PNG")
        rc.run(_itens(), self.env())
        saidas = [(grupo, self.saida(grupo, OPM01), self.saida(grupo, OPM02)) for grupo in GRUPOS]
        saidas.append(("ps2", rc.com_ps2(base01, OPM01), rc.com_ps2(base02, OPM02)))
        for grupo, moved, plain in saidas:
            x0, y0, x1, y1 = CAIXA
            self.assertIsNone(_diferenca(moved.crop((x0, y0 + 108, x1, y1 + 108)),
                                                   plain.crop(CAIXA)).getbbox(), grupo)
            # outside the moved box, opm01 is its base
            fora = _diferenca(moved, base01)
            self.assertTrue(_dentro(fora.getbbox(), (x0, y0 + 108, x1, y1 + 108)), (grupo, fora.getbbox()))

    def test_face_button_layers_keep_every_pixel_they_do_not_paint(self) -> None:
        bases = self.grava_bases()
        rc.run(_itens(), self.env())
        for grupo in GRUPOS:
            plataforma = rc.PLATAFORMA[grupo]
            for chave, camada in ((OPM03, "action"), (TORISETSU, "flight")):
                layer = rc._camada(plataforma, camada)
                vazio = layer.getchannel("A").point(lambda v: 255 if v == 0 else 0)
                diff = _diferenca(self.saida(grupo, chave), bases[chave])
                self.assertIsNone(ImageChops.multiply(diff, vazio).getbbox(), (grupo, chave))

    def test_torisetsu_over_a_transparent_base_is_the_flight_layer(self) -> None:
        self.grava_bases(chaves=())
        destino = self.out / "mapas"
        destino.mkdir(parents=True, exist_ok=True)
        Image.new("RGBA", TAMANHO, (0, 0, 0, 0)).save(destino / f"{TORISETSU}.png", format="PNG")
        rc.run([{"grupo": "mapas_xbox", "chave": TORISETSU, "etapa": 3, "tamanho": [512, 448]}], self.env())
        self.assertEqual(self.falhas, [])
        camada = rc._camada("xbox", "flight")
        saida = self.saida("mapas_xbox", TORISETSU)
        self.assertIsNone(_diferenca(saida, camada).getbbox())

    def test_every_output_has_the_size_and_mode_of_its_base(self) -> None:
        bases = self.grava_bases()
        rc.run(_itens(), self.env())
        for grupo in GRUPOS:
            for chave in CHAVES:
                with Image.open(self.out / grupo / f"{chave}.png") as im:
                    self.assertEqual((im.size, im.mode), (bases[chave].size, bases[chave].mode), (grupo, chave))


class PaintTests(ControlesTestCase):
    """What each variant paints, checked pixel by pixel."""

    def test_the_face_button_layers_are_drawn_where_they_are_opaque(self) -> None:
        bases = self.grava_bases()
        rc.run(_itens(), self.env())
        self.assertEqual(self.falhas, [])
        for grupo in GRUPOS:
            for chave, camada in ((OPM03, "action"), (TORISETSU, "flight")):
                layer = rc._camada(rc.PLATAFORMA[grupo], camada)
                opaca = _camada_opaca(layer)
                self.assertIsNotNone(opaca.getbbox(), (grupo, chave, "no opaque pixel to compare"))
                self.assertFalse(_sem_diferenca(bases[chave], layer, opaca), (grupo, chave, "base == layer"))
                out = self.saida(grupo, chave)
                self.assertTrue(_sem_diferenca(out, layer, opaca), (grupo, chave, "not the layer"))
                self.assertFalse(_sem_diferenca(out, bases[chave], opaca), (grupo, chave, "still the base"))

    def test_each_platform_draws_its_own_layers(self) -> None:
        self.grava_bases()
        rc.run(_itens(), self.env())
        self.assertEqual(self.falhas, [])
        for chave, camada, exclusoes in ((OPM02, "controls", EXCLUIDOS_TELA), (OPM01, "controls", EXCLUIDOS_TELA),
                                         (OPM03, "action", ()), (TORISETSU, "flight", ())):
            self.assertIsNotNone(_diferenca(self.saida("mapas_xbox", chave),
                                            self.saida("mapas_nintendo", chave)).getbbox(), chave)
            deslocamento = rc.VARIANTES[chave][1]
            for grupo, propria, outra in (("mapas_xbox", "xbox", "nintendo"),
                                          ("mapas_nintendo", "nintendo", "xbox")):
                # the layers are in the picture's own coordinates: opm01 is read 108 px up first
                out = self.saida(grupo, chave).crop((0, deslocamento, TAMANHO[0], deslocamento + TAMANHO[1]))
                camada_propria = rc._camada(propria, camada)
                # a controls screen is only pasted back inside CAIXA, so only there it is the layer
                caixa = CAIXA if camada == "controls" else None
                mascara = _camada_opaca(camada_propria, exclusoes, caixa)
                self.assertIsNotNone(mascara.getbbox(), (grupo, chave, "no opaque pixel to compare"))
                self.assertTrue(_sem_diferenca(out, camada_propria, mascara), (grupo, chave, "own layer"))
                self.assertFalse(_sem_diferenca(out, rc._camada(outra, camada), mascara),
                                 (grupo, chave, "other platform's layer"))

    def test_the_words_change_places_on_the_xbox_and_switch_pads(self) -> None:
        base = _base_das_palavras()
        self.grava_imagem_base(OPM02, base)
        rc.run([item for item in _itens() if item["chave"] == OPM02], self.env())
        self.assertEqual(self.falhas, [])
        for grupo in GRUPOS:
            out = self.saida(grupo, OPM02)
            # the words swap places, pixel for pixel
            self.assertIsNone(_diferenca(out.crop((312, 786, 450, 842)),
                                         base.crop((443, 1254, 581, 1310))).getbbox(), grupo)
            self.assertIsNone(_diferenca(out.crop((443, 1254, 581, 1310)),
                                         base.crop((312, 786, 450, 842))).getbbox(), grupo)

    def test_the_ps2_pad_is_erased_where_the_pad_layer_is_transparent(self) -> None:
        base = Image.new("RGBA", TAMANHO, COR_PAINEL + (255,))
        for x0, y0, x1, y1 in QUADRADOS_PS2:
            ImageDraw.Draw(base).rectangle((x0, y0, x1 - 1, y1 - 1), fill=MARCA + (255,))
        self.grava_imagem_base(OPM02, base)
        # precondition: the squares are outside the three pad layers
        for plataforma in ("ps2", *rc.PLATAFORMA.values()):
            alfa = rc._camada(plataforma, "controls").getchannel("A")
            for quadrado in QUADRADOS_PS2:
                self.assertEqual(alfa.crop(quadrado).getextrema(), (0, 0), (plataforma, quadrado))
        rc.run([item for item in _itens() if item["chave"] == OPM02], self.env())
        self.assertEqual(self.falhas, [])
        for grupo in GRUPOS:
            for quadrado in QUADRADOS_PS2:
                self.assertTrue(_longe(self.saida(grupo, OPM02).crop(quadrado), MARCA), (grupo, quadrado))
        for quadrado in QUADRADOS_PS2:
            self.assertTrue(_longe(rc.com_ps2(base, OPM02).crop(quadrado), MARCA), ("ps2", quadrado))


class Ps2Tests(unittest.TestCase):
    """The PS2 picture of the four control screens: com_ps2 composes the ps2 layers, no word changes."""

    def test_another_key_returns_the_same_picture(self) -> None:
        base = _base(5)
        # the second key is a full screen that is not one of the four control screens
        for chave in ("0" * 16, "8a41daa791b4ef86"):
            self.assertIs(rc.com_ps2(base, chave), base, chave)

    def test_a_picture_of_another_size_is_refused(self) -> None:
        with self.assertRaises(ValueError):
            rc.com_ps2(Image.new("RGBA", (512, 448), (0, 0, 0, 255)), OPM02)

    def test_only_caixa_changes_and_the_words_stay(self) -> None:
        base = _base_das_palavras()
        out = rc.com_ps2(base, OPM02)
        self.assertTrue(_dentro(_diferenca(out, base).getbbox(), CAIXA), "only CAIXA changes")
        self.assertIsNone(_diferenca(out.crop((312, 786, 450, 842)),
                                     base.crop((312, 786, 450, 842))).getbbox(), "word A moved")
        self.assertIsNone(_diferenca(out.crop((443, 1254, 581, 1310)),
                                     base.crop((443, 1254, 581, 1310))).getbbox(), "word B moved")

    def test_the_ps2_layer_is_drawn_where_it_is_opaque(self) -> None:
        for n, chave in enumerate(CHAVES):
            base = _base(10 + n)
            camada, desloca = rc.VARIANTES[chave]
            out = rc.com_ps2(base, chave)
            out_camada = out.crop((0, desloca, TAMANHO[0], desloca + TAMANHO[1]))
            camada_ps2 = rc._camada("ps2", camada)
            if camada == "controls":
                caixa = (CAIXA[0], CAIXA[1] + desloca, CAIXA[2], CAIXA[3] + desloca)
                self.assertTrue(_dentro(_diferenca(out, base).getbbox(), caixa), chave)
                mascara = _camada_opaca(camada_ps2, EXCLUIDOS_TELA, CAIXA)
            else:
                # the face-button layers keep every pixel they do not paint
                vazio = camada_ps2.getchannel("A").point(lambda v: 255 if v == 0 else 0)
                self.assertIsNone(ImageChops.multiply(_diferenca(out, base), vazio).getbbox(), chave)
                mascara = _camada_opaca(camada_ps2)
            self.assertIsNotNone(mascara.getbbox(), (chave, "no opaque pixel to compare"))
            self.assertTrue(_sem_diferenca(out_camada, camada_ps2, mascara), (chave, "not the PS2 layer"))
            for outra in ("xbox", "nintendo"):
                self.assertFalse(_sem_diferenca(out_camada, rc._camada(outra, camada), mascara),
                                 (chave, outra))


class NadaDoPS2Tests(unittest.TestCase):
    """Nothing of the PS2 pad is left on the panel. A white panel gets the PS2 layer of OPM02 from
    com_ps2, and _fundo then erases it: outside the badge discs the panel is white again, and the
    discs are covered by the opaque Xbox and Switch 2 Pro layers."""

    def test_nada_do_ps2_sobra(self) -> None:
        branco = Image.new("RGBA", TAMANHO, (255, 255, 255, 255))
        com = rc.com_ps2(branco, OPM02)
        # precondition: the PS2 layer is drawn outside the discs, so the erase is tested there
        fora = ImageChops.invert(_em_discos(0))
        self.assertGreater(ImageChops.multiply(_diferenca(com, branco), fora).getextrema()[1], 100)
        apagado = rc._fundo(com)
        # outside the discs grown by 2 px, the erased panel is within 6 levels of white
        residuo = ImageChops.multiply(_diferenca(apagado, branco), ImageChops.invert(_em_discos(-2)))
        self.assertLessEqual(residuo.getextrema()[1], 6,
                             residuo.point(lambda v: 255 if v > 6 else 0).getbbox())
        # inside the discs shrunk by 2 px, the Xbox and Switch 2 Pro control layers are opaque
        dentro = _em_discos(2)
        for plataforma in ("xbox", "nintendo"):
            alfa = rc._camada(plataforma, "controls").getchannel("A")
            transparente = alfa.point(lambda v: 255 if v != 255 else 0)
            self.assertIsNone(ImageChops.multiply(transparente, dentro).getbbox(), plataforma)


class FailureTests(ControlesTestCase):
    def test_a_missing_base_fails_only_its_own_variants(self) -> None:
        self.grava_bases(chaves=(OPM01, OPM02, TORISETSU))
        rc.run(_itens(), self.env())
        self.assertEqual(len(self.emitidos), 6)
        self.assertEqual(sorted((item["grupo"], item["chave"]) for item, _ in self.falhas),
                         [("mapas_nintendo", OPM03), ("mapas_xbox", OPM03)])
        for _item, message in self.falhas:
            self.assertIn("base picture missing or not finished", message)
            self.assertIn("receitas_mapas", message)

    def test_a_corrupt_base_fails_only_its_own_variants(self) -> None:
        self.grava_bases()
        # It ends with the IEND chunk, so Env.done takes it as finished, but its data is not a PNG.
        (self.out / "mapas" / f"{OPM02}.png").write_bytes(b"\x89PNG\r\n\x1a\n" + b"not a picture" + FIM_PNG)
        rc.run(_itens(), self.env())
        self.assertEqual(len(self.emitidos), 6)
        self.assertEqual(sorted((item["grupo"], item["chave"]) for item, _ in self.falhas),
                         [("mapas_nintendo", OPM02), ("mapas_xbox", OPM02)])
        self.assertTrue(all(message for _item, message in self.falhas))

    def test_a_missing_layer_fails_only_the_items_that_use_it(self) -> None:
        pasta = self.raiz / "camadas"
        pasta.mkdir()
        for nome in CAMADAS:
            if nome != "nintendo-controls.png":
                shutil.copy(rc.CAMADAS / nome, pasta / nome)
        self.grava_bases()
        with mock.patch.object(rc, "CAMADAS", pasta):
            rc.run(_itens(), self.env())
        self.assertEqual(len(self.emitidos), 6)
        self.assertEqual(sorted((item["grupo"], item["chave"]) for item, _ in self.falhas),
                         sorted([("mapas_nintendo", OPM01), ("mapas_nintendo", OPM02)]))
        for _item, message in self.falhas:
            self.assertIn("nintendo-controls.png", message)

    def test_a_base_of_the_wrong_size_fails_its_variants(self) -> None:
        self.grava_bases()
        Image.new("RGBA", (512, 448), (1, 2, 3, 255)).save(self.out / "mapas" / f"{OPM02}.png", format="PNG")
        rc.run(_itens(), self.env())
        self.assertEqual(sorted(item["grupo"] for item, _ in self.falhas), sorted(GRUPOS))
        self.assertTrue(all("expected (2056, 1800)" in message for _item, message in self.falhas))

    def test_a_finished_variant_is_not_made_again(self) -> None:
        self.grava_bases()
        rc.run(_itens(), self.env())
        antes = {c: hashlib.sha256((self.out / c[0] / f"{c[1]}.png").read_bytes()).hexdigest()
                 for c in [(g, k) for g in GRUPOS for k in CHAVES]}
        for chave in CHAVES:  # without their bases, a made variant could not be made again
            (self.out / "mapas" / f"{chave}.png").unlink()
        self.emitidos.clear()
        rc.run(_itens(), self.env())
        self.assertEqual(self.falhas, [])
        self.assertEqual(len(self.emitidos), 8)
        depois = {c: hashlib.sha256((self.out / c[0] / f"{c[1]}.png").read_bytes()).hexdigest() for c in antes}
        self.assertEqual(antes, depois)

    def test_a_served_item_of_another_group_is_refused(self) -> None:
        rc.run([{"grupo": "mapas", "chave": OPM02, "etapa": 3, "tamanho": [512, 448]}], self.env())
        self.assertEqual(self.emitidos, [])
        self.assertEqual(len(self.falhas), 1)
        self.assertIn("not served by receitas_controles", self.falhas[0][1])

    def test_cancel_before_the_run_makes_nothing(self) -> None:
        self.grava_bases()
        cancel = threading.Event()
        cancel.set()
        with self.assertRaises(hu.Cancelled):
            rc.run(_itens(), self.env(cancel=cancel))
        self.assertFalse((self.out / "mapas_xbox").exists())
        self.assertEqual(self.emitidos, [])

    def test_cancel_between_two_items_stops_the_run(self) -> None:
        self.grava_bases()
        cancel = threading.Event()

        def emit(item: dict) -> None:
            self.emitidos.append(item)
            cancel.set()  # the first item is made; the run stops before the next one

        with self.assertRaises(hu.Cancelled):
            rc.run(_itens(), self.env(cancel=cancel, emit=emit))
        self.assertEqual(len(self.emitidos), 1)
        feitos = list(self.out.glob("mapas_*/*.png"))
        self.assertEqual(len(feitos), 1)


if __name__ == "__main__":
    unittest.main()
