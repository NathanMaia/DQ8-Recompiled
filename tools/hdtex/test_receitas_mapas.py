"""Tests for receitas_mapas. Synthetic images and an injected bicubic upscaler: no GPU and
no game data. The catalogue checks read pacote.json next to this file."""

from __future__ import annotations

import json
import os
import re
import shutil
import tempfile
import threading
import unittest
from collections import Counter
from pathlib import Path
from unittest import mock

from PIL import Image, ImageChops

import dq8_textures as dq
import hdtex_upscale as hu
import receitas_controles as rc
import receitas_mapas as rm
from receitas_comum import Env

HERE = Path(__file__).resolve().parent
W, H = rm.W, rm.H


def _catalogo() -> list[dict]:
    with open(HERE / "pacote.json", encoding="utf-8") as arq:
        return json.load(arq)["imagens"]


def _bicubico(src: str, dst: str) -> None:
    """Injected upscaler: bicubic x4 of every PNG in src, written to dst under the same name."""
    for nome in os.listdir(src):
        with Image.open(os.path.join(src, nome)) as im:
            im = im.convert("RGB")
            grande = im.resize((im.width * 4, im.height * 4), Image.Resampling.BICUBIC)
            grande.save(os.path.join(dst, nome), format="PNG")


def _diferenca(a: Image.Image, b: Image.Image) -> Image.Image:
    """The largest difference of the four channels of two RGBA pictures, as an L picture."""
    d = ImageChops.difference(a, b).split()
    return ImageChops.lighter(ImageChops.lighter(d[0], d[1]), ImageChops.lighter(d[2], d[3]))


def _abre(caminho: Path) -> Image.Image:
    with Image.open(caminho) as im:
        return im.convert("RGBA")


class _EnvFalso(Env):
    def upscaler(self, model, profile=hu.MAIN_PROFILE):
        return _bicubico


