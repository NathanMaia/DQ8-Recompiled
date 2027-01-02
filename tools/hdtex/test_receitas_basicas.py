"""Tests for receitas_basicas. Synthetic records, a bicubic fake upscaler and the checks of
the package tables; no game data and no realesrgan-ncnn-vulkan are needed. The real run
of the 150 items is the acceptance of T04, not a unit test."""

from __future__ import annotations

import csv
import hashlib
import json
import os
import random
import struct
import sys
import tempfile
import threading
import unittest
from pathlib import Path
from unittest import mock

from PIL import Image

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import dq8_textures as dq  # noqa: E402
import hdtex_frames as hf  # noqa: E402
import hdtex_upscale as hu  # noqa: E402
import receitas_basicas as rb  # noqa: E402
import receitas_comum as rc  # noqa: E402

PACOTE = HERE / "pacote.json"
CONTEXTOS = HERE / "contextos_paineis.tsv"
REGIOES_ANTES_SHA256 = "4b8a20214a1458aafcf0ea02c1078e3456b4dc51e612d1284e5f90034aeff6b4"
CAPTURAS = ("inventario", "inventario_run", "mapa1", "tela1")
EXCLUIDAS_PAINEIS = {"1eedbd2a6a99d79e", "76f3fa6618438bf4", "e986ac9c4c3becbd",
                     "f3b0735207ea53f7", "f3ced21047b280fd"}


def scratch_tmp(prefix: str) -> tempfile.TemporaryDirectory:
    """A temporary folder under HDTEX_TEST_TMP when that variable is set, else the system temp."""
    return tempfile.TemporaryDirectory(prefix=prefix, dir=os.environ.get("HDTEX_TEST_TMP") or None)


def carregar_pacote() -> dict:
    return json.loads(PACOTE.read_text(encoding="utf-8"))


def bicubic(src: str, dst: str) -> None:
    """Fake upscaler: every PNG of src, FACTOR x bicubic, into dst (same names)."""
    for root, _dirs, files in os.walk(src):
        for name in files:
            caminho = os.path.join(root, name)
            destino = os.path.join(dst, os.path.relpath(caminho, src))
            os.makedirs(os.path.dirname(destino), exist_ok=True)
            with Image.open(caminho) as im:
                rgb = im.convert("RGB")
            rgb.resize((rgb.width * hu.FACTOR, rgb.height * hu.FACTOR),
                       Image.Resampling.BICUBIC).save(destino, format="PNG")


class FabricaFalsa:
    """Upscaler factory that records each call and returns the bicubic fake."""

    def __init__(self) -> None:
        self.chamadas: list[tuple[str, hu.Profile]] = []

    def __call__(self, model: str, profile: hu.Profile) -> hu.Upscaler:
        self.chamadas.append((model, profile))
        return bicubic


class JogoFalso:
    """Stands in for rb.Jogo: records by (arquivo, entrada, deslocamento)."""

    def __init__(self, registros: dict) -> None:
        self.registros = registros

    def registro(self, arquivo: str, entrada: str, deslocamento: int, modo: str, alfa: str | None = None):
        if (arquivo, entrada, deslocamento) not in self.registros:
            raise rb.ContextoErro(f"{arquivo}/{entrada} at {deslocamento}: no record")
        w, h, gs = self.registros[(arquivo, entrada, deslocamento)]
        return w, h, dq.apply_alfa(gs, alfa)


def folha_sintetica(w: int, h: int, seed: int) -> bytes:
    """GS-scale RGBA bytes (alpha 0..0x80) of a w x h sheet."""
    rng = random.Random(seed)
    out = bytearray(rng.getrandbits(8) for _ in range(w * h * 4))
    out[3::4] = bytes(rng.randint(0, 0x80) for _ in range(w * h))
    return bytes(out)


