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

from PIL import Image

import dq8_textures as dq
import hdtex_upscale as hu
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


def _ambiente(tmp: Path, emitidos: list, falhas: list, jogo: Path | None = None) -> _EnvFalso:
    return _EnvFalso(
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

    def test_escopo_soma_215(self) -> None:
        atendidos = [i for i in self.itens if rm.atende(i)]
        self.assertEqual(len(atendidos), 215)
        self.assertEqual(Counter(i["grupo"] for i in atendidos),
                         {"mapas": 206, "mapaicones": 8, "marcador": 1})

    def test_recortes_ficam_de_fora(self) -> None:
        recortes = [i for i in self.itens
                    if i["grupo"] == "mapaicones" and i["receita"]["tipo"] == "recorte"]
        self.assertEqual(len(recortes), 7)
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
                         {"padrao": 27, "planos": 9, "linhas": 128, "mundo": 42})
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
        for fam, n in (("mundo", 2), ("linhas", 2), ("padrao", 2), ("icone", 1), ("marcador", 1)):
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
                                       "planos": 2640, "mundo": 3160, "linhas": 1940})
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
