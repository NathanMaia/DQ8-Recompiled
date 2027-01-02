"""Recipes for the map group: grupo mapas, the navimark02 icons and the marcador.

run(items, env) follows the contract in receitas_comum.py. Served here (atende):
- every mapas item of pacote.json, 223 in all: 27 town maps ('padrao'), 9 plain
  maps ('planos'), 42 sheets of the world map ('mundo'), 128 navigation lines
  ('linhas') and 17 full screens ('telas');
- the mapaicones with a 'celula' recipe, the 8 navimark02 icons ('icone');
- the marcador, one cell ('marcador').
The 7 mapaicones with a 'recorte' recipe are not served here.

Every picture goes through hu.run. The main profile is hu.MAIN_PROFILE (-t 200),
except the plain maps, the lines, the world map and the full screens, which take one
704-texel tile (PERFIS). RESERVE_PROFILE is the fallback when the GPU refuses a run.
The maps use realesrgan-x4plus; the icons and the marcador use realesrgan-x4plus-anime.
The alpha is bicubic, except for the lines and the world map:

- padrao: the town maps, the cell as it is.
- planos: the plain maps, the cell as it is, at 704 texels.
- telas: the full screens, the cell as it is, at 704 texels. The four control screens (opm01,
  opm02, opm03, torisetsu) get their PS2 layer from receitas_controles.com_ps2 before the save.
- linhas: the drawing is in the alpha. The inverted alpha goes in as opaque ink
  on white. The model's grey comes back as alpha, clamped to the 1-texel range of
  the source, and the colour comes from a ramp of the texture's own alpha-to-grey
  relation.
- mundo: the 42 sheets form a 6x7 mosaic. Each sheet is upscaled with MARGEM
  texels of its real neighbours on every side, then cut back to its own output.
- icone, marcador: the cell as it is, with the anime model.
"""

from __future__ import annotations

import json
import os
import re
import shutil
import tempfile
from collections import OrderedDict
from pathlib import Path

from PIL import Image, ImageChops

import dq8_textures as dq
import hdtex_upscale as hu
import receitas_controles
from receitas_comum import Env

CATALOGO = Path(__file__).with_name("pacote.json")
MODELO_MAPA = "realesrgan-x4plus"
MODELO_ICONE = "realesrgan-x4plus-anime"
MODELO_MARCADOR = "realesrgan-x4plus-anime"
# Items per upscaler run: small, so that each finished item is emitted soon after.
BLOCO = 8
# Cell of a world-map sheet, and of the town and plain maps.
W, H = 512, 448
MUNDO_LINHAS, MUNDO_COLUNAS = 6, 7
# Texels of real neighbour context around a world-map sheet.
MARGEM = 64
ORDEM = ("marcador", "icone", "padrao", "planos", "mundo", "linhas", "telas")
MODELOS = {
    "marcador": MODELO_MARCADOR,
    "icone": MODELO_ICONE,
    "padrao": MODELO_MAPA,
    "planos": MODELO_MAPA,
    "mundo": MODELO_MAPA,
    "linhas": MODELO_MAPA,
    "telas": MODELO_MAPA,
}
# Tile profile of the main upscaler per family; the others use hu.MAIN_PROFILE (-t 200).
# Measured against the approved package: the town maps and the icons reproduce it at 200.
# The plain maps, the world map and the lines need one 704-texel tile: at 200 the sea
# plains differ by up to 3.16 on average (limit 1.0) and the world map by 1.35, while at
# 704 they reproduce the approved byte for byte. At 200 the lines differ by up to 0.20.
# The full screens (telas) are new and not measured on their own: they take the plain maps' tile.
PERFIS = {
    "planos": hu.Profile(tile=704, jobs="1:1:1"),
    "mundo": hu.Profile(tile=704, jobs="1:1:1"),
    "linhas": hu.Profile(tile=704, jobs="1:1:1"),
    "telas": hu.Profile(tile=704, jobs="1:1:1"),
}

_FOLHA = re.compile(r"menu/wmap/[a-f]0[0-6]\.img")
_LINHA = re.compile(r"naviline\d*$")
_PLANOS = frozenset(("sea_navi", "wmap", "nabibase", "monmap", "map_app"))
# The 17 full screens: 512x448 records of these 11 files, read as recorte. The Square Enix logo of
# title_1.img is left out. The names are exact: title/wmap.img is a plain map, not a full screen.
_TELAS = frozenset((
    "menu/torisetsu_1.img", "title/title_1.img", "menu/morimemo_1.pak", "menu/msteam_bg1.img",
    "event/system/opm01.img", "event/system/opm02.img", "event/system/opm03.img",
    "event/system/opm04.img", "event/system/opm05.img", "event/system/opm06.img",
    "event/system/opm07.img",
))


