"""Tests for receitas_icones. Synthetic records, fake upscalers and the checks of the package
tables; no game data and no realesrgan-ncnn-vulkan are needed. The real run of the 434 cells
is the acceptance of T5, not a unit test."""

from __future__ import annotations

import json
import os
import random
import sys
import tempfile
import threading
import unittest
from pathlib import Path
from unittest import mock

from PIL import Image, ImageFilter, ImageOps

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import dq8_textures as dq  # noqa: E402
import hdtex_upscale as hu  # noqa: E402
import receitas_basicas as rb  # noqa: E402
import receitas_comum as rc  # noqa: E402
import receitas_folhas as rf  # noqa: E402
import receitas_icones as ri  # noqa: E402
import receitas_janelas as rj  # noqa: E402
import receitas_mapas as rm  # noqa: E402

PACOTE = HERE / "pacote.json"
BICUBIC = Image.Resampling.BICUBIC


def scratch_tmp(prefix: str) -> tempfile.TemporaryDirectory:
    """A temporary folder under HDTEX_TEST_TMP when that variable is set, else the system temp."""
    return tempfile.TemporaryDirectory(prefix=prefix, dir=os.environ.get("HDTEX_TEST_TMP") or None)


def carregar_itens() -> list[dict]:
    return json.loads(PACOTE.read_text(encoding="utf-8"))["imagens"]


def folha_sintetica(w: int, h: int, seed: int, transparentes=()) -> bytes:
    """GS-scale RGBA bytes (alpha 0..0x80) of a w x h sheet; the texels in transparentes have alpha 0."""
    rng = random.Random(seed)
    out = bytearray(rng.getrandbits(8) for _ in range(w * h * 4))
    out[3::4] = bytes(rng.randint(1, 0x80) for _ in range(w * h))
    for x, y in transparentes:
        out[(y * w + x) * 4 + 3] = 0
    return bytes(out)


def recorte(gs: bytes, w: int, x: int, y: int, cw: int, ch: int) -> bytes:
    return b"".join(gs[((y + r) * w + x) * 4:((y + r) * w + x + cw) * 4] for r in range(ch))


def item_celula(grupo: str, fonte: tuple, textura: tuple, retangulo: tuple, gs: bytes) -> dict:
    x, y, cw, ch = retangulo
    return {
        "grupo": grupo,
        "chave": dq.region_key(recorte(gs, textura[0], x, y, cw, ch), cw, ch),
        "tamanho": [cw, ch],
        "etapa": 1,
        "receita": {"tipo": "celula", "modo": "auto", "linha_regioes": 1, "celula": [0, 0]},
        "fonte": {"arquivo": fonte[0], "entrada": fonte[1], "deslocamento": fonte[2], "paleta": "embutida"},
        "textura": list(textura),
        "retangulo": list(retangulo),
    }


class JogoFalso:
    """Stands in for rb.Jogo: records by (arquivo, entrada, deslocamento)."""

    def __init__(self, registros: dict) -> None:
        self.registros = registros

    def registro(self, arquivo: str, entrada: str, deslocamento: int, modo: str, alfa: str | None = None):
        if (arquivo, entrada, deslocamento) not in self.registros:
            raise rb.ContextoErro(f"{arquivo}/{entrada} at {deslocamento}: no record")
        w, h, gs = self.registros[(arquivo, entrada, deslocamento)]
        return w, h, dq.apply_alfa(gs, alfa)


def env_de(tmp: str, emitidos: list, falhas: list, cancel: threading.Event | None = None,
           emitir=None) -> rc.Env:
    base = Path(tmp)
    return rc.Env(game=base, out=base / "out", work=base / "work", upscaler_exe=base / "x.exe",
                  models=base, emit=emitir or emitidos.append,
                  fail=lambda item, msg: falhas.append((item["chave"], msg)),
                  cancel=cancel or threading.Event())