def recorte(gs: bytes, w: int, x: int, y: int, cw: int, ch: int) -> bytes:
    return b"".join(gs[((y + r) * w + x) * 4:((y + r) * w + x + cw) * 4] for r in range(ch))


def item_celula(grupo: str, fonte: tuple, textura: tuple, retangulo: tuple, gs: bytes, modo: str = "auto",
                alfa: str | None = None) -> dict:
    x, y, cw, ch = retangulo
    campos = {"arquivo": fonte[0], "entrada": fonte[1], "deslocamento": fonte[2], "paleta": "embutida"}
    if alfa is not None:
        campos["alfa"] = alfa
    cel = recorte(dq.apply_alfa(gs, alfa), textura[0], x, y, cw, ch)
    return {
        "grupo": grupo,
        "chave": dq.region_key(cel, cw, ch),
        "tamanho": [cw, ch],
        "etapa": 1,
        "receita": {"tipo": "celula", "modo": modo, "linha_regioes": 1, "celula": [0, 0]},
        "fonte": campos,
        "textura": list(textura),
        "retangulo": list(retangulo),
    }


def env_de(tmp: str, emitidos: list, falhas: list, cancel: threading.Event | None = None) -> rc.Env:
    base = Path(tmp)
    return rc.Env(game=base, out=base / "out", work=base / "work", upscaler_exe=base / "x.exe",
                  models=base, emit=emitidos.append,
                  fail=lambda item, msg: falhas.append((item["chave"], msg)),
                  cancel=cancel or threading.Event())


class GradeEChavesTests(unittest.TestCase):
    """The frozen constants against the approved pacote.json (no game data)."""

    @classmethod
    def setUpClass(cls):
        cls.doc = carregar_pacote()

    def test_grade_antiga_e_a_do_pacote(self):
        linhas = self.doc["regioes_antes_fase5"]
        self.assertEqual(list(rb.GRADE_ANTIGA), linhas)
        texto = "\r\n".join(rb.GRADE_ANTIGA) + "\r\n"
        self.assertEqual(hashlib.sha256(texto.encode("utf-8")).hexdigest(), REGIOES_ANTES_SHA256)

    def test_88_chaves_sao_celulas_de_paineis_e_nao_as_excluidas(self):
        celulas = {i["chave"] for i in self.doc["imagens"]
                   if i["grupo"] == "paineis" and i["receita"]["tipo"] == "celula"}
        self.assertEqual(len(rb.CHAVES_PAINEIS), 88)
        self.assertTrue(rb.CHAVES_PAINEIS <= celulas)
        self.assertFalse(rb.CHAVES_PAINEIS & EXCLUIDAS_PAINEIS)

    def test_as_40_restantes_sao_as_de_fase_5(self):
        restantes = [i for i in self.doc["imagens"] if i["grupo"] == "paineis"
                     and i["receita"]["tipo"] == "celula" and i["chave"] not in rb.CHAVES_PAINEIS]
        self.assertEqual(len(restantes), 40)
        self.assertEqual({i["receita"]["linha_regioes"] for i in restantes}, {3, 9, 28})
        self.assertEqual({(i["fonte"]["arquivo"], i["fonte"]["entrada"]) for i in restantes},
                         {("menu/csn_1.pak", "nmlcmd0"), ("menu/csn_1.pak", "nmlcmd1"),
                          ("meswin/gaiji2_1.img", "gaiji2")})

    def test_pertence_separa_os_grupos(self):
        itens = self.doc["imagens"]
        for item in itens:
            if item["grupo"] in rb.GRUPOS_CELULA and item["receita"]["tipo"] == "celula":
                self.assertTrue(rb.pertence(item), item["chave"])
            elif item["grupo"] == "paineis" and item["receita"]["tipo"] == "celula":
                self.assertEqual(rb.pertence(item), item["chave"] in rb.CHAVES_PAINEIS, item["chave"])
            else:
                self.assertFalse(rb.pertence(item), (item["grupo"], item["receita"]["tipo"]))

    def test_pertence_leva_150_itens(self):
        self.assertEqual(sum(rb.pertence(i) for i in self.doc["imagens"]), 150)


