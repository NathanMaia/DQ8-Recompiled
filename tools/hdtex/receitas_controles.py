"""Recipes for the control variants of four full screens: the groups mapas_xbox and mapas_nintendo,
and the PS2 pictures of the same four screens in the group mapas.

run(items, env) follows the contract in receitas_comum.py. Served here (atende): the 8 items of
mapas_xbox and mapas_nintendo, the Xbox Series and the Switch 2 Pro variants of four screens of the
mapas group. Each variant is the finished mapas picture of its key (made by receitas_mapas) with
a layer of controles/ composed over it:

- opm02 (25674b2394f5ea2e) and opm01 (f27d986bc545a8d3): the controls screen. The PS2 pad is
  erased from the panel, the pad layer goes on top and, on the Xbox and Switch 2 Pro pads, the
  words Walk and Run change places, as the stick sits above the D-pad on these pads. The badges
  are in the layers. Only the box CAIXA changes. opm01 is the same screen 27 texels (108 px)
  lower, so its base is read 108 px down, composed, and pasted back 108 px down.
- opm03 (86dab6f3f9d84560): the action screen, its face-button layer goes over the base.
- torisetsu (b606bc74f107427a): the flight screen, its face-button layer goes over the base.

com_ps2 makes the PS2 picture of the same four keys in the group mapas, with the ps2 layers and
without the words changing places. receitas_mapas calls it on every full screen before the save,
so the PS2 pictures of the four keys carry their layer; every other picture is returned as it is.

Nothing is upscaled here, so no GPU is used. The layers are the PNG files of controles/, drawn by
controles/controles.py. The tests of test_receitas_controles.py pin what each variant paints: the
layers, the words that change places, and the PS2 pad erased inside CAIXA.

The base must be finished before this module runs: it runs in stage 3, right after receitas_mapas
(RECIPE_MODULES of gerar_pacote.py). A variant whose base is missing fails alone.
"""

from __future__ import annotations

from pathlib import Path

from PIL import Image, ImageDraw, ImageFilter

import hdtex_upscale as hu
from receitas_comum import Env

HERE = Path(__file__).resolve().parent
CAMADAS = HERE / "controles"
BASE = "mapas"
# Size of every picture here: the 4x texture of a 512 x 448 screen with its one-texel border.
TAMANHO = (2056, 1800)
# The platform of each group, and the name of its layers in controles/ (<platform>-<layer>.png).
# com_ps2 uses the platform "ps2" for the PS2 pictures of the group mapas, which is not in here.
PLATAFORMA = {"mapas_xbox": "xbox", "mapas_nintendo": "nintendo"}
# Each variant: key -> (layer, vertical shift of the base in px). opm01 is opm02 moved down by 27
# texels (108 px); the shift was measured on the original texels, with no horizontal shift.
VARIANTES = {
    "25674b2394f5ea2e": ("controls", 0),    # opm02
    "f27d986bc545a8d3": ("controls", 108),  # opm01
    "86dab6f3f9d84560": ("action", 0),      # opm03
    "b606bc74f107427a": ("flight", 0),      # torisetsu
}
# The only part of a controls screen that changes, as (x0, y0, x1, y1). Nothing outside it moves.
CAIXA = (300, 320, 1500, 1410)
# The polygon of the pad's outline, and the strokes that cover the sticks and the cables, on the
# panel (the soft mask of _fundo).
_CONTORNO = [(700, 1080), (715, 850), (790, 570), (930, 560), (1000, 560), (1130, 560), (1270, 570),
             (1345, 850), (1345, 1080), (1200, 1080), (1110, 1030), (950, 1030), (860, 1080)]
_TRACOS = [[(820, 392), (850, 620)], [(696, 543), (840, 655)], [(1236, 392), (1208, 620)],
           [(1363, 543), (1220, 655)], [(1408, 695), (1205, 770)], [(1424, 847), (1260, 830)],
           [(1416, 1000), (1205, 885)], [(1158, 850), (1195, 970), (1363, 1150)],
           [(624, 848), (850, 828)], [(792, 1316), (950, 945)], [(1266, 1316), (1110, 945)]]
# Work of an item in ms (the estimate gerar_pacote uses for progress): the controls screens, which
# redraw the panel and compose the layer, and the face-button screens, which only compose the layer.
# The medians of 20 runs each, one item at a time, from the finished base to the saved PNG.
PESO_TELA = 510
PESO_CAMADA = 420


def atende(item: dict) -> bool:
    """True for the 8 items of mapas_xbox and mapas_nintendo that this module makes."""
    return item["grupo"] in PLATAFORMA and item["chave"] in VARIANTES


def peso(item: dict) -> int:
    """Work of an item of this module in ms: a controls screen costs more than a layer."""
    if not atende(item):
        return 100
    return PESO_TELA if VARIANTES[item["chave"]][0] == "controls" else PESO_CAMADA


def _checar(env: Env) -> None:
    if env.cancel.is_set():
        raise hu.Cancelled()