def atende(item: dict) -> bool:
    """True for the items of pacote.json that this module makes."""
    if item["grupo"] == "mapas":
        return True
    if item["grupo"] in ("mapaicones", "marcador"):
        return item.get("receita", {}).get("tipo") == "celula"
    return False


def familia(item: dict) -> str:
    """Recipe of an item this module serves: marcador, icone, padrao, planos, mundo, linhas or telas."""
    if item["grupo"] == "marcador":
        return "marcador"
    if item["grupo"] == "mapaicones":
        return "icone"
    arquivo, nome = item["fonte"]["arquivo"], item["fonte"]["entrada"]
    if arquivo in _TELAS:
        return "telas"
    if _FOLHA.fullmatch(arquivo) and nome == arquivo[10:13]:
        return "mundo"
    if _LINHA.search(nome):
        return "linhas"
    if nome in _PLANOS or nome.endswith("_wmap"):
        return "planos"
    return "padrao"


# Work of an item per family in ms (the estimate gerar_pacote uses for progress), measured per item in
# a full generation from scratch. The marcador is the one item of its family, and its time also holds
# the setup of this module (the maps catalogue, about 6 s), which the run pays once, before it.
# The full screens are not measured yet: their weight is borrowed from planos, the same model and tile.
PESOS = {"marcador": 7000, "icone": 150, "padrao": 2450, "planos": 2640, "mundo": 3160, "linhas": 1940,
         "telas": 2640}


def peso(item: dict) -> int:
    """Work of an item of this module in ms, by its family."""
    if not atende(item):
        return 100
    return PESOS[familia(item)]


def _recorte(gs: bytes, largura: int, altura: int, x: int, y: int, cw: int, ch: int) -> bytes:
    """Cell (x, y, cw, ch) of a GS-scale RGBA picture of largura x altura texels."""
    if x < 0 or y < 0 or x + cw > largura or y + ch > altura:
        raise ValueError(f"celula {cw}x{ch} em ({x},{y}) fora da textura {largura}x{altura}")
    return b"".join(gs[((y + r) * largura + x) * 4:((y + r) * largura + x + cw) * 4]
                    for r in range(ch))


class _Jogo:
    """DATA.HD6 and DATA.DAT of the extracted game, read by name. Nothing is written."""

    def __init__(self, pasta: Path) -> None:
        self.arquivo = dq.Archive(pasta / "DATA.HD6", pasta / "DATA.DAT")

    def celula(self, item: dict) -> Image.Image:
        """Cell of an item as PNG-scale RGBA (alpha 0..255), checked against its region key."""
        fonte = item["fonte"]
        dados = self.arquivo.read_container(fonte["arquivo"])
        refs = [r for r in dq.refs_in_container(fonte["arquivo"], 0, dados)
                if r.name == fonte["entrada"]]
        # The record named by pacote.json goes first; the others are tried after it.
        refs.sort(key=lambda r: r.offset != fonte["deslocamento"])
        x, y, cw, ch = item["retangulo"]
        textura = tuple(item["textura"])
        modo = item["receita"]["modo"]
        for ref in refs:
            registro = dados[ref.offset:ref.offset + ref.size]
            for m in dict.fromkeys((modo, "auto", "linear")):
                try:
                    w, h, gs = dq.decode_record(registro, m)
                except dq.Dq8TextureError:
                    continue
                if (w, h) != textura:
                    continue
                celula = _recorte(gs, w, h, x, y, cw, ch)
                if dq.region_key(celula, cw, ch) == item["chave"]:
                    return Image.frombytes("RGBA", (cw, ch), dq.gs_to_png_alpha(celula))
        raise ValueError(f"chave {item['chave']} nao confere em "
                         f"{fonte['arquivo']}/{fonte['entrada']}")


def _catalogo() -> list[dict]:
    with open(CATALOGO, encoding="utf-8") as arq:
        return json.load(arq)["imagens"]


def _posicao(item: dict) -> tuple[int, int]:
    """(row, column) of a world-map sheet: 'a00' is row 0, column 0; 'f06' row 5, column 6."""
    nome = item["fonte"]["entrada"]
    return "abcdef".index(nome[0]), int(nome[1:])


