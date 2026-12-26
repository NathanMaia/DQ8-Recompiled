"""Tests for receitas_janelas and receitas_folhas. No GPU and no game data.

The upscaler is a bicubic 4x function, the folhas are synthetic gradients, and the game archive
is replaced by a loader. The checks against pacote.json and folhas.json read only repository files.
"""

from __future__ import annotations

import json
import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

from PIL import Image  # noqa: E402

import hdtex_frames as hf  # noqa: E402
import hdtex_upscale as hu  # noqa: E402
import receitas_comum as rc  # noqa: E402
import receitas_folhas as rf  # noqa: E402
import receitas_janelas as rj  # noqa: E402


def bicubica(src: str, dst: str) -> None:
    """Stand-in upscaler: every PNG of src, 4x bicubic, same name in dst."""
    for nome in os.listdir(src):
        if nome.endswith(".png"):
            with Image.open(os.path.join(src, nome)) as im:
                rgba = im.convert("RGBA")
            big = rgba.resize((rgba.width * 4, rgba.height * 4), Image.Resampling.BICUBIC)
            big.save(os.path.join(dst, nome))


def gradiente(seed: int, w: int, h: int, alfa: bool = True) -> Image.Image:
    """Smooth colours (the bicubic colour check passes) with a block pattern of alpha."""
    im = Image.new("RGBA", (w, h))
    px = im.load()
    for y in range(h):
        for x in range(w):
            a = (255 if (x // 8 + y // 8) % 3 else 0) if alfa else 255
            px[x, y] = ((x * 7 + seed) % 256, (y * 5 + seed) % 256, ((x + y) * 3) % 256, a)
    return im


def pacote() -> list[dict]:
    return json.loads((HERE / "pacote.json").read_text(encoding="utf-8"))["imagens"]


def item_janela(chave: str, entrada: str = "btlcmd0") -> dict:
    return {"grupo": "paineis", "chave": chave, "tamanho": [32, 32], "etapa": 2,
            "receita": {"tipo": "recorte", "modo": "auto"},
            "fonte": {"arquivo": "menu/x.pac", "entrada": entrada, "deslocamento": 0, "paleta": "embutida"},
            "textura": [256, 256], "retangulo": [0, 0, 32, 32]}


class FakeEnv(rc.Env):
    """Env whose upscaler is the bicubic stand-in. emit and fail are recorded."""

    def __init__(self, base: Path) -> None:
        self.emitidos: list[dict] = []
        self.falhas: list[tuple[dict, str]] = []
        (base / "out").mkdir(parents=True, exist_ok=True)
        (base / "work").mkdir(parents=True, exist_ok=True)
        super().__init__(
            game=base / "jogo", out=base / "out", work=base / "work",
            upscaler_exe=base / "realesrgan.exe", models=base / "models",
            emit=lambda item: self.emitidos.append(item),
            fail=lambda item, msg: self.falhas.append((item, msg)))

    def upscaler(self, model, profile=hu.MAIN_PROFILE):
        return bicubica


class SelecaoTests(unittest.TestCase):
    def test_janelas_e_folhas_cobrem_os_125_itens(self):
        itens = pacote()
        janelas = [i for i in itens if rj.serve(i)]
        folhas = [i for i in itens if rf.serve(i)]
        self.assertEqual(len(janelas), 64)
        self.assertEqual(len(folhas), 61)
        self.assertEqual(sum(i["receita"]["tipo"] == "recorte" for i in folhas), 21)
        self.assertEqual(sum(i["receita"]["tipo"] == "celula" for i in folhas), 40)
        self.assertEqual({(i["grupo"], i["chave"]) for i in janelas}
                         & {(i["grupo"], i["chave"]) for i in folhas}, set())
        self.assertEqual({i["tamanho"][0] for i in janelas}, {32})

    def test_chaves_de_folhas_json_estao_no_pacote(self):
        por_chave = {(i["grupo"], i["chave"]): i for i in pacote()}
        for chave, rec in rf.REC.items():
            self.assertIn(chave, por_chave)
            self.assertEqual(por_chave[chave]["receita"]["tipo"], "recorte")
            self.assertEqual(por_chave[chave]["tamanho"], [rec["reg"][2] - rec["reg"][0],
                                                           rec["reg"][3] - rec["reg"][1]])

    def test_folhas_json_tem_20_folhas_fundo_e_pecas(self):
        dados = json.loads((HERE / "folhas.json").read_text(encoding="utf-8"))
        self.assertEqual(len(dados["folhas"]), 20)
        self.assertEqual(len(dados["pecas"]), 11)
        self.assertTrue(all(len(p) == 6 for lista in dados["pecas"].values() for p in lista))
        self.assertEqual(dados["fundo"]["folha"], "nmlcmd2")

    def test_regioes_antes_tem_32_regioes(self):
        with tempfile.TemporaryDirectory() as tmp:
            self.assertEqual(len(rf.regioes_antes(Path(tmp))), 32)


class JanelasMontagemTests(unittest.TestCase):
    def setUp(self):
        self.folhas = {tid: gradiente(i, tw, th)
                       for i, (tid, _a, _n, tw, th, _g) in enumerate(rj.FOLHAS)}

    def test_39_janelas_na_ordem_da_receita(self):
        telas, planta = rj.montar(self.folhas)
        self.assertEqual(len(telas), 39)
        self.assertEqual(telas[0][0], "btlcmd0_1_0_0_0")
        self.assertEqual(telas[1][0], "btlcmd0_1_0_0_1")
        self.assertEqual(telas[0][1].size, (10 * 32, 9 * 32))
        self.assertEqual(telas[1][1].size, (11 * 32, 8 * 32))
        self.assertEqual(telas[2][1].size, (9 * 32, 10 * 32))
        telas2, planta2 = rj.montar(self.folhas)
        self.assertEqual(planta, planta2)

    def test_canto_e_borda_vem_da_grade(self):
        _telas, planta = rj.montar(self.folhas)
        nm, c, pos = planta[0]
        self.assertEqual(c, 32)
        self.assertEqual(pos[0], (hf.cell_key(self.folhas["btlcmd0_1"].crop((0, 0, 32, 32))), 32, 32))
        # last column of the first line is grid column 3 (cu = 3)
        ultimo = pos[7]
        self.assertEqual(ultimo[0], hf.cell_key(self.folhas["btlcmd0_1"].crop((96, 0, 128, 32))))

    def test_media_de_dois_recortes(self):
        with tempfile.TemporaryDirectory() as tmp:
            ups = Path(tmp) / "ups" / "paineis"
            ups.mkdir(parents=True)
            Image.new("RGBA", (136, 136), (255, 0, 0, 255)).save(ups / "w1.png")
            Image.new("RGBA", (136, 136), (0, 0, 255, 255)).save(ups / "w2.png")
            planta = [("w1", 32, [("K", 0, 0)]), ("w2", 32, [("K", 0, 0)])]
            imagens, motivo = rj.medias(planta, Path(tmp) / "ups", {})
            self.assertEqual(motivo, {})
            cor = imagens["K"].getpixel((10, 10))
            self.assertTrue(all(abs(a - b) <= 1 for a, b in zip(cor, (128, 0, 128, 255))), cor)

    def test_janela_com_falha_tira_a_chave_e_da_motivo(self):
        with tempfile.TemporaryDirectory() as tmp:
            ups = Path(tmp) / "ups" / "paineis"
            ups.mkdir(parents=True)
            Image.new("RGBA", (136, 136), (255, 0, 0, 255)).save(ups / "w1.png")
            planta = [("w1", 32, [("K", 0, 0), ("J", 32, 0)]), ("w2", 32, [("K", 0, 0)])]
            imagens, motivo = rj.medias(planta, Path(tmp) / "ups", {"w2": "boom"})
            self.assertNotIn("K", imagens)
            self.assertIn("boom", motivo["K"])
            self.assertIn("J", imagens)
            self.assertNotIn("J", motivo)


class JanelasRunTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.env = FakeEnv(Path(self.tmp.name))
        self.folhas = {tid: gradiente(i, tw, th)
                       for i, (tid, _a, _n, tw, th, _g) in enumerate(rj.FOLHAS)}
        por_nome = {(arq, nome): self.folhas[tid] for tid, arq, nome, _tw, _th, _g in rj.FOLHAS}

        def carrega(game, arquivo, nome, tw, th):
            return por_nome[(arquivo, nome)]
        patcher = mock.patch.object(rj, "carregar_folha", side_effect=carrega)
        patcher.start()
        self.addCleanup(patcher.stop)
        self.addCleanup(self.tmp.cleanup)
        _telas, planta = rj.montar(self.folhas)
        self.chave_a, self.chave_b = planta[0][2][0][0], planta[0][2][1][0]

    def test_run_faz_as_janelas_pedidas_e_recusa_o_que_nao_e_item(self):
        fora = dict(item_janela("0" * 16), grupo="mapaicones")
        rj.run([item_janela(self.chave_a), item_janela(self.chave_b), fora], self.env)
        self.assertEqual(len(self.env.emitidos), 2)
        for chave in (self.chave_a, self.chave_b):
            with Image.open(Path(self.env.out) / "paineis" / (chave + ".png")) as im:
                self.assertEqual(im.size, (136, 136))
        self.assertEqual(len(self.env.falhas), 1)
        self.assertIn("not served", self.env.falhas[0][1])

    def test_item_ja_pronto_nao_refaz_as_janelas(self):
        rj.run([item_janela(self.chave_a)], self.env)
        with mock.patch.object(rj, "azulejos", side_effect=AssertionError("GPU work")):
            rj.run([item_janela(self.chave_a)], self.env)
        self.assertEqual(len(self.env.emitidos), 2)

    def test_chave_fora_das_janelas_falha(self):
        rj.run([item_janela("f" * 16)], self.env)
        self.assertEqual(len(self.env.falhas), 1)
        self.assertIn("does not come out", self.env.falhas[0][1])


    def test_progresso_das_janelas_sobe_sem_passar_de_0_9(self):
        avancos: list[float] = []
        self.env.on_advance = lambda items, fraction: avancos.append(fraction)
        rj.run([item_janela(self.chave_a), item_janela(self.chave_b)], self.env)
        self.assertTrue(avancos)
        self.assertEqual(avancos, sorted(avancos))
        self.assertLessEqual(max(avancos), 0.9 + 1e-9)


class ComporIsolaTests(unittest.TestCase):
    def test_compor_cola_celula_antiga_no_lugar(self):
        orig = gradiente(3, 256, 128, alfa=False)
        chave00 = hf.cell_key(orig.crop((0, 0, 32, 32)))
        regioes = [hu.Region("paineis", 256, 128, 0, 0, 256, 128, 32, 32, "nearest", False)]
        base = Image.new("RGBA", (258 * 4, 130 * 4))
        rec = {"grupo": "paineis", "rotulo": "syscmd2", "estado": [256, 128], "reg": [0, 0, 256, 128]}
        antiga = mock.Mock(return_value=Image.new("RGBA", (128, 128), (10, 200, 30, 255)))
        with mock.patch.object(rf, "ANTIGAS", frozenset({("paineis", chave00)})):
            out = rf.compor(base, orig, rec, regioes, antiga, lambda k: 1 / 0)
        self.assertEqual(out.getpixel((4 + 10, 4 + 10)), (10, 200, 30, 255))
        self.assertNotEqual(out.getpixel((4 + 4 * 40, 4 + 4 * 10)), (10, 200, 30, 255))
        antiga.assert_called_once_with("paineis", chave00, 32, 32)

    def test_compor_sem_celula_antiga_levanta_faltam(self):
        orig = gradiente(3, 256, 128, alfa=False)
        chave00 = hf.cell_key(orig.crop((0, 0, 32, 32)))
        regioes = [hu.Region("paineis", 256, 128, 0, 0, 256, 128, 32, 32, "nearest", False)]
        rec = {"grupo": "paineis", "rotulo": "syscmd2", "estado": [256, 128], "reg": [0, 0, 256, 128]}

        def falta(grupo, chave, w, h):
            raise rf.Faltam("missing")
        with mock.patch.object(rf, "ANTIGAS", frozenset({("paineis", chave00)})):
            with self.assertRaises(rf.Faltam):
                rf.compor(Image.new("RGBA", (258 * 4, 130 * 4)), orig, rec, regioes, falta, None)

    def test_agrupa_junta_leituras_vizinhas(self):
        self.assertEqual(rf.agrupa([(0, 0, 10, 10), (1, 0, 10, 10)]), [(0, 0, 10, 10)])
        self.assertEqual(len(rf.agrupa([(0, 0, 10, 10), (50, 50, 60, 60)])), 2)

    def test_dentro(self):
        self.assertTrue(rf.dentro((1, 1, 2, 2), (0, 0, 3, 3)))
        self.assertFalse(rf.dentro((0, 0, 4, 2), (0, 0, 3, 3)))

    def test_soma_satura(self):
        a = Image.new("L", (1, 1), 10)
        self.assertEqual(rf.soma(a, Image.new("L", (1, 1), 20), Image.new("L", (1, 1), 5)).getpixel((0, 0)), 25)
        self.assertEqual(rf.soma(a, Image.new("L", (1, 1), 0), Image.new("L", (1, 1), 30)).getpixel((0, 0)), 0)


class FolhasRunTests(unittest.TestCase):
    """Synthetic folhas through the whole run(): upscale, compose, isola, save."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.env = FakeEnv(Path(self.tmp.name))
        self.canvas = gradiente(5, 256, 128)
        self.chave = hf.cell_key(self.canvas.crop((0, 0, 256, 128)))
        self.chave32 = hf.cell_key(self.canvas.crop((0, 0, 32, 32)))
        patcher = mock.patch.object(rj, "carregar_folha", return_value=self.canvas)
        patcher.start()
        self.addCleanup(patcher.stop)
        patcher = mock.patch.object(rj, "azulejos", return_value=({}, {}))
        patcher.start()
        self.addCleanup(patcher.stop)

    def _item(self, grupo: str, tamanho: list[int]) -> dict:
        return {"grupo": grupo, "chave": self.chave, "tamanho": tamanho, "etapa": 2,
                "receita": {"tipo": "recorte", "modo": "auto"},
                "fonte": {"arquivo": "a", "entrada": "b", "deslocamento": 0, "paleta": "embutida"},
                "textura": tamanho, "retangulo": [0, 0] + tamanho}

    def _rec(self, grupo: str, rotulo: str) -> dict:
        return {"grupo": grupo, "rotulo": rotulo, "arq": "a", "folha": "b", "estado": [256, 128],
                "img": [256, 128], "reg": [0, 0, 256, 128], "chave": self.chave}

    def test_paineis_sem_celula_antiga_falha_citando_o_arquivo(self):
        rec = self._rec("paineis", "syscmd2")
        with mock.patch.dict(rf.REC, {("paineis", self.chave): rec}), \
                mock.patch.object(rf, "ANTIGAS", frozenset({("paineis", self.chave32)})):
            rf.run([self._item("paineis", [256, 128])], self.env)
        self.assertEqual(self.env.emitidos, [])
        self.assertEqual(len(self.env.falhas), 1)
        self.assertIn("receitas_basicas", self.env.falhas[0][1])

    def test_paineis_com_celula_antiga_gera_a_folha(self):
        rec = self._rec("paineis", "syscmd2")
        antiga = Path(self.env.out) / "paineis" / (self.chave32 + ".png")
        antiga.parent.mkdir(parents=True, exist_ok=True)
        Image.new("RGBA", (136, 136), (10, 200, 30, 255)).save(antiga)
        with mock.patch.dict(rf.REC, {("paineis", self.chave): rec}), \
                mock.patch.object(rf, "ANTIGAS", frozenset({("paineis", self.chave32)})):
            rf.run([self._item("paineis", [256, 128])], self.env)
        self.assertEqual(self.env.falhas, [])
        with Image.open(Path(self.env.out) / "paineis" / (self.chave + ".png")) as im:
            self.assertEqual(im.size, (258 * 4, 130 * 4))
            self.assertEqual(im.getpixel((4 + 10, 4 + 10)), (10, 200, 30, 255))

    def test_retrato_antigo_sem_marca_falha_e_a_folha_nao_sai(self):
        rec = self._rec("paineis", "syscmd2")
        retrato = Path(self.env.out) / "retratos" / (self.chave32 + ".png")
        retrato.parent.mkdir(parents=True, exist_ok=True)
        Image.new("RGBA", (136, 136), (10, 200, 30, 255)).save(retrato)
        regioes = [hu.Region("retratos", 256, 128, 0, 0, 256, 128, 32, 32, "nearest", False)]
        with mock.patch.dict(rf.REC, {("paineis", self.chave): rec}), \
                mock.patch.object(rf, "regioes_antes", return_value=regioes), \
                mock.patch.object(rf, "ANTIGAS", frozenset({("retratos", self.chave32)})):
            rf.run([self._item("paineis", [256, 128])], self.env)
        self.assertEqual(self.env.emitidos, [])
        self.assertEqual(len(self.env.falhas), 1)
        self.assertIn("receitas_basicas", self.env.falhas[0][1])
        self.assertFalse((Path(self.env.out) / "paineis" / (self.chave + ".png")).exists())

    def test_retrato_gravado_com_save_gera_a_folha(self):
        rec = self._rec("paineis", "syscmd2")
        self.env.save({"grupo": "retratos", "chave": self.chave32},
                      Image.new("RGBA", (136, 136), (10, 200, 30, 255)))
        regioes = [hu.Region("retratos", 256, 128, 0, 0, 256, 128, 32, 32, "nearest", False)]
        with mock.patch.dict(rf.REC, {("paineis", self.chave): rec}), \
                mock.patch.object(rf, "regioes_antes", return_value=regioes), \
                mock.patch.object(rf, "ANTIGAS", frozenset({("retratos", self.chave32)})):
            rf.run([self._item("paineis", [256, 128])], self.env)
        self.assertEqual(self.env.falhas, [])
        with Image.open(Path(self.env.out) / "paineis" / (self.chave + ".png")) as im:
            self.assertEqual(im.size, (258 * 4, 130 * 4))
            self.assertEqual(im.getpixel((4 + 10, 4 + 10)), (10, 200, 30, 255))

    def test_mapaicones_gera_a_folha_ampliada(self):
        chave = hf.cell_key(self.canvas.crop((0, 0, 128, 64)))
        rec = dict(self._rec("mapaicones", "dng_sys"), reg=[0, 0, 128, 64], chave=chave)
        item = dict(self._item("mapaicones", [128, 64]), chave=chave)
        with mock.patch.dict(rf.REC, {("mapaicones", chave): rec}):
            rf.run([item], self.env)
        self.assertEqual(self.env.falhas, [])
        with Image.open(Path(self.env.out) / "mapaicones" / (chave + ".png")) as im:
            self.assertEqual(im.size, (130 * 4, 66 * 4))

    def test_fundo_da_loja_gera_a_folha_em_3_por_3(self):
        fundo = self._rec("paineis", "nmlcmd2")
        with mock.patch.object(rf, "FUNDO", fundo), \
                mock.patch.dict(rf.REC, {("paineis", self.chave): fundo}):
            rf.run([self._item("paineis", [256, 128])], self.env)
        self.assertEqual(self.env.falhas, [])
        with Image.open(Path(self.env.out) / "paineis" / (self.chave + ".png")) as im:
            self.assertEqual(im.size, (258 * 4, 130 * 4))


class CelulasTests(unittest.TestCase):
    """The 40 window cells of the folhas: celulas of folhas.json."""

    @classmethod
    def setUpClass(cls):
        cls.por_chave = {(i["grupo"], i["chave"]): i for i in pacote()}

    def test_celulas_sao_as_40_celulas_de_paineis_com_a_fonte_da_folha(self):
        self.assertEqual(len(rf.CELULAS), 40)
        fontes = {"nmlcmd0_shp": ("menu/csn_1.pak", "nmlcmd0"),
                  "nmlcmd1": ("menu/csn_1.pak", "nmlcmd1"),
                  "gaiji2": ("meswin/gaiji2_1.img", "gaiji2")}
        linhas = {"nmlcmd0_shp": 3, "nmlcmd1": 9, "gaiji2": 28}
        rotulos = {r["rotulo"] for r in rf.REC.values()}
        for (grupo, chave), cel in rf.CELULAS.items():
            item = self.por_chave[(grupo, chave)]
            self.assertEqual(grupo, "paineis")
            self.assertEqual(item["receita"]["tipo"], "celula", chave)
            self.assertEqual(item["tamanho"], [32, 32], chave)
            self.assertEqual(item["retangulo"], cel["retangulo"], chave)
            self.assertIn(cel["rotulo"], rotulos)
            fonte = (item["fonte"]["arquivo"], item["fonte"]["entrada"])
            self.assertEqual(fonte, fontes[cel["rotulo"]], chave)
            self.assertEqual(item["receita"]["linha_regioes"], linhas[cel["rotulo"]], chave)
            self.assertEqual(cel["linha_regioes"], linhas[cel["rotulo"]], chave)

    def test_celulas_estao_nas_grades_da_folha(self):
        for (_grupo, chave), cel in rf.CELULAS.items():
            celulas = {(gx + k % 4 * c, gy + k // 4 * c, c, c)
                       for gx, gy, c in rf.GRADES[cel["rotulo"]] for k in range(16)}
            self.assertIn(tuple(cel["retangulo"]), celulas, chave)

    def test_celulas_nao_entram_na_composicao_antiga(self):
        for chave in rf.CELULAS:
            self.assertNotIn(chave, rf.ANTIGAS)


class CelulasRunTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.env = FakeEnv(Path(self.tmp.name))
        self.grupo, self.chave = next(iter(rf.CELULAS))
        self.item = {(i["grupo"], i["chave"]): i for i in pacote()}[(self.grupo, self.chave)]

    def test_run_salva_o_azulejo_da_chave(self):
        azulejo = Image.new("RGBA", (136, 136), (12, 34, 56, 255))
        with mock.patch.object(rj, "azulejos", return_value=({self.chave: azulejo}, {})) as azulejos:
            rf.run([self.item], self.env)
        azulejos.assert_called_once()
        self.assertEqual(self.env.falhas, [])
        self.assertEqual(len(self.env.emitidos), 1)
        with Image.open(Path(self.env.out) / "paineis" / (self.chave + ".png")) as im:
            self.assertEqual(im.size, (136, 136))
            self.assertEqual(im.getpixel((0, 0)), (12, 34, 56, 255))

    def test_run_sem_azulejo_falha_com_o_motivo(self):
        motivo = {self.chave: "window w1 failed: boom"}
        with mock.patch.object(rj, "azulejos", return_value=({}, motivo)):
            rf.run([self.item], self.env)
        self.assertEqual(self.env.emitidos, [])
        self.assertEqual(len(self.env.falhas), 1)
        self.assertIn("boom", self.env.falhas[0][1])


class PesoEProgressoFolhasTests(unittest.TestCase):
    """Weights of the folhas items, and progress that reaches the window cells they wait for."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.env = FakeEnv(Path(self.tmp.name))
        self.avancos: list[tuple[int, float]] = []
        self.env.on_advance = lambda items, fraction: self.avancos.append((len(items), round(fraction, 6)))
        self.por_chave = {(i["grupo"], i["chave"]): i for i in pacote()}

    def test_pesos_por_tipo_de_item(self):
        grupo, chave = next(iter(rf.CELULAS))
        self.assertEqual(rf.peso(self.por_chave[(grupo, chave)]), 60)
        fundo = self.por_chave[(rf.FUNDO["grupo"], rf.FUNDO["chave"])]
        self.assertEqual(rf.peso(fundo), 2890)
        folha = next(r for r in rf.REC.values() if r["grupo"] == "paineis" and r is not rf.FUNDO)
        self.assertEqual(rf.peso(self.por_chave[(folha["grupo"], folha["chave"])]), 1190)
        mapa = next(r for r in rf.REC.values() if r["grupo"] == "mapaicones")
        self.assertEqual(rf.peso(self.por_chave[(mapa["grupo"], mapa["chave"])]), 420)
        self.assertEqual(rf.peso({"grupo": "mapas", "chave": "0" * 16, "tamanho": [4, 4],
                                  "receita": {"tipo": "recorte"}}), 100)

    def test_progresso_da_celula_chega_aos_azulejos(self):
        grupo, chave = next(iter(rf.CELULAS))
        item = self.por_chave[(grupo, chave)]

        def azulejos(env, folhas=None, progress=None):
            self.assertIsNotNone(progress)
            progress("upscale", 1, 2)
            return ({chave: Image.new("RGBA", (136, 136), (12, 34, 56, 255))}, {})

        with mock.patch.object(rj, "azulejos", side_effect=azulejos):
            rf.run([item], self.env)
        self.assertEqual(self.env.falhas, [])
        self.assertEqual(self.avancos, [(1, 0.45)])  # half of the 0..0.9 range of the one item


if __name__ == "__main__":
    unittest.main()