class TabelaTests(unittest.TestCase):
    """contextos_paineis.tsv: the coordinates and the identities only."""

    @classmethod
    def setUpClass(cls):
        with open(CONTEXTOS, encoding="utf-8", newline="") as f:
            leitor = csv.DictReader(f, delimiter="\t")
            cls.cabecalho = leitor.fieldnames
            cls.linhas = list(leitor)

    def test_cabecalho_e_linhas(self):
        self.assertEqual(self.cabecalho, list(rb.CAMPOS_CONTEXTO))
        self.assertEqual(len(self.linhas), 1823)

    def test_capturas_em_blocos_na_ordem_do_teste(self):
        ordem = []
        for linha in self.linhas:
            if not ordem or ordem[-1] != linha["captura"]:
                ordem.append(linha["captura"])
        self.assertEqual(ordem, list(CAPTURAS))

    def test_cada_linha_e_coerente(self):
        for linha in self.linhas:
            tw, th = int(linha["tex_w"]), int(linha["tex_h"])
            x0, y0, x1, y1 = (int(linha[k]) for k in ("x0", "y0", "x1", "y1"))
            self.assertLess(x0, x1)
            self.assertLess(y0, y1)
            self.assertLessEqual(x1, tw)
            self.assertLessEqual(y1, th)
            self.assertEqual(linha["folha"].count("|"), 2, linha["folha"])
            self.assertIn(linha["escala1"], ("0", "1"))
            self.assertEqual(linha["modo"], "auto")
            float(linha["sx"])
            float(linha["sy"])
            self.assertTrue(linha["psm"])

    def test_sem_arte_so_coordenadas(self):
        self.assertEqual(set(self.cabecalho), set(rb.CAMPOS_CONTEXTO))
        self.assertLess(CONTEXTOS.stat().st_size, 200_000)


class AlfaTests(unittest.TestCase):
    def test_escala_do_alfa_da_entrada(self):
        self.assertEqual(rb.alfa_entrada(0), 0)
        self.assertEqual(rb.alfa_entrada(64), 127)
        self.assertEqual(rb.alfa_entrada(128), 255)
        valores = [rb.alfa_entrada(a) for a in range(129)]
        self.assertEqual(valores, sorted(valores))
        self.assertTrue(all(0 <= v <= 255 for v in valores))


