"""Icon and portrait recipe of the HD package: the cells of icones (359) and retratos (75).

Each item is one cell of the game. receitas_basicas.Jogo reads the texture record from DATA.DAT
(a raw TIM2 record for the portraits of menu/mticon.pac), and receitas_basicas._celula cuts the
cell and checks it against its region key. Nothing here reads a capture folder.

The recipe is the one the user approved (the "50% FSManga + 50% A4K" column of the approval
tests; it was first run by the standalone script fsm.py, which is not kept here), run with the
models of thirdparty/:

* RGB: the raw RGB of the cell (its transparent colour is not filled), its edges replicated by
  CONTEXT texels on each side. Two branches, each one an upscaler batch per block:
  - FSM: 4x-FSMangaV2 at -s 4 (thirdparty/fsmangav2/models);
  - ANIME: anime4k-x2-vl at -s 2, run twice (2 x 2 = 4), then PIL UnsharpMask(radius=2.5,
    percent=40, threshold=1) (thirdparty/anime4k/models), as sharp(a4k(...), 40) in fsm.py.
  The two 4x images are blended 50/50 with Image.blend. Neither clamp_to_local_range nor
  lowfreq_colour_fix is applied.
* Alpha: the alpha of the cell (the scale of receitas_basicas._celula), its edges replicated the
  same way, upscaled bicubic 4x.
* Output: the cell with one texel of its context on each side, ((w+2)*4) x ((h+2)*4), the size
  hdtex_upscale writes. Before the blend, each model output must keep the colour of its cell
  (hu.opaque_colour_deviation, see LIMITE_DESVIO_FSM and LIMITE_DESVIO_ANIME).

Interface, as gerar_pacote reads it: pertence(item) declares the items, peso(item) gives their
work in ms, and run(items, env) makes them (receitas_comum.Env). Its cells are made before the
sheets of receitas_folhas, which read them from env.out as their old cells.

A block of BLOCO_CELULAS cells is read, upscaled in three runs (FSM, then ANIME twice), and each
cell that came out right is saved with its mark and emitted. A stop is seen before each run and
before each save; a cell with its mark is not made again.
"""

from __future__ import annotations

import shutil
import sys
from collections.abc import Callable
from pathlib import Path

from PIL import Image, ImageFilter

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import dq8_textures as dq  # noqa: E402
import hdtex_upscale as hu  # noqa: E402
import receitas_basicas as rb  # noqa: E402
from receitas_comum import Env  # noqa: E402

FATOR = hu.FACTOR
CONTEXTO = hu.CONTEXT
BORDA = hu.BORDER
BICUBIC = Image.Resampling.BICUBIC
GRUPOS = frozenset({"icones", "retratos"})
# The FSM branch: one 4x pass of the 4x-FSMangaV2 model.
MODELO_FSM = "4x-FSMangaV2"
PASTA_FSM = str(HERE.parents[1] / "thirdparty" / "fsmangav2" / "models")
# The ANIME branch: the 2x model run twice, which makes the 4x.
MODELO_ANIME = "anime4k-x2-vl"
PASTA_ANIME = str(HERE.parents[1] / "thirdparty" / "anime4k" / "models")
FATOR_ANIME = 2
NITIDEZ = {"radius": 2.5, "percent": 40, "threshold": 1}
BLOCO_CELULAS = 64
# Work of a cell in ms (the estimate gerar_pacote uses for progress). Measured on the 363 cells:
# 37.5 s for the whole batch, 0.103 s a cell.
PESO_CELULA = 103
# Limit of the mean colour error of each model output against its cell, weighted by alpha
# (hu.opaque_colour_deviation). Above it the output is refused. Measured on the 363 cells: the FSM
# output is 5.8 to 22.2 (mean 12.0), the ANIME output 0.3 to 7.5 (mean 4.0). The limits are 1.5 times
# the largest of those. A black output scores 42 or more, an inverted one 78 or more.
LIMITE_DESVIO_FSM = 33.0
LIMITE_DESVIO_ANIME = 11.0