def _mosaico(celulas: dict[tuple[int, int], Image.Image], checar=None) -> Image.Image:
    """The sheets side by side, with MARGEM texels of replicated edge around them. checar, when given,
    is called before each sheet is pasted (it raises hu.Cancelled to stop)."""
    mos = Image.new("RGBA", (MUNDO_COLUNAS * W, MUNDO_LINHAS * H))
    for (r, c), cel in celulas.items():
        if checar is not None:
            checar()
        mos.paste(cel, (c * W, r * H))
    return hu.pad_edge(mos, MARGEM)


def _folha_com_vizinhos(mos: Image.Image, r: int, c: int) -> Image.Image:
    """Sheet (r, c) with MARGEM texels of its neighbours on every side."""
    x, y = c * W, r * H
    return mos.crop((x, y, x + W + 2 * MARGEM, y + H + 2 * MARGEM))


def _recorte_mundo(saida: Image.Image) -> Image.Image:
    """Cuts the sheet, with its 1-texel border, out of the upscaled context."""
    esperado = ((W + 2 * MARGEM + 2) * hu.FACTOR, (H + 2 * MARGEM + 2) * hu.FACTOR)
    if saida.size != esperado:
        raise ValueError(f"saida {saida.size}, esperado {esperado}")
    return saida.crop((MARGEM * hu.FACTOR, MARGEM * hu.FACTOR,
                       (MARGEM + W + 2) * hu.FACTOR, (MARGEM + H + 2) * hu.FACTOR))


def _tinta(origem: Image.Image) -> Image.Image:
    """The alpha as opaque ink: 255 minus alpha, as grey, on white."""
    t = ImageChops.invert(origem.getchannel("A"))
    return Image.merge("RGBA", (t, t, t, Image.new("L", t.size, 255)))


def _rampa(origem: Image.Image) -> list[int]:
    """Table alpha -> grey of the texture, interpolated at the levels the texture does not use."""
    raw = origem.tobytes()
    soma, n = [0] * 256, [0] * 256
    for i in range(0, len(raw), 4):
        a = raw[i + 3]
        soma[a] += raw[i] + raw[i + 1] + raw[i + 2]
        n[a] += 3
    pts = [(0, 255.0)] + [(a, soma[a] / n[a]) for a in range(1, 256) if n[a]]
    if pts[-1][0] < 255:
        pts.append((255, max(0.0, pts[-1][1] - (255 - pts[-1][0]))))
    lut, j = [], 0
    for a in range(256):
        while pts[j + 1][0] < a:
            j += 1
        (a0, v0), (a1, v1) = pts[j], pts[j + 1]
        lut.append(round(v0 + (v1 - v0) * (a - a0) / (a1 - a0)))
    return lut


def _alfa_linha(saida: Image.Image, origem: Image.Image) -> Image.Image:
    """Alpha from the model's grey answer, colour from the texture's own ramp."""
    alfa = ImageChops.invert(saida.convert("L"))
    alfa = hu.clamp_to_local_range(alfa, hu.pad_edge(origem.getchannel("A"), 1))
    cor = alfa.point(_rampa(origem))
    return Image.merge("RGBA", (cor, cor, cor, alfa))


def _final(fam: str, saida: Image.Image, origem: Image.Image | None) -> Image.Image:
    saida = saida.convert("RGBA")
    if fam == "mundo":
        return _recorte_mundo(saida)
    if fam == "linhas":
        return _alfa_linha(saida, origem)
    return saida


def _upscalers(env: Env, fam: str, cache: dict) -> tuple:
    """(main, reserve) upscalers of a family, made once per run."""
    if fam not in cache:
        cache[fam] = (env.upscaler(MODELOS[fam], PERFIS.get(fam, hu.MAIN_PROFILE)),
                      env.upscaler(MODELOS[fam], hu.RESERVE_PROFILE))
    return cache[fam]