class CelulaTests(unittest.TestCase):
    def setUp(self):
        self.gs = folha_sintetica(64, 64, seed=3)
        self.jogo = JogoFalso({("menu/t.pak", "icone", 16): (64, 64, self.gs)})
        self.fonte = ("menu/t.pak", "icone", 16)

    def test_celula_recorta_a_regiao_e_escala_o_alfa(self):
        item = item_celula("icones", self.fonte, (64, 64), (8, 8, 16, 16), self.gs)
        imagem = rb._celula(item, self.jogo)
        self.assertEqual(imagem.size, (16, 16))
        cel = recorte(self.gs, 64, 8, 8, 16, 16)
        for k in range(0, 16 * 16 * 4, 4):
            self.assertEqual(imagem.tobytes()[k:k + 3], cel[k:k + 3])
            self.assertEqual(imagem.tobytes()[k + 3], rb.alfa_entrada(cel[k + 3]))

    def test_chave_errada_e_recusada(self):
        item = item_celula("icones", self.fonte, (64, 64), (8, 8, 16, 16), self.gs)
        item["chave"] = "0000000000000000"
        with self.assertRaises(ValueError):
            rb._celula(item, self.jogo)

    def test_celula_with_alfa_metade_halves_the_cell_alpha(self):
        item = item_celula("icones", self.fonte, (64, 64), (8, 8, 16, 16), self.gs, alfa=dq.ALFA_METADE)
        imagem = rb._celula(item, self.jogo)
        cel = recorte(self.gs, 64, 8, 8, 16, 16)
        for k in range(0, 16 * 16 * 4, 4):
            self.assertEqual(imagem.tobytes()[k + 3], rb.alfa_entrada(cel[k + 3] >> 1))

    def test_run_grava_pelo_contrato_com_o_upscaler_falso(self):
        with scratch_tmp("rb_celula_") as tmp:
            emitidos, falhas = [], []
            env = env_de(tmp, emitidos, falhas)
            fabrica = FabricaFalsa()
            botao = item_celula("botoes", self.fonte, (64, 64), (8, 8, 16, 16), self.gs)
            glifo = item_celula("glifos", self.fonte, (64, 64), (24, 24, 22, 24), self.gs)
            rb._produzir([botao, glifo], env, fabrica, lambda: self.jogo)
            self.assertEqual(falhas, [])
            self.assertEqual({i["chave"] for i in emitidos}, {botao["chave"], glifo["chave"]})
            with Image.open(env.path(botao)) as im:
                self.assertEqual(im.size, ((16 + 2) * 4, (16 + 2) * 4))
            with Image.open(env.path(glifo)) as im:
                self.assertEqual(im.size, ((22 + 2) * 4, (24 + 2) * 4))
            self.assertEqual({m for m, _ in fabrica.chamadas}, {rb.MODELO_CELULA})
            self.assertEqual(fabrica.chamadas[0][1], hu.MAIN_PROFILE)

    def test_pronto_nao_e_refeito(self):
        with scratch_tmp("rb_pronto_") as tmp:
            emitidos, falhas = [], []
            env = env_de(tmp, emitidos, falhas)
            botao = item_celula("botoes", self.fonte, (64, 64), (8, 8, 16, 16), self.gs)
            destino = env.path(botao)
            env.save(botao, Image.new("RGBA", (4, 4), (1, 2, 3, 255)))  # with the mark: a finished file
            fabrica = FabricaFalsa()
            rb._produzir([botao], env, fabrica, lambda: self.jogo)
            self.assertEqual(fabrica.chamadas, [])
            self.assertEqual([i["chave"] for i in emitidos], [botao["chave"]])
            with Image.open(destino) as im:
                self.assertEqual(im.size, (4, 4))

    def test_fora_do_escopo_falha_sem_emitir(self):
        with scratch_tmp("rb_escopo_") as tmp:
            emitidos, falhas = [], []
            env = env_de(tmp, emitidos, falhas)
            outro = item_celula("icones", self.fonte, (64, 64), (8, 8, 16, 16), self.gs)
            outro["grupo"] = "mapas"
            rb._produzir([outro], env, FabricaFalsa(), lambda: self.jogo)
            self.assertEqual(emitidos, [])
            self.assertEqual([c for c, _ in falhas], [outro["chave"]])

    def test_cancelamento_levanta_cancelled(self):
        with scratch_tmp("rb_cancel_") as tmp:
            emitidos, falhas = [], []
            cancel = threading.Event()
            cancel.set()
            env = env_de(tmp, emitidos, falhas, cancel)
            botao = item_celula("botoes", self.fonte, (64, 64), (8, 8, 16, 16), self.gs)
            with self.assertRaises(hu.Cancelled):
                rb._produzir([botao], env, FabricaFalsa(), lambda: self.jogo)

    def test_dados_do_jogo_ausentes_falham_os_itens(self):
        with scratch_tmp("rb_sem_jogo_") as tmp:
            emitidos, falhas = [], []
            env = env_de(tmp, emitidos, falhas)
            botao = item_celula("botoes", self.fonte, (64, 64), (8, 8, 16, 16), self.gs)

            def sem_jogo():
                raise FileNotFoundError("DATA.DAT")

            rb._produzir([botao], env, FabricaFalsa(), sem_jogo)
            self.assertEqual(emitidos, [])
            self.assertIn("DATA.DAT", falhas[0][1])

    def test_chave_do_nome(self):
        self.assertEqual(rb._chave_do_nome("x/icones/0184397cb1e1687e_32x32.png"), "0184397cb1e1687e")