# make_upscaler(model, profile, *, scale, models) -> hu.Upscaler; env.upscaler has this shape.
FabricaUpscaler = Callable[..., hu.Upscaler]


class _Motores:
    """The upscalers of the two branches, each with the MAIN_PROFILE and with the RESERVE_PROFILE."""

    def __init__(self, fazer_upscaler: FabricaUpscaler) -> None:
        self.fsm = fazer_upscaler(MODELO_FSM, hu.MAIN_PROFILE, scale=FATOR, models=PASTA_FSM)
        self.fsm_reserva = fazer_upscaler(MODELO_FSM, hu.RESERVE_PROFILE, scale=FATOR, models=PASTA_FSM)
        self.anime = fazer_upscaler(MODELO_ANIME, hu.MAIN_PROFILE, scale=FATOR_ANIME, models=PASTA_ANIME)
        self.anime_reserva = fazer_upscaler(MODELO_ANIME, hu.RESERVE_PROFILE, scale=FATOR_ANIME,
                                            models=PASTA_ANIME)


def pertence(item: dict) -> bool:
    """True when this module makes the item: a cell of the icones or retratos groups."""
    if item.get("receita", {}).get("tipo") != "celula":
        return False
    return item["grupo"] in GRUPOS


def peso(item: dict) -> int:
    """Work of an item of this module in ms (see PESO_CELULA)."""
    return PESO_CELULA


def _checar(env: Env) -> None:
    """Raises hu.Cancelled when the run has been asked to stop."""
    if env.cancel.is_set():
        raise hu.Cancelled()


def _pasta_nova(pasta: Path) -> Path:
    shutil.rmtree(pasta, ignore_errors=True)
    pasta.mkdir(parents=True)
    return pasta


def _passo(principal: hu.Upscaler, reserva: hu.Upscaler, origem: Path, destino: Path) -> None:
    """One upscaler run on a batch folder. When the GPU refuses the MAIN_PROFILE run, the batch is
    made again with the RESERVE_PROFILE, as hu.run does. Cancelled and the other errors go up."""
    _pasta_nova(destino)
    try:
        principal(str(origem), str(destino))
    except hu.UpscaleFailed:
        _pasta_nova(destino)
        reserva(str(origem), str(destino))


def _conferir(saida: Image.Image, fonte: Image.Image, alfa: Image.Image, limite: float, nome: str) -> None:
    """Refuses a model output whose colour is off its cell: hu.opaque_colour_deviation of the output
    against the padded cell (RGB, weighted by the padded alpha)."""
    esperado = (fonte.width * FATOR, fonte.height * FATOR)
    if saida.size != esperado:
        raise ValueError(f"{nome} returned {saida.size}, expected {esperado}")
    desvio = hu.opaque_colour_deviation(saida, fonte, alfa)
    if desvio > limite:
        raise ValueError(f"{nome} colour is off: mean error {desvio:.1f} on texels with alpha, "
                         f"limit {limite:g}")


def _compor(fsm: Image.Image, anime: Image.Image, alfa: Image.Image, w: int, h: int) -> Image.Image:
    """The output of one cell: the blend of its FSM image and its sharpened ANIME image, cut to the
    cell with one texel of context, and the cell's alpha upscaled bicubic with the same cut."""
    anime = anime.filter(ImageFilter.UnsharpMask(**NITIDEZ))
    mistura = Image.blend(fsm, anime, 0.5)
    inicio = (CONTEXTO - BORDA) * FATOR
    caixa = (inicio, inicio, inicio + (w + 2 * BORDA) * FATOR, inicio + (h + 2 * BORDA) * FATOR)
    alfa_grande = alfa.resize((alfa.width * FATOR, alfa.height * FATOR), BICUBIC)
    r, g, b = mistura.crop(caixa).split()
    return Image.merge("RGBA", (r, g, b, alfa_grande.crop(caixa)))