def ampliar(src: str, dst: str, escala: int, transformar=None) -> None:
    """Fake upscaler: every PNG of src, escala x nearest into dst under the same name. Its blocks keep
    the colour of their texel exactly, as a faithful model does, so the colour check passes on the
    synthetic cells (random pixels would not pass a smooth model's limit)."""
    for nome in sorted(os.listdir(src)):
        with Image.open(os.path.join(src, nome)) as im:
            rgb = im.convert("RGB")
        saida = rgb.resize((rgb.width * escala, rgb.height * escala), Image.Resampling.NEAREST)
        if transformar is not None:
            saida = transformar(saida)
        saida.save(os.path.join(dst, nome), format="PNG")


class FabricaFalsa:
    """Stands in for env.upscaler. Each run is recorded as (model, profile, scale, models, names).
    hook(model, profile, src, dst) runs before a run and may raise. transformar maps a model name to
    (function, n): the function changes the output of the n-th run of that model (0-based)."""

    def __init__(self, hook=None, transformar=None) -> None:
        self.hook = hook
        self.transformar = transformar or {}
        self.contagem: dict[str, int] = {}
        self.lotes: list[tuple] = []

    def __call__(self, model, profile=hu.MAIN_PROFILE, *, scale=hu.FACTOR, models=None):
        def up(src: str, dst: str) -> None:
            numero = self.contagem.get(model, 0)
            self.contagem[model] = numero + 1
            self.lotes.append((model, profile, scale, models, sorted(os.listdir(src))))
            if self.hook is not None:
                self.hook(model, profile, src, dst)
            alvo = self.transformar.get(model)
            funcao = alvo[0] if alvo is not None and alvo[1] == numero else None
            ampliar(src, dst, scale, funcao)

        return up


class DonoTests(unittest.TestCase):
    """The declaration of the 434 cells: one owner each, and the table counts."""

    def test_pertence_so_os_434_itens(self):
        itens = carregar_itens()
        feitos = [i for i in itens if ri.pertence(i)]
        self.assertEqual(len(feitos), 434)
        self.assertEqual(sum(1 for i in feitos if i["grupo"] == "icones"), 359)
        self.assertEqual(sum(1 for i in feitos if i["grupo"] == "retratos"), 75)
        self.assertEqual({i["receita"]["tipo"] for i in feitos}, {"celula"})

    def test_cada_um_dos_434_tem_um_so_dono(self):
        donos = {"receitas_basicas": rb.pertence, "receitas_icones": ri.pertence,
                 "receitas_janelas": rj.serve, "receitas_mapas": rm.atende, "receitas_folhas": rf.serve}
        for item in carregar_itens():
            if not (item["grupo"] in ri.GRUPOS and item["receita"]["tipo"] == "celula"):
                continue
            quem = [nome for nome, declara in donos.items() if declara(item)]
            self.assertEqual(quem, ["receitas_icones"], item["chave"])

    def test_os_pesos_dos_modulos_existem(self):
        self.assertTrue(callable(ri.peso))
        self.assertEqual(ri.peso({"grupo": "icones", "chave": "x"}), ri.PESO_CELULA)
        self.assertGreater(ri.PESO_CELULA, 0)

    def test_modelos_de_thirdparty_estao_no_lugar(self):
        self.assertTrue(os.path.isfile(os.path.join(ri.PASTA_FSM, ri.MODELO_FSM + ".param")))
        self.assertTrue(os.path.isfile(os.path.join(ri.PASTA_ANIME, ri.MODELO_ANIME + ".param")))