class PaineisTests(unittest.TestCase):
    """A synthetic sheet, one draw on a cell and one on its right neighbour, through the table."""

    FOLHA = "menu/teste.pak|nmlcmd|0"

    def setUp(self):
        self.gs = folha_sintetica(256, 128, seed=11)
        self.registros = {("menu/teste.pak", "nmlcmd", 0): (256, 128, self.gs)}
        self.chave = dq.region_key(recorte(self.gs, 256, 32, 32, 32, 32), 32, 32)

    def _tsv(self, tmp: str, linhas: list[list[str]], cabecalho=None) -> Path:
        caminho = Path(tmp) / "contextos.tsv"
        with open(caminho, "w", encoding="utf-8", newline="") as f:
            escritor = csv.writer(f, delimiter="\t", lineterminator="\r\n")
            escritor.writerow(cabecalho or list(rb.CAMPOS_CONTEXTO))
            escritor.writerows(linhas)
        return caminho

    def _linhas(self, x1_alvo: int = 64, y1_alvo: int = 64) -> list[list[str]]:
        base = ["teste", self.FOLHA, "auto", "T8", "256", "128"]
        return [
            base + ["32", "32", str(x1_alvo), str(y1_alvo), "100.0", "100.0", "1"],
            base + ["64", "32", "96", "64", "132.0", "100.0", "1"],
        ]

    def _item(self) -> dict:
        return {"grupo": "paineis", "chave": self.chave, "tamanho": [32, 32], "etapa": 2,
                "receita": {"tipo": "celula", "modo": "auto", "linha_regioes": 9, "celula": [1, 1]},
                "fonte": {"arquivo": "menu/teste.pak", "entrada": "nmlcmd", "deslocamento": 0,
                          "paleta": "embutida"},
                "textura": [256, 128], "retangulo": [32, 32, 32, 32]}

    def test_quadro_bate_com_o_hdtex_frames_direto(self):
        with scratch_tmp("rb_paineis_") as tmp:
            emitidos, falhas = [], []
            env = env_de(tmp, emitidos, falhas)
            contextos = self._tsv(tmp, self._linhas())
            item = self._item()
            with mock.patch.object(rb, "CHAVES_PAINEIS", frozenset({self.chave})):
                rb._produzir([item], env, FabricaFalsa(), lambda: JogoFalso(self.registros), contextos)
            self.assertEqual(falhas, [])
            self.assertEqual([i["chave"] for i in emitidos], [self.chave])
            # The same cell through hdtex_frames with the same sprites, sheet and regions.
            png = Path(tmp) / "folha.png"
            Image.frombytes("RGBA", (256, 128), dq.gs_to_png_alpha(self.gs)).save(png, format="PNG")
            cap = hf.Capture("teste", [hf.Sprite("t", (32, 32, 64, 64), 100.0, 100.0, True),
                                       hf.Sprite("t", (64, 32, 96, 64), 132.0, 100.0, True)],
                         {"t": hf.TextureInfo("T8", str(png))})
            regioes = [r for lista in hu.parse_regions(str(self._grade(tmp)), lambda m: None).values() for r in lista]
            quadros = [q for q in hf.collect_frames([cap], regioes, frozenset({"paineis"}), lambda m: None)
                       if q.key == self.chave]
            ups = Path(tmp) / "ups"
            hf.write_frames(quadros, str(Path(tmp) / "q"), None)
            ups.mkdir()
            hu.run(str(Path(tmp) / "q"), str(ups), bicubic, warn=lambda m: None)
            hf.cut_cells(quadros, str(ups), str(Path(tmp) / "c"), lambda m: None)
            with Image.open(env.path(item)) as ours, Image.open(Path(tmp) / "c" / "paineis" / f"{self.chave}.png") as ref:
                self.assertEqual(ours.size, (34 * 4, 34 * 4))
                self.assertEqual(ours.tobytes(), ref.convert("RGBA").tobytes())

    def _grade(self, tmp: str) -> Path:
        caminho = Path(tmp) / "grade.txt"
        caminho.write_bytes(("\r\n".join(rb.GRADE_ANTIGA) + "\r\n").encode("utf-8"))
        return caminho

    def test_draw_alem_do_registro_falha_os_paineis(self):
        with scratch_tmp("rb_alem_") as tmp:
            emitidos, falhas = [], []
            env = env_de(tmp, emitidos, falhas)
            contextos = self._tsv(tmp, self._linhas(y1_alvo=200))
            with mock.patch.object(rb, "CHAVES_PAINEIS", frozenset({self.chave})):
                rb._produzir([self._item()], env, FabricaFalsa(), lambda: JogoFalso(self.registros), contextos)
            self.assertEqual(emitidos, [])
            self.assertEqual(len(falhas), 1)
            self.assertIn("reads past its record", falhas[0][1])

    def test_cabecalho_errado_falha_os_paineis(self):
        with scratch_tmp("rb_cab_") as tmp:
            emitidos, falhas = [], []
            env = env_de(tmp, emitidos, falhas)
            contextos = self._tsv(tmp, self._linhas(), cabecalho=["captura", "folha"])
            with mock.patch.object(rb, "CHAVES_PAINEIS", frozenset({self.chave})):
                rb._produzir([self._item()], env, FabricaFalsa(), lambda: JogoFalso(self.registros), contextos)
            self.assertEqual(emitidos, [])
            self.assertIn("unexpected header", falhas[0][1])

    def test_folha_sem_registro_falha_os_paineis(self):
        with scratch_tmp("rb_folha_") as tmp:
            emitidos, falhas = [], []
            env = env_de(tmp, emitidos, falhas)
            contextos = self._tsv(tmp, self._linhas())
            vazio = JogoFalso({})
            with mock.patch.object(rb, "CHAVES_PAINEIS", frozenset({self.chave})):
                rb._produzir([self._item()], env, FabricaFalsa(), lambda: vazio, contextos)
            self.assertEqual(emitidos, [])
            self.assertEqual(len(falhas), 1)