def _upscale(fam: str, preparados: list, pasta: Path, env: Env, ups: dict) -> dict[str, str]:
    """Writes the captures of one batch and runs hu.run. Returns the errors by capture name."""
    cap_dir = pasta / "captura"
    for item, _origem, captura in preparados:
        grupo_dir = cap_dir / item["grupo"]
        grupo_dir.mkdir(parents=True, exist_ok=True)
        w, h = captura.size
        captura.save(grupo_dir / f"{item['chave']}_{w}x{h}.png", format="PNG")
    principal, reserva = _upscalers(env, fam, ups)
    resumo = hu.run(str(cap_dir), str(pasta / "saida"), principal, fallback=reserva,
                    work=str(pasta), cancel=env.cancel,
                    progress=env.progress([item for item, _origem, _captura in preparados]))
    return {os.path.basename(caminho): msg for caminho, msg in resumo["errors"]}


def _lote(fam: str, lote: list, jogo: _Jogo, mundo, env: Env, ups: dict) -> None:
    preparados = []  # (item, origin cell or None, capture image)
    for item in lote:
        try:
            _checar(env)
            if fam == "mundo":
                r, c = _posicao(item)
                origem, captura = None, _folha_com_vizinhos(mundo, r, c)
            else:
                origem = jogo.celula(item)
                captura = _tinta(origem) if fam == "linhas" else origem
        except hu.Cancelled:
            raise
        except Exception as erro:  # one item that cannot be read does not stop the batch
            env.fail(item, str(erro))
            continue
        preparados.append((item, origem, captura))
    if not preparados:
        return
    pasta = Path(tempfile.mkdtemp(prefix="rm_", dir=str(env.work)))
    try:
        try:
            erros = _upscale(fam, preparados, pasta, env, ups)
        except hu.Cancelled:
            raise
        except Exception as erro:
            for item, _origem, _captura in preparados:
                env.fail(item, f"upscaler: {erro}")
            return
        for item, origem, captura in preparados:
            w, h = captura.size
            nome = f"{item['chave']}_{w}x{h}.png"
            if nome in erros:
                env.fail(item, erros[nome])
                continue
            saida = pasta / "saida" / item["grupo"] / f"{item['chave']}.png"
            if not saida.is_file():
                env.fail(item, "realesrgan nao gerou a saida")
                continue
            try:
                with Image.open(saida) as im:
                    final = _final(fam, im.convert("RGBA"), origem)
                if fam == "telas":
                    final = receitas_controles.com_ps2(final, item["chave"])
                env.save(item, final)
            except hu.Cancelled:
                raise
            except Exception as erro:
                env.fail(item, str(erro))
                continue
            env.emit(item)
    finally:
        shutil.rmtree(pasta, ignore_errors=True)


def _checar(env: Env) -> None:
    if env.cancel.is_set():
        raise hu.Cancelled()


def run(items: list[dict], env: Env) -> None:
    """Makes the items this module serves. See the module docstring."""
    _checar(env)
    env.work.mkdir(parents=True, exist_ok=True)
    grupos: OrderedDict[str, list[dict]] = OrderedDict((f, []) for f in ORDEM)
    vistos: set[tuple[str, str]] = set()
    pendentes: list[dict] = []
    for item in items:
        if not atende(item):
            env.fail(item, "fora do escopo de receitas_mapas")
            continue
        if env.done(item):
            env.emit(item)
            continue
        chave = (item["grupo"], item["chave"])
        if chave in vistos:
            continue
        vistos.add(chave)
        grupos[familia(item)].append(item)
        pendentes.append(item)
    if not pendentes:
        return
    try:
        jogo = _Jogo(Path(env.game))
    except OSError as erro:
        for item in pendentes:
            env.fail(item, f"jogo nao aberto: {erro}")
        return
    mundo = None
    if grupos["mundo"]:
        try:
            pos = {_posicao(item): item for item in _catalogo()
                   if item["grupo"] == "mapas" and familia(item) == "mundo"}
            if len(pos) != MUNDO_LINHAS * MUNDO_COLUNAS:
                raise ValueError(f"{len(pos)} folhas do mapa-mundi no catalogo")
            celulas: dict[tuple[int, int], Image.Image] = {}
            for rc, item in pos.items():
                _checar(env)
                celulas[rc] = jogo.celula(item)
            mundo = _mosaico(celulas, lambda: _checar(env))
        except hu.Cancelled:
            raise
        except Exception as erro:
            for item in grupos["mundo"]:
                env.fail(item, f"mosaico do mapa-mundi: {erro}")
            grupos["mundo"] = []
    ups: dict = {}
    for fam in ORDEM:
        for i in range(0, len(grupos[fam]), BLOCO):
            _checar(env)
            _lote(fam, grupos[fam][i:i + BLOCO], jogo, mundo, env, ups)