class CelulaTests(unittest.TestCase):
    """The pipeline on synthetic cells, through fake upscalers."""

    def setUp(self):
        transparentes = [(x, y) for x in range(8, 12) for y in range(8, 24)]
        self.gs = folha_sintetica(64, 64, seed=7, transparentes=transparentes)
        self.fonte = ("menu/t.pak", "icone", 16)
        self.jogo = JogoFalso({self.fonte: (64, 64, self.gs)})
        self.icone = item_celula("icones", self.fonte, (64, 64), (8, 8, 16, 16), self.gs)

    def test_entrada_e_rgb_cru_com_8_texels_sem_preenchimento(self):
        entradas: dict[str, Image.Image] = {}

        def guardar(model, profile, src, dst):
            if not entradas:
                for nome in os.listdir(src):
                    with Image.open(os.path.join(src, nome)) as im:
                        entradas[nome] = im.copy()

        with scratch_tmp("ri_entrada_") as tmp:
            emitidos, falhas = [], []
            env = env_de(tmp, emitidos, falhas)
            ri._produzir([self.icone], env, FabricaFalsa(hook=guardar), lambda: self.jogo)
            self.assertEqual(falhas, [])
            cel = Image.frombytes("RGBA", (16, 16), recorte(self.gs, 64, 8, 8, 16, 16))
            cru = cel.convert("RGB")
            entrada = entradas["0000.png"]
            self.assertEqual(entrada.mode, "RGB")
            self.assertEqual(entrada.size, (16 + 16, 16 + 16))
            self.assertEqual(entrada.crop((8, 8, 24, 24)).tobytes(), cru.tobytes())
            self.assertEqual(entrada.tobytes(), hu.pad_edge(cru, hu.CONTEXT).tobytes())

    def test_saida_tem_o_tamanho_de_hoje_e_a_marca(self):
        retrato = item_celula("retratos", self.fonte, (64, 64), (16, 16, 48, 48), self.gs)
        with scratch_tmp("ri_tamanho_") as tmp:
            emitidos, falhas = [], []
            env = env_de(tmp, emitidos, falhas)
            ri._produzir([self.icone, retrato], env, FabricaFalsa(), lambda: self.jogo)
            self.assertEqual(falhas, [])
            self.assertEqual({i["chave"] for i in emitidos}, {self.icone["chave"], retrato["chave"]})
            with Image.open(env.path(self.icone)) as im:
                self.assertEqual(im.size, ((16 + 2) * 4, (16 + 2) * 4))
            with Image.open(env.path(retrato)) as im:
                self.assertEqual(im.size, ((48 + 2) * 4, (48 + 2) * 4))
            self.assertTrue(env.done(self.icone))
            self.assertTrue(env.done(retrato))

    def test_tres_corridas_por_bloco_com_modelo_escala_e_pasta_certos(self):
        itens = [item_celula("icones", self.fonte, (64, 64), r, self.gs)
                 for r in ((8, 8, 16, 16), (24, 8, 16, 16), (8, 24, 16, 16))]
        fab = FabricaFalsa()
        with scratch_tmp("ri_corridas_") as tmp:
            emitidos, falhas = [], []
            env = env_de(tmp, emitidos, falhas)
            with mock.patch.object(ri, "BLOCO_CELULAS", 2):
                ri._produzir(itens, env, fab, lambda: self.jogo)
            self.assertEqual(falhas, [])
            self.assertEqual(len(emitidos), 3)
        self.assertEqual(len(fab.lotes), 6)  # 2 blocks x 3 runs
        primeiro = fab.lotes[:3]
        self.assertEqual([lote[0] for lote in primeiro], [ri.MODELO_FSM, ri.MODELO_ANIME, ri.MODELO_ANIME])
        self.assertEqual([lote[2] for lote in primeiro], [4, 2, 2])
        self.assertEqual([lote[3] for lote in primeiro], [ri.PASTA_FSM, ri.PASTA_ANIME, ri.PASTA_ANIME])
        self.assertEqual({lote[1] for lote in fab.lotes}, {hu.MAIN_PROFILE})
        self.assertEqual(primeiro[1][4], primeiro[2][4])  # the second anime run takes the first one's output
        self.assertEqual(fab.lotes[3][4], ["0000.png"])  # the second block has the third cell only

    def test_composicao_e_a_da_receita(self):
        w, h = 16, 16
        rng = random.Random(3)
        tamanho = ((w + 16) * 4, (h + 16) * 4)
        fsm = Image.frombytes("RGB", tamanho, bytes(rng.getrandbits(8) for _ in range(tamanho[0] * tamanho[1] * 3)))
        anime = Image.frombytes("RGB", tamanho, bytes(rng.getrandbits(8) for _ in range(tamanho[0] * tamanho[1] * 3)))
        alfa = Image.frombytes("L", (w + 16, h + 16), bytes(rng.getrandbits(8) for _ in range((w + 16) * (h + 16))))
        saida = ri._compor(fsm, anime, alfa, w, h)
        self.assertEqual(saida.mode, "RGBA")
        self.assertEqual(saida.size, ((w + 2) * 4, (h + 2) * 4))
        nitida = anime.filter(ImageFilter.UnsharpMask(radius=2.5, percent=40, threshold=1))
        caixa = (28, 28, 28 + (w + 2) * 4, 28 + (h + 2) * 4)
        esperado_rgb = Image.blend(fsm, nitida, 0.5).crop(caixa)
        self.assertEqual(saida.convert("RGB").tobytes(), esperado_rgb.tobytes())
        grande = alfa.resize((alfa.width * 4, alfa.height * 4), BICUBIC).crop(caixa)
        self.assertEqual(saida.getchannel("A").tobytes(), grande.tobytes())

    def test_pipeline_mistura_as_saidas_que_os_modelos_devolveram(self):
        # Each fake output is changed after its model ran, and keeps what it returned: the FSM run
        # gets +24 on R, the second ANIME run (index 1) gets +8 on B, capped at 255.
        devolvidas: dict[str, Image.Image] = {}

        def somar(canal: int, valor: int, nome: str):
            def funcao(imagem: Image.Image) -> Image.Image:
                bandas = list(imagem.split())
                bandas[canal] = bandas[canal].point(lambda v: min(255, v + valor))
                devolvidas[nome] = Image.merge("RGB", bandas)
                return devolvidas[nome]
            return funcao

        fab = FabricaFalsa(transformar={ri.MODELO_FSM: (somar(0, 24, "fsm"), 0),
                                        ri.MODELO_ANIME: (somar(2, 8, "anime"), 1)})
        with scratch_tmp("ri_pipeline_") as tmp:
            emitidos, falhas = [], []
            env = env_de(tmp, emitidos, falhas)
            ri._produzir([self.icone], env, fab, lambda: self.jogo)
            self.assertEqual(falhas, [])
            self.assertEqual([i["chave"] for i in emitidos], [self.icone["chave"]])
            with Image.open(env.path(self.icone)) as im:
                salvo = im.convert("RGB")
        nitida = devolvidas["anime"].filter(ImageFilter.UnsharpMask(radius=2.5, percent=40, threshold=1))
        esperado = Image.blend(devolvidas["fsm"], nitida, 0.5).crop((28, 28, 100, 100))
        self.assertEqual(salvo.tobytes(), esperado.tobytes())

    def test_reserva_quando_a_gpu_recusa_o_perfil_principal(self):
        # The three MAIN runs of the cell, in order: FSM, anime1, anime2.
        principais = [
            (ri.MODELO_FSM, hu.MAIN_PROFILE, hu.FACTOR, ri.PASTA_FSM),
            (ri.MODELO_ANIME, hu.MAIN_PROFILE, ri.FATOR_ANIME, ri.PASTA_ANIME),
            (ri.MODELO_ANIME, hu.MAIN_PROFILE, ri.FATOR_ANIME, ri.PASTA_ANIME),
        ]

        def recusa_a_principal(k):
            vistas: list[str] = []

            def recusa(model, profile, src, dst):
                if profile == hu.MAIN_PROFILE:
                    vistas.append(model)
                    if len(vistas) == k + 1:  # the k-th MAIN run, 0-based
                        raise hu.UpscaleFailed("vkAllocateMemory failed -2")

            return recusa

        for k in range(3):
            with self.subTest(k=k):
                fab = FabricaFalsa(hook=recusa_a_principal(k))
                with scratch_tmp("ri_reserva_") as tmp:
                    emitidos, falhas = [], []
                    env = env_de(tmp, emitidos, falhas)
                    ri._produzir([self.icone], env, fab, lambda: self.jogo)
                self.assertEqual(falhas, [])
                self.assertEqual([i["chave"] for i in emitidos], [self.icone["chave"]])
                esperado = []
                for posicao, corrida in enumerate(principais):
                    esperado.append(corrida)
                    if posicao == k:  # the RESERVE of the refused run comes right after it
                        esperado.append((corrida[0], hu.RESERVE_PROFILE, corrida[2], corrida[3]))
                self.assertEqual([lote[:4] for lote in fab.lotes], esperado)
                self.assertEqual(fab.lotes[k][4], fab.lotes[k + 1][4])  # the reserve takes the same input

    def test_reserva_recusada_falha_os_itens(self):
        def recusa(model, profile, src, dst):
            if model == ri.MODELO_FSM:
                raise hu.UpscaleFailed("vkAllocateMemory failed -2")

        with scratch_tmp("ri_recusada_") as tmp:
            emitidos, falhas = [], []
            env = env_de(tmp, emitidos, falhas)
            ri._produzir([self.icone], env, FabricaFalsa(hook=recusa), lambda: self.jogo)
            self.assertEqual(emitidos, [])
            self.assertEqual(len(falhas), 1)
            self.assertIn("vkAllocateMemory failed", falhas[0][1])
            self.assertFalse(env.path(self.icone).exists())

    def test_cor_fora_do_limite_recusa_a_saida_do_modelo(self):
        for modelo, limite in ((ri.MODELO_FSM, "FSM"), (ri.MODELO_ANIME, "ANIME")):
            with self.subTest(modelo=modelo):
                # The first run of the ANIME model is its first pass: inverting it leaves the second one inverted.
                fab = FabricaFalsa(transformar={modelo: (ImageOps.invert, 0)})
                with scratch_tmp("ri_cor_") as tmp:
                    emitidos, falhas = [], []
                    env = env_de(tmp, emitidos, falhas)
                    ri._produzir([self.icone], env, fab, lambda: self.jogo)
                    self.assertEqual(emitidos, [])
                    self.assertEqual(len(falhas), 1)
                    self.assertIn(f"{limite} colour is off", falhas[0][1])
                    self.assertFalse(env.path(self.icone).exists())

    def test_cancelamento_entre_as_corridas_nao_salva_o_bloco(self):
        cancel = threading.Event()

        def para_depois_do_fsm(model, profile, src, dst):
            if model == ri.MODELO_FSM:
                cancel.set()

        with scratch_tmp("ri_parada_") as tmp:
            emitidos, falhas = [], []
            env = env_de(tmp, emitidos, falhas, cancel)
            with self.assertRaises(hu.Cancelled):
                ri._produzir([self.icone], env, FabricaFalsa(hook=para_depois_do_fsm), lambda: self.jogo)
            self.assertEqual(emitidos, [])
            self.assertFalse(env.path(self.icone).exists())

    def test_retomada_nao_refaz_o_que_tem_marca(self):
        posicoes = ((8, 8, 16, 16), (24, 8, 16, 16), (8, 24, 16, 16), (24, 24, 16, 16))
        itens = [item_celula("icones", self.fonte, (64, 64), r, self.gs) for r in posicoes]
        cancel = threading.Event()
        emitidos1: list[dict] = []

        def emitir(item):
            emitidos1.append(item)
            if len(emitidos1) == 2:  # the first block is finished: stop before the second one
                cancel.set()

        with scratch_tmp("ri_retomada_") as tmp:
            falhas = []
            env1 = env_de(tmp, [], falhas, cancel, emitir=emitir)
            with mock.patch.object(ri, "BLOCO_CELULAS", 2):
                with self.assertRaises(hu.Cancelled):
                    ri._produzir(itens, env1, FabricaFalsa(), lambda: self.jogo)
            self.assertEqual(len(emitidos1), 2)
            feitos = itens[:2]
            marcas = {i["chave"]: os.stat(env1.path(i)).st_mtime_ns for i in feitos}
            for i in feitos:
                self.assertTrue(env1.done(i))
            for i in itens[2:]:
                self.assertFalse(env1.done(i))

            emitidos2, falhas2 = [], []
            env2 = env_de(tmp, emitidos2, falhas2)
            fab = FabricaFalsa()
            with mock.patch.object(ri, "BLOCO_CELULAS", 2):
                ri._produzir(itens, env2, fab, lambda: self.jogo)
            self.assertEqual(falhas2, [])
            self.assertEqual(len(emitidos2), 4)
            self.assertEqual(len(fab.lotes), 3)  # only the second block: three runs
            self.assertEqual(fab.lotes[0][4], ["0000.png", "0001.png"])
            for i in feitos:
                self.assertEqual(os.stat(env2.path(i)).st_mtime_ns, marcas[i["chave"]])

    def test_icone_sem_marca_e_refeito(self):
        with scratch_tmp("ri_sem_marca_") as tmp:
            emitidos, falhas = [], []
            env = env_de(tmp, emitidos, falhas)
            env.path(self.icone).parent.mkdir(parents=True, exist_ok=True)
            Image.new("RGBA", (4, 4), (1, 2, 3, 255)).save(env.path(self.icone), format="PNG")
            self.assertFalse(env.done(self.icone))
            fab = FabricaFalsa()
            ri._produzir([self.icone], env, fab, lambda: self.jogo)
            self.assertEqual(len(fab.lotes), 3)
            self.assertTrue(env.done(self.icone))

    def test_icone_com_marca_nao_e_refeito(self):
        with scratch_tmp("ri_com_marca_") as tmp:
            emitidos, falhas = [], []
            env = env_de(tmp, emitidos, falhas)
            env.save(self.icone, Image.new("RGBA", (4, 4), (1, 2, 3, 255)))
            fab = FabricaFalsa()
            ri._produzir([self.icone], env, fab, lambda: self.jogo)
            self.assertEqual(fab.lotes, [])
            self.assertEqual([i["chave"] for i in emitidos], [self.icone["chave"]])

    def test_modelos_ausentes_falham_os_itens(self):
        def sem_modelo(model, profile=hu.MAIN_PROFILE, *, scale=hu.FACTOR, models=None):
            raise FileNotFoundError("models folder not found")

        with scratch_tmp("ri_modelos_") as tmp:
            emitidos, falhas = [], []
            env = env_de(tmp, emitidos, falhas)
            ri._produzir([self.icone], env, sem_modelo, lambda: self.jogo)
            self.assertEqual(emitidos, [])
            self.assertIn("models folder not found", falhas[0][1])

    def test_dados_do_jogo_ausentes_falham_os_itens(self):
        def sem_jogo():
            raise FileNotFoundError("DATA.DAT")

        with scratch_tmp("ri_sem_jogo_") as tmp:
            emitidos, falhas = [], []
            env = env_de(tmp, emitidos, falhas)
            ri._produzir([self.icone], env, FabricaFalsa(), sem_jogo)
            self.assertEqual(emitidos, [])
            self.assertIn("DATA.DAT", falhas[0][1])

    def test_fora_do_escopo_falha_sem_emitir(self):
        glifo = item_celula("glifos", self.fonte, (64, 64), (24, 24, 22, 24), self.gs)
        with scratch_tmp("ri_escopo_") as tmp:
            emitidos, falhas = [], []
            env = env_de(tmp, emitidos, falhas)
            ri._produzir([glifo], env, FabricaFalsa(), lambda: self.jogo)
            self.assertEqual(emitidos, [])
            self.assertEqual([c for c, _ in falhas], [glifo["chave"]])

    def test_cancelado_antes_de_comecar_levanta_cancelled(self):
        cancel = threading.Event()
        cancel.set()
        with scratch_tmp("ri_cancel_") as tmp:
            emitidos, falhas = [], []
            env = env_de(tmp, emitidos, falhas, cancel)
            with self.assertRaises(hu.Cancelled):
                ri._produzir([self.icone], env, FabricaFalsa(), lambda: self.jogo)
            self.assertEqual(emitidos, [])


if __name__ == "__main__":
    unittest.main()