class PesoEBlocosTests(unittest.TestCase):
    """Weights, and cells made in blocks with a stop seen between the blocks."""

    def setUp(self):
        self.gs = folha_sintetica(64, 64, seed=5)
        self.fonte = ("menu/t.pak", "icone", 16)
        self.jogo = JogoFalso({(self.fonte[0], self.fonte[1], self.fonte[2]): (64, 64, self.gs)})
        self.itens = [item_celula("botoes", self.fonte, (64, 64), r, self.gs)
                      for r in ((8, 8, 16, 16), (24, 8, 16, 16), (8, 24, 16, 16))]

    def test_peso_de_painel_e_de_celula(self):
        painel = {"grupo": "paineis", "chave": "x", "tamanho": [32, 32]}
        celula = {"grupo": "botoes", "chave": "y", "tamanho": [16, 16]}
        self.assertEqual(rb.peso(painel), 465)
        self.assertEqual(rb.peso(celula), 43)

    def test_celulas_saem_em_blocos(self):
        chamadas: list[int] = []

        def fabrica(model, profile):
            def upscaler(src, dst):
                chamadas.append(sum(len(arquivos) for _, _, arquivos in os.walk(src)))
                bicubic(src, dst)
            return upscaler

        with scratch_tmp("rb_blocos_") as tmp:
            emitidos, falhas = [], []
            env = env_de(tmp, emitidos, falhas)
            with mock.patch.object(rb, "BLOCO_CELULAS", 2):
                rb._produzir(self.itens, env, fabrica, lambda: self.jogo)
            self.assertEqual(falhas, [])
            self.assertEqual(chamadas, [2, 1])  # one upscaler batch per block
            self.assertEqual(len(emitidos), 3)

    def test_parada_entre_blocos_nao_faz_o_bloco_seguinte(self):
        cancel = threading.Event()
        chamadas: list[str] = []

        def fabrica(model, profile):
            def upscaler(src, dst):
                chamadas.append(src)
                bicubic(src, dst)
                cancel.set()
            return upscaler

        with scratch_tmp("rb_parada_") as tmp:
            emitidos, falhas = [], []
            env = env_de(tmp, emitidos, falhas, cancel)
            with mock.patch.object(rb, "BLOCO_CELULAS", 1):
                with self.assertRaises(hu.Cancelled):
                    rb._produzir(self.itens, env, fabrica, lambda: self.jogo)
            self.assertEqual(len(chamadas), 1)  # the second block never started
            self.assertFalse(env.path(self.itens[1]).exists())
            self.assertNotIn(self.itens[1]["chave"], [i["chave"] for i in emitidos])