def _camada(plataforma: str, nome: str) -> Image.Image:
    """A layer of controles/ as RGBA. Raises ValueError when the file is not there."""
    caminho = CAMADAS / f"{plataforma}-{nome}.png"
    if not caminho.is_file():
        raise ValueError(f"missing layer {caminho}")
    with Image.open(caminho) as im:
        return im.convert("RGBA")


def _base(env: Env, chave: str) -> Image.Image:
    """The finished mapas picture of chave as RGBA. Raises ValueError when receitas_mapas has not
    made it (the file is missing or not finished) or when its size is not TAMANHO."""
    item = {"grupo": BASE, "chave": chave}
    if not env.done(item):
        raise ValueError(f"base picture missing or not finished: {env.path(item)} (made by receitas_mapas)")
    with Image.open(env.path(item)) as im:
        base = im.convert("RGBA")
    if base.size != TAMANHO:
        raise ValueError(f"base picture {base.size}, expected {TAMANHO}: {env.path(item)}")
    return base


def _fundo(src: Image.Image) -> Image.Image:
    """The panel with the PS2 pad erased. Inside the soft mask of the pad's outline, the rows of src
    are repeated strip by strip (their own pattern, with a period of 152 rows); outside it, src."""
    o = src.copy()
    periodo = 152

    def faixa(x0: int, x1: int, sy: int, nx: int, y: int) -> None:
        o.paste(src.crop((x0, sy, x1, sy + 1)), (nx, y))

    for y in range(455, 1260):
        a = 617 + (y - 617) % periodo
        t = 313 + (y - 313) % periodo
        c = 340 + (y - 340) % 220
        faixa(262, 485, a, 682, y)
        faixa(905, 945, t, 905, y)
        faixa(945, 1110, c, 945, y)
        faixa(1110, 1165, t, 1110, y)
        faixa(165, 480, a, 1165, y)
    mascara = Image.new("L", src.size, 0)
    desenho = ImageDraw.Draw(mascara)
    desenho.polygon(_CONTORNO, fill=255)
    for tracos in _TRACOS:
        desenho.line(tracos, fill=255, width=30)
    mascara = mascara.filter(ImageFilter.GaussianBlur(3))
    return Image.composite(o, src, mascara)


def _tela(base: Image.Image, plataforma: str, desloca: int) -> Image.Image:
    """The controls screen: the panel with the pad erased, the pad layer and, on every pad but the
    PS2 one, the words Walk and Run swapped. src is the base read desloca px down; only CAIXA is
    pasted back."""
    src = base.crop((0, desloca, base.width, desloca + base.height))
    im = _fundo(src)
    im.alpha_composite(_camada(plataforma, "controls"))
    if plataforma != "ps2":
        # the stick sits above the D-pad on the Xbox and Switch 2 Pro pads, so the words swap places
        palavra_a = src.crop((312, 786, 450, 842))
        palavra_b = src.crop((443, 1254, 581, 1310))
        im.paste(palavra_b, (312, 786))
        im.paste(palavra_a, (443, 1254))
    # The paste replaces the pixels, alpha included: the base's transparency stays as it is.
    saida = base.copy()
    saida.paste(im.crop(CAIXA), (CAIXA[0], CAIXA[1] + desloca))
    return saida


def _sobreposta(base: Image.Image, plataforma: str, nome: str) -> Image.Image:
    """The base with a face-button layer composed over it (straight alpha, the PNG convention)."""
    saida = base.copy()
    saida.alpha_composite(_camada(plataforma, nome))
    return saida


def _variante(item: dict, env: Env) -> Image.Image:
    """The picture of one variant item, RGBA at TAMANHO."""
    camada, desloca = VARIANTES[item["chave"]]
    base = _base(env, item["chave"])
    plataforma = PLATAFORMA[item["grupo"]]
    if camada == "controls":
        return _tela(base, plataforma, desloca)
    return _sobreposta(base, plataforma, camada)


def com_ps2(imagem: Image.Image, chave: str) -> Image.Image:
    """The picture of a full screen of the group mapas, with its PS2 layer composed over it when
    chave is one of the four control screens; any other picture is returned as it is. On a controls
    screen only CAIXA changes, and the words stay where they are, as the PS2 pad has them."""
    if chave not in VARIANTES:
        return imagem
    if imagem.size != TAMANHO:
        raise ValueError(f"picture {imagem.size}, expected {TAMANHO}: {chave}")
    camada, desloca = VARIANTES[chave]
    if camada == "controls":
        return _tela(imagem, "ps2", desloca)
    return _sobreposta(imagem, "ps2", camada)


def run(items: list[dict], env: Env) -> None:
    """Makes the items this module serves. A finished item is emitted without being made again."""
    for item in items:
        if not atende(item):
            env.fail(item, "not served by receitas_controles")
        elif env.done(item):
            env.emit(item)
        else:
            _checar(env)
            try:
                imagem = _variante(item, env)
                env.save(item, imagem)
            except hu.Cancelled:
                raise
            except Exception as erro:  # one variant that cannot be made does not stop the others
                env.fail(item, str(erro))
                continue
            env.emit(item)