def _bloco(itens: list[dict], env: Env, motores: _Motores, jogo: rb.Jogo, pasta: Path) -> None:
    """One block of cells: their inputs, the three upscaler runs, then each cell that came out right
    is checked, saved with its mark and emitted."""
    entrada = pasta / "entrada"
    entrada.mkdir(parents=True)
    preparados: list[tuple[dict, str, Image.Image, Image.Image]] = []
    for numero, item in enumerate(itens):
        _checar(env)
        try:
            celula = rb._celula(item, jogo)
        except (OSError, ValueError, dq.Dq8TextureError) as erro:
            env.fail(item, str(erro))
            continue
        nome = f"{numero:04d}.png"
        rgb = hu.pad_edge(celula.convert("RGB"), CONTEXTO)
        alfa = hu.pad_edge(celula.getchannel("A"), CONTEXTO)
        rgb.save(entrada / nome, format="PNG")
        preparados.append((item, nome, rgb, alfa))
    if not preparados:
        return
    fsm_dir, anime1, anime2 = pasta / "fsm", pasta / "anime1", pasta / "anime2"
    feitos = [p[0] for p in preparados]
    try:
        _checar(env)
        _passo(motores.fsm, motores.fsm_reserva, entrada, fsm_dir)
        env.advance(feitos, 0.3)
        _checar(env)
        _passo(motores.anime, motores.anime_reserva, entrada, anime1)
        env.advance(feitos, 0.6)
        _checar(env)
        _passo(motores.anime, motores.anime_reserva, anime1, anime2)
        env.advance(feitos, 0.9)
    except hu.Cancelled:
        raise
    except Exception as erro:  # the upscaler could not make the block: its cells fail, the run goes on
        for item, _nome, _rgb, _alfa in preparados:
            env.fail(item, str(erro))
        return
    for item, nome, rgb, alfa in preparados:
        _checar(env)
        caminho_fsm, caminho_anime = fsm_dir / nome, anime2 / nome
        if not (caminho_fsm.is_file() and caminho_anime.is_file()):
            env.fail(item, "upscaler produced no output for this item")
            continue
        try:
            with Image.open(caminho_fsm) as arq:
                fsm = arq.convert("RGB")
            with Image.open(caminho_anime) as arq:
                anime = arq.convert("RGB")
            _conferir(fsm, rgb, alfa, LIMITE_DESVIO_FSM, f"{item['chave']} FSM")
            _conferir(anime, rgb, alfa, LIMITE_DESVIO_ANIME, f"{item['chave']} ANIME")
            cw, ch = item["tamanho"]
            imagem = _compor(fsm, anime, alfa, cw, ch)
        except (OSError, ValueError) as erro:
            env.fail(item, str(erro))
            continue
        env.save(item, imagem)
        env.emit(item)


def _produzir(itens: list[dict], env: Env, fazer_upscaler: FabricaUpscaler,
              abrir_jogo: Callable[[], rb.Jogo]) -> None:
    pendentes: list[dict] = []
    for item in itens:
        if env.cancel.is_set():
            raise hu.Cancelled()
        if not pertence(item):
            env.fail(item, "outside receitas_icones: make it with its own module")
        elif env.done(item):
            env.emit(item)
        else:
            pendentes.append(item)
    if not pendentes:
        return
    pasta = _pasta_nova(Path(env.work) / "receitas_icones")
    try:
        try:
            jogo = abrir_jogo()
            motores = _Motores(fazer_upscaler)
        except (OSError, dq.Dq8TextureError) as erro:
            for item in pendentes:
                env.fail(item, f"game data or upscaler: {erro}")
            return
        for numero, inicio in enumerate(range(0, len(pendentes), BLOCO_CELULAS)):
            _checar(env)
            _bloco(pendentes[inicio:inicio + BLOCO_CELULAS], env, motores, jogo,
                   pasta / f"bloco_{numero:03d}")
    finally:
        shutil.rmtree(pasta, ignore_errors=True)


def run(items: list[dict], env: Env) -> None:
    """Makes the items of this module into env.out (the contract of receitas_comum.Env)."""
    _produzir(items, env, env.upscaler, lambda: rb.Jogo(env.game))