class JogoTim2Tests(unittest.TestCase):
    """Jogo reads a raw TIM2 record (entrada tim2) at its offset, in a container with no IM3 directory."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        largura, altura = 16, 4
        imagem = bytes((x + y) & 0xFF for y in range(altura) for x in range(largura))
        clut = b"".join(bytes((i, 255 - i, i // 2, 0x80)) for i in range(256))
        cabecalho = b"TIM2" + bytes((3, 0)) + struct.pack("<H", 1) + bytes(8)
        figura = struct.pack("<IIIHH", 48 + len(imagem) + len(clut), len(clut), len(imagem), 48, 256)
        figura += struct.pack("<BBBBHH", 0, 1, 3, 5, largura, altura) + struct.pack("<QQII", 0, 0, 0, 0)
        self.registro = cabecalho + figura + imagem + clut
        self.contenor = b"\x11" * 37 + self.registro + b"\x22" * 20
        arquivo = mock.Mock()
        arquivo.read_container.return_value = self.contenor
        patcher = mock.patch.object(dq, "Archive", return_value=arquivo)
        patcher.start()
        self.addCleanup(patcher.stop)
        self.jogo = rb.Jogo(Path(self.tmp.name))

    def test_le_o_registro_no_deslocamento(self):
        w, h, gs = self.jogo.registro("menu/mticon.pac", "tim2", 37, "linear")
        self.assertEqual((w, h), (16, 4))
        self.assertEqual((w, h, gs), dq.decode_record(self.registro, "linear"))

    def test_magic_errado_no_deslocamento_falha(self):
        with self.assertRaises(dq.Dq8TextureError):
            self.jogo.registro("menu/mticon.pac", "tim2", 36, "linear")

    def test_alfa_metade_is_cached_apart_from_the_raw_record(self):
        w, h, gs = self.jogo.registro("menu/mticon.pac", "tim2", 37, "linear")
        halved = self.jogo.registro("menu/mticon.pac", "tim2", 37, "linear", dq.ALFA_METADE)
        self.assertEqual(halved, (w, h, dq.apply_alfa(gs, dq.ALFA_METADE)))
        self.assertNotEqual(halved[2], gs)
        # The record read without alfa is still the one as decoded, after the call with alfa.
        self.assertEqual(self.jogo.registro("menu/mticon.pac", "tim2", 37, "linear"), (w, h, gs))

    def test_unknown_alfa_fails_with_a_clear_message(self):
        with self.assertRaisesRegex(dq.Dq8TextureError, "unknown alfa 'dobro'"):
            self.jogo.registro("menu/mticon.pac", "tim2", 37, "linear", "dobro")


if __name__ == "__main__":
    unittest.main()