class _JogoFalso:
    """Stands in for the game: each item gets a synthetic cell from its key."""

    def __init__(self, pasta: Path) -> None:
        pass

    def celula(self, item: dict) -> Image.Image:
        cw, ch = item["tamanho"]
        cor = int(item["chave"][:2], 16)
        img = Image.new("RGBA", (cw, ch), (cor, 255 - cor, 128, 0))
        img.paste((cor, 255 - cor, 128, 255), (cw // 4, ch // 4, 3 * cw // 4, 3 * ch // 4))
        return img


TELAS_CHAVES = frozenset((
    "b606bc74f107427a", "8a41daa791b4ef86", "c2fa21471bb57ec8", "14d212732abd0709",
    "604caf8de51bdfdb", "e3201ec238fdc663", "5f05e0ec1be9dc9a", "f1591ac7d412c0b4",
    "db0ec95c2748e56c", "71914baad9ab2a41", "f27d986bc545a8d3", "25674b2394f5ea2e",
    "86dab6f3f9d84560", "f2e51a1bb5cb6f44", "893380be4efdb08b", "ea9c3c16af84a190",
    "ee19ae169d25a5ac",
))
# The four control screens of the group mapas (receitas_controles.VARIANTES), and one other full screen.
CONTROLES = ("25674b2394f5ea2e", "f27d986bc545a8d3", "86dab6f3f9d84560", "b606bc74f107427a")
OUTRA = "8a41daa791b4ef86"


class _JogoTela:
    """Stands in for the game for a full screen: black under alpha 0, a coloured centre."""

    COR = (200, 120, 60)

    def __init__(self, pasta: Path) -> None:
        pass

    def celula(self, item: dict) -> Image.Image:
        cw, ch = item["tamanho"]
        img = Image.new("RGBA", (cw, ch), (0, 0, 0, 0))
        img.paste(self.COR + (255,), (cw // 4, ch // 4, 3 * cw // 4, 3 * ch // 4))
        return img


def _ambiente(tmp: Path, emitidos: list, falhas: list, jogo: Path | None = None,
              classe: type = _EnvFalso) -> _EnvFalso:
    return classe(
        game=jogo or tmp / "jogo_inexistente",
        out=tmp / "out",
        work=tmp / "work",
        upscaler_exe=tmp / "realesrgan.exe",
        models=tmp / "models",
        emit=lambda item: emitidos.append(item["chave"]),
        fail=lambda item, msg: falhas.append((item["chave"], msg)),
        cancel=threading.Event(),
    )


class CatalogoTests(unittest.TestCase):
    def setUp(self) -> None:
        self.itens = _catalogo()

    def test_escopo_soma_232(self) -> None:
        atendidos = [i for i in self.itens if rm.atende(i)]
        self.assertEqual(len(atendidos), 232)
        self.assertEqual(Counter(i["grupo"] for i in atendidos),
                         {"mapas": 223, "mapaicones": 8, "marcador": 1})

    def test_recortes_ficam_de_fora(self) -> None:
        recortes = [i for i in self.itens
                    if i["grupo"] == "mapaicones" and i["receita"]["tipo"] == "recorte"]
        # 7 sheets of the first approval and the 2 mapaicones sheets added by T2 (syscmd3 and menu_bg_s_mapa).
        self.assertEqual(len(recortes), 9)
        self.assertFalse(any(rm.atende(i) for i in recortes))

    def test_icones_e_marcador(self) -> None:
        navi = [i for i in self.itens
                if i["grupo"] == "mapaicones" and i["fonte"]["entrada"] == "navimark02"]
        self.assertEqual(len(navi), 8)
        self.assertTrue(all(rm.atende(i) and rm.familia(i) == "icone" for i in navi))
        marc = [i for i in self.itens if i["grupo"] == "marcador"]
        self.assertEqual(len(marc), 1)
        self.assertTrue(rm.atende(marc[0]) and rm.familia(marc[0]) == "marcador")

    def test_familias_do_grupo_mapas(self) -> None:
        mapas = [i for i in self.itens if i["grupo"] == "mapas"]
        self.assertEqual(Counter(rm.familia(i) for i in mapas),
                         {"padrao": 27, "planos": 9, "linhas": 128, "mundo": 42, "telas": 17})
        cidades = [i for i in mapas if re.search(r"_navi[01]$", i["fonte"]["entrada"])]
        self.assertEqual(len(cidades), 27)
        self.assertTrue(all(rm.familia(i) == "padrao" for i in cidades))
        planos = [i for i in mapas if rm.familia(i) == "planos"]
        self.assertTrue(all(i["fonte"]["entrada"] in rm._PLANOS
                            or i["fonte"]["entrada"].endswith("_wmap") for i in planos))

    def test_celula_cabe_na_textura(self) -> None:
        for i in self.itens:
            if not rm.atende(i):
                continue
            x, y, cw, ch = i["retangulo"]
            tw, th = i["textura"]
            self.assertEqual([cw, ch], i["tamanho"], i["chave"])
            self.assertTrue(0 <= x and 0 <= y and x + cw <= tw and y + ch <= th, i["chave"])
            self.assertIn(i["receita"]["modo"], ("auto", "linear"), i["chave"])

    def test_posicoes_do_mundo_cobrem_a_grade(self) -> None:
        mundo = [i for i in self.itens if i["grupo"] == "mapas" and rm.familia(i) == "mundo"]
        pos = {rm._posicao(i) for i in mundo}
        self.assertEqual(pos, {(r, c) for r in range(6) for c in range(7)})


class RecorteTests(unittest.TestCase):
    def test_recorte_de_celula(self) -> None:
        gs = b"".join(bytes([i, 0, 0, 0x80]) for i in range(16))
        celula = rm._recorte(gs, 4, 4, 1, 2, 2, 2)
        esperado = b"".join(bytes([i, 0, 0, 0x80]) for i in (9, 10, 13, 14))
        self.assertEqual(celula, esperado)

    def test_recorte_fora_da_textura(self) -> None:
        with self.assertRaises(ValueError):
            rm._recorte(bytes(16 * 4), 4, 4, 3, 0, 2, 1)

    def test_alfa_gs_vira_alfa_png(self) -> None:
        self.assertEqual(dq.gs_to_png_alpha(bytes([1, 2, 3, 0x80]))[3], 255)


class RampaTests(unittest.TestCase):
    def test_niveis_usados_e_interpolados(self) -> None:
        im = Image.new("RGBA", (2, 1))
        im.putdata([(100, 100, 100, 10), (50, 50, 50, 200)])
        lut = rm._rampa(im)
        self.assertEqual(len(lut), 256)
        self.assertEqual(lut[10], 100)
        self.assertEqual(lut[200], 50)
        self.assertEqual(lut[105], 75)
        self.assertEqual(lut[0], 255)
        self.assertEqual(lut[255], 0)


class LinhasTests(unittest.TestCase):
    def test_tinta_e_alfa_invertido(self) -> None:
        im = Image.new("RGBA", (2, 1))
        im.putdata([(0, 0, 0, 0), (0, 0, 0, 200)])
        tinta = rm._tinta(im)
        self.assertEqual(tinta.tobytes(), bytes([255, 255, 255, 255, 55, 55, 55, 255]))

    def test_linha_opaca_mantem_cor_da_textura(self) -> None:
        origem = Image.new("RGBA", (4, 4), (90, 90, 90, 255))
        saida = Image.new("RGBA", ((4 + 2) * 4, (4 + 2) * 4), (0, 0, 0, 255))
        res = rm._alfa_linha(saida, origem)
        self.assertEqual(res.getpixel((5, 5)), (90, 90, 90, 255))

    def test_linha_vazia_fica_transparente(self) -> None:
        origem = Image.new("RGBA", (4, 4), (90, 90, 90, 0))
        saida = Image.new("RGBA", ((4 + 2) * 4, (4 + 2) * 4), (0, 0, 0, 255))
        res = rm._alfa_linha(saida, origem)
        self.assertEqual(res.getextrema()[3], (0, 0))


class MundoTests(unittest.TestCase):
    def _mosaico(self) -> Image.Image:
        celulas = {}
        for r in range(6):
            for c in range(7):
                celulas[(r, c)] = Image.new("RGBA", (W, H), (r * 7 + c + 1, 0, 0, 255))
        return rm._mosaico(celulas)

    def test_folha_leva_vizinhos_nas_bordas(self) -> None:
        mos = self._mosaico()
        folha = rm._folha_com_vizinhos(mos, 0, 1)
        self.assertEqual(folha.size, (W + 2 * rm.MARGEM, H + 2 * rm.MARGEM))
        self.assertEqual(folha.getpixel((10, 300))[0], 1)  # left neighbour (0, 0)
        self.assertEqual(folha.getpixel((rm.MARGEM + 100, rm.MARGEM + 100))[0], 2)
        self.assertEqual(folha.getpixel((rm.MARGEM + W + 10, 300))[0], 3)  # right neighbour (0, 2)

    def test_borda_do_mapa_repete_a_propria_folha(self) -> None:
        folha = rm._folha_com_vizinhos(self._mosaico(), 0, 0)
        self.assertEqual(folha.getpixel((2, 300))[0], 1)

    def test_recorte_da_saida_do_mundo(self) -> None:
        recortado = rm._recorte_mundo(Image.new("RGBA", (2568, 2312)))
        self.assertEqual(recortado.size, (2056, 1800))
        with self.assertRaises(ValueError):
            rm._recorte_mundo(Image.new("RGBA", (2560, 2304)))


class TelasTests(unittest.TestCase):
    """The 17 full screens: their own family, read as recortes, x4plus at a 704-texel tile, and
    no black from the transparent zone reaching the upscaler."""

    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="rm_telas_"))
        self.emitidos: list[str] = []
        self.falhas: list[tuple[str, str]] = []
        self.telas = [i for i in _catalogo() if i["grupo"] == "mapas" and rm.familia(i) == "telas"]

    def tearDown(self) -> None:
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_conjunto_exato_dos_17(self) -> None:
        self.assertEqual(len(self.telas), 17)
        self.assertEqual({i["chave"] for i in self.telas}, TELAS_CHAVES)
        self.assertEqual({i["fonte"]["arquivo"] for i in self.telas}, rm._TELAS)

    def test_todas_recorte_x4plus_tile_704(self) -> None:
        for i in self.telas:
            self.assertEqual(i["receita"], {"tipo": "recorte", "modo": "auto"}, i["chave"])
            self.assertEqual(i["tamanho"], [512, 448], i["chave"])
            self.assertEqual(i["textura"], [512, 448], i["chave"])
            self.assertEqual(i["retangulo"], [0, 0, 512, 448], i["chave"])
        self.assertEqual(rm.MODELOS["telas"], "realesrgan-x4plus")
        self.assertEqual(rm.PERFIS["telas"], hu.Profile(tile=704, jobs="1:1:1"))

    def test_cabem_na_linha_mapas_de_regioes(self) -> None:
        linhas = (HERE / "regioes.txt").read_text(encoding="utf-8").splitlines()
        self.assertIn("mapas 512 512 0 0 512 448 512 448 linear parcial", linhas)
        for i in self.telas:
            # The line's GS texture is the record's size, up to a power of two.
            tw, th = i["textura"]
            self.assertEqual((1 << (tw - 1).bit_length(), 1 << (th - 1).bit_length()), (512, 512),
                             i["chave"])

    def test_preto_sob_alfa_zero_nao_vai_ao_upscaler(self) -> None:
        entradas: list[Image.Image] = []

        def gravador(src: str, dst: str) -> None:
            for nome in sorted(os.listdir(src)):
                with Image.open(os.path.join(src, nome)) as im:
                    entradas.append(im.convert("RGB"))
            _bicubico(src, dst)

        class _EnvGravador(_EnvFalso):
            def upscaler(self, model, profile=hu.MAIN_PROFILE):
                return gravador

        item = self.telas[0]
        original = rm._Jogo
        rm._Jogo = _JogoTela
        try:
            env = _ambiente(self.tmp, self.emitidos, self.falhas, classe=_EnvGravador)
            rm.run([item], env)
        finally:
            rm._Jogo = original
        self.assertEqual(self.falhas, [])
        self.assertEqual(self.emitidos, [item["chave"]])
        self.assertEqual(len(entradas), 1)
        # The padded input has the colour of the opaque centre everywhere: no black is left.
        self.assertEqual(entradas[0].getextrema(), tuple((c, c) for c in _JogoTela.COR))
        with Image.open(env.path(item)) as im:
            saida = im.convert("RGBA")
        self.assertEqual(saida.size, ((512 + 2) * 4, (448 + 2) * 4))
        self.assertEqual(saida.getpixel((0, 0))[3], 0)  # the transparent corner
        self.assertEqual(saida.getpixel((saida.width // 2, saida.height // 2))[3], 255)  # the centre

    def _telas_de(self, chaves: tuple[str, ...]) -> list[dict]:
        return [i for i in self.telas if i["chave"] in chaves]

    def test_as_quatro_telas_de_controle_saem_com_a_camada_ps2(self) -> None:
        itens = self._telas_de(CONTROLES + (OUTRA,))
        self.assertEqual(len(itens), 5)
        with mock.patch.object(rm, "_Jogo", _JogoTela):
            # the same run with the PS2 composition switched off: com_ps2 gives the picture back
            with mock.patch.object(rc, "com_ps2", lambda imagem, chave: imagem):
                rm.run(itens, _ambiente(self.tmp / "sem", self.emitidos, self.falhas))
            self.emitidos.clear()
            rm.run(itens, _ambiente(self.tmp / "com", self.emitidos, self.falhas))
        self.assertEqual(self.falhas, [])
        self.assertEqual(len(self.emitidos), 5)
        for item in itens:
            chave = item["chave"]
            sem = _abre(self.tmp / "sem" / "out" / "mapas" / f"{chave}.png")
            com = _abre(self.tmp / "com" / "out" / "mapas" / f"{chave}.png")
            if chave == OUTRA:
                self.assertIsNone(_diferenca(com, sem).getbbox(), "another screen must not change")
                continue
            camada, desloca = rc.VARIANTES[chave]
            layer = rc._camada("ps2", camada)
            self.assertIsNotNone(_diferenca(com, sem).getbbox(), chave)
            # the PS2 layer is drawn where it is opaque, in the picture's own coordinates
            visto = com.crop((0, desloca, com.width, desloca + com.height))
            opaca = layer.getchannel("A").point(lambda v: 255 if v == 255 else 0)
            self.assertIsNone(ImageChops.multiply(_diferenca(visto, layer), opaca).getbbox(), chave)

    def test_sem_as_camadas_so_as_quatro_telas_de_controle_falham(self) -> None:
        itens = self._telas_de(CONTROLES + (OUTRA,))
        vazia = self.tmp / "camadas_vazias"
        vazia.mkdir()
        env = _ambiente(self.tmp / "sem_camadas", self.emitidos, self.falhas)
        with mock.patch.object(rc, "CAMADAS", vazia), mock.patch.object(rm, "_Jogo", _JogoTela):
            rm.run(itens, env)
        self.assertEqual(sorted(chave for chave, _ in self.falhas), sorted(CONTROLES))
        self.assertTrue(all("missing layer" in msg for _chave, msg in self.falhas))
        self.assertEqual(self.emitidos, [OUTRA])
        for chave in CONTROLES:
            self.assertFalse(env.path({"grupo": "mapas", "chave": chave}).exists(), chave)
        self.assertTrue(env.path({"grupo": "mapas", "chave": OUTRA}).is_file())


class RunTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="rm_teste_"))
        self.emitidos: list[str] = []
        self.falhas: list[tuple[str, str]] = []

    def tearDown(self) -> None:
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_fora_de_escopo_e_ja_feitos(self) -> None:
        env = _ambiente(self.tmp, self.emitidos, self.falhas)
        recorte = next(i for i in _catalogo()
                       if i["grupo"] == "mapaicones" and i["receita"]["tipo"] == "recorte")
        mapa = next(i for i in _catalogo() if i["grupo"] == "mapas")
        destino = env.path(mapa)
        destino.parent.mkdir(parents=True, exist_ok=True)
        Image.new("RGBA", (4, 4)).save(destino, format="PNG")
        rm.run([recorte, mapa], env)
        self.assertEqual(self.emitidos, [mapa["chave"]])
        self.assertEqual(self.falhas[0][0], recorte["chave"])
        self.assertIn("fora do escopo", self.falhas[0][1])

    def test_cancelado_levanta_cancelled(self) -> None:
        env = _ambiente(self.tmp, self.emitidos, self.falhas)
        env.cancel.set()
        with self.assertRaises(hu.Cancelled):
            rm.run([next(i for i in _catalogo() if rm.atende(i))], env)

    def test_jogo_ausente_falha_os_itens(self) -> None:
        env = _ambiente(self.tmp, self.emitidos, self.falhas)
        item = next(i for i in _catalogo() if i["grupo"] == "marcador")
        rm.run([item], env)
        self.assertEqual(self.emitidos, [])
        self.assertIn("jogo nao aberto", self.falhas[0][1])

    def test_fluxo_completo_com_upscaler_injetado(self) -> None:
        catalogo = _catalogo()
        escolhidos = []
        for fam, n in (("mundo", 2), ("linhas", 2), ("padrao", 2), ("telas", 2), ("icone", 1),
                       ("marcador", 1)):
            escolhidos += [i for i in catalogo if rm.atende(i) and rm.familia(i) == fam][:n]
        original_jogo = rm._Jogo
        rm._Jogo = _JogoFalso
        try:
            env = _ambiente(self.tmp, self.emitidos, self.falhas)
            rm.run(escolhidos, env)
        finally:
            rm._Jogo = original_jogo
        self.assertEqual(self.falhas, [])
        self.assertEqual(sorted(self.emitidos), sorted(i["chave"] for i in escolhidos))
        for item in escolhidos:
            cw, ch = item["tamanho"]
            with Image.open(env.path(item)) as im:
                self.assertEqual(im.size, ((cw + 2) * 4, (ch + 2) * 4), item["chave"])
        self.assertFalse((self.tmp / "work").exists() and any((self.tmp / "work").iterdir()))


class PesoEMosaicoTests(unittest.TestCase):
    """The weight of each family, and a stop during the world-map mosaic."""

    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="rm_peso_"))
        self.emitidos: list[str] = []
        self.falhas: list[tuple[str, str]] = []

    def tearDown(self) -> None:
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_peso_por_familia(self) -> None:
        catalogo = _catalogo()
        por_familia: dict[str, int] = {}
        for item in catalogo:
            if rm.atende(item):
                por_familia.setdefault(rm.familia(item), rm.peso(item))
        self.assertEqual(por_familia, {"marcador": 7000, "icone": 150, "padrao": 2450,
                                       "planos": 2640, "mundo": 3160, "linhas": 1940,
                                       "telas": 2640})
        basico = next(i for i in catalogo if i["grupo"] == "icones")
        self.assertEqual(rm.peso(basico), 100)  # not this module's: no weight of its own

    def test_parada_no_mosaico_levanta_cancelled_sem_falhas(self) -> None:
        env = _ambiente(self.tmp, self.emitidos, self.falhas)
        mundo = [i for i in _catalogo() if rm.atende(i) and rm.familia(i) == "mundo"][:2]
        contagem = [0]

        class JogoCancela(_JogoFalso):
            def celula(self, item: dict) -> Image.Image:
                contagem[0] += 1
                if contagem[0] == 3:
                    env.cancel.set()
                return super().celula(item)

        original = rm._Jogo
        rm._Jogo = JogoCancela
        try:
            with self.assertRaises(hu.Cancelled):
                rm.run(mundo, env)
        finally:
            rm._Jogo = original
        self.assertEqual(self.falhas, [])
        self.assertEqual(self.emitidos, [])
        self.assertEqual(contagem[0], 3)  # the loop over the 42 sheets stopped at the next one


if __name__ == "__main__":
    unittest.main()
