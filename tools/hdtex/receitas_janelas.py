"""Window cells 32x32 of the painel frames (phase 5): the azulejos of the window borders.

Items served (serve): group paineis, size 32x32, receita recorte, fonte entrada btlcmd0,
nmlcmd6 or nmlcmd5. The approved package has 64 of them (32 + 16 + 16).

Recipe (gerar_janelas.py and gerar_azulejos.py of phase 5): for every 4x4 grid of every folha,
build windows the way the game draws them (fixed corners, edges and centre drawn at random among
variants 1 and 2) with one transparent cell around them. Each window is upscaled with
realesrgan-x4plus and each cell is cut back with a one-texel border. A cell that appears in
several windows is the mean of its crops, taken in a fixed order. random.Random(8) is called in
the same order as the original recipe: the means depend on it.

azulejos(env) computes the cells of every grid, not only the 64 items: receitas_folhas.py needs
them to compose the folhas. Everything is kept under env.work/janelas, so a second call reuses
the upscales already made.

Dependencies: env.game (DATA.HD6 and DATA.DAT) and the GPU, through env.upscaler.
No game data is stored here.
"""

from __future__ import annotations

import os
import random
from pathlib import Path

from PIL import Image

import dq8_textures as dq
import hdtex_frames as hf
import hdtex_upscale as hu
from receitas_comum import Env

MODELO = "realesrgan-x4plus"
# -t and -j of the upscaler for the windows and the folhas of this group. Tile 704 (one block, as in
# the phase 5 originals) reproduces the approved 85 items byte for byte; tile 200 differs slightly
# (measured in T06: mean RGB 0.30, largest 0.85 per item).
PERFIL = hu.Profile(tile=704, jobs="1:1:1")
RESERVA = hu.RESERVE_PROFILE
GRUPO = "paineis"
TAMANHO = [32, 32]
ENTRADAS = frozenset({"btlcmd0", "nmlcmd6", "nmlcmd5"})
FATOR = hu.FACTOR
# columns and lines of each window, as in gerar_janelas.py
VARIANTES = ((8, 7), (9, 6), (7, 8))

# tid, file, folha, state width and height, grids (x, y, cell): gerar_azulejos.FOLHAS
FOLHAS = (
    ("btlcmd0_1", "menu/btl_cmd_1.pac", "btlcmd0", 256, 256, ((0, 0, 32),)),
    ("btlcmd0", "menu/btl_cmd.pac", "btlcmd0", 256, 256, ((0, 0, 32),)),
    ("nmlcmd6", "menu/renkin_1.img", "nmlcmd6", 256, 256, ((0, 0, 32),)),
    ("gaiji2", "meswin/gaiji2_1.img", "gaiji2", 256, 256, ((184, 184, 18), (0, 128, 32))),
    ("nmlcmd5", "meswin/gaiji2_1.img", "nmlcmd5", 128, 128, ((0, 0, 32),)),
    ("nmlcmd1", "menu/shp_1.pak", "nmlcmd1", 256, 128, ((0, 0, 32),)),
    ("nmlcmd4", "menu/shp_1.pak", "nmlcmd4", 256, 128, ((0, 0, 32), (168, 0, 22))),
    ("nmlcmd0_shp", "menu/shp_1.pak", "nmlcmd0", 256, 512, ((0, 0, 32), (128, 0, 32))),
    ("nmlcmd0_nml", "menu/nml_1.pac", "nmlcmd0", 256, 512, ((0, 0, 32), (128, 0, 32))),
)


def serve(item: dict) -> bool:
    """True for the items this recipe makes (the 64 window cells of the approved package)."""
    return (item["grupo"] == GRUPO
            and item["tamanho"] == TAMANHO
            and item["receita"]["tipo"] == "recorte"
            and item["fonte"]["entrada"] in ENTRADAS)


def peso(item: dict) -> int:
    """Work of a window cell in ms (the estimate gerar_pacote uses for progress)."""
    return 410


def carregar_folha(game: Path, arquivo: str, nome: str, tw: int, th: int) -> Image.Image:
    """Folha `nome` of archive member `arquivo`, on a canvas of the GS state size tw x th.

    The rest of the canvas is transparent. The alpha is on the PNG scale (0..255), as in the
    captures of phase 5.
    """
    archive = dq.Archive(Path(game) / "DATA.HD6", Path(game) / "DATA.DAT")
    data = archive.read_container(arquivo)
    for _base, entries in dq.iter_im3_blocks(data):
        for entry in entries:
            if entry.name == nome:
                w, h, raw = dq.decode_record(data[entry.offset:entry.offset + entry.size])
                canvas = Image.new("RGBA", (tw, th))
                canvas.paste(Image.frombytes("RGBA", (w, h), dq.gs_to_png_alpha(raw)), (0, 0))
                return canvas
    raise KeyError("%s/%s not found" % (arquivo, nome))


def montar(folhas: dict[str, Image.Image]):
    """Windows of every grid, in the order of the original recipe.

    Returns (telas, planta): telas is a list of (name, RGBA window). planta has one entry per
    window: (name, cell size, [(region key, x, y), ...]) with the place of each cell.
    """
    rnd = random.Random(8)
    telas: list[tuple[str, Image.Image]] = []
    planta: list[tuple[str, int, list[tuple[str, int, int]]]] = []
    for tid, _arquivo, _nome, _tw, _th, grades in FOLHAS:
        im = folhas[tid]
        for gx, gy, c in grades:
            for n, (cols, lins) in enumerate(VARIANTES):
                tela = Image.new("RGBA", ((cols + 2) * c, (lins + 2) * c))
                pos = []
                for l in range(lins):
                    for k in range(cols):
                        cu = 0 if k == 0 else 3 if k == cols - 1 else rnd.randint(1, 2)
                        cv = 0 if l == 0 else 3 if l == lins - 1 else rnd.randint(1, 2)
                        cel = im.crop((gx + cu * c, gy + cv * c, gx + cu * c + c, gy + cv * c + c))
                        x, y = (k + 1) * c, (l + 1) * c
                        tela.paste(cel, (x, y))
                        pos.append((hf.cell_key(cel), x, y))
                nm = "%s_%d_%d_%d" % (tid, gx, gy, n)
                telas.append((nm, tela))
                planta.append((nm, c, pos))
    return telas, planta


def nome_captura(caminho: str) -> str:
    """Name without the size and the extension: 'nm_WxH.png' gives 'nm'."""
    return os.path.basename(caminho)[:-len(".png")].rsplit("_", 1)[0]


def medias(planta, pasta_ups: Path, falhas: dict[str, str]):
    """Mean crop of every cell over the windows that hold it.

    Returns (imagens, motivo): imagens maps a region key to its RGBA cell with the one-texel
    border, motivo maps a key that cannot be given (a window of it failed) to the reason.
    A key is given only when every window that holds it upscaled.
    """
    media: dict[str, tuple[int, Image.Image]] = {}
    motivo: dict[str, str] = {}
    for nm, c, pos in planta:
        caminho = pasta_ups / GRUPO / (nm + ".png")
        if nm in falhas or not caminho.is_file():
            razao = falhas.get(nm, "no output")
            for chave, _x, _y in pos:
                motivo.setdefault(chave, "window %s failed: %s" % (nm, razao))
            continue
        with Image.open(caminho) as im:
            hd = im.convert("RGBA")
        for chave, x, y in pos:
            r = hd.crop((x * FATOR, y * FATOR, (x + c + 2) * FATOR, (y + c + 2) * FATOR))
            if chave in media:
                n, m = media[chave]
                media[chave] = (n + 1, Image.blend(m, r, 1.0 / (n + 1)))
            else:
                media[chave] = (1, r)
    for chave in motivo:
        media.pop(chave, None)
    return {k: v[1] for k, v in media.items()}, motivo


def azulejos(env: Env, folhas: dict[str, Image.Image] | None = None,
             progress: hu.Progress | None = None):
    """Cells of every grid: (imagens, motivo). See medias().

    folhas can be given (tests); otherwise the folhas are read from env.game. progress goes to the
    upscaler run of the windows.
    """
    base = Path(env.work) / "janelas"
    entrada = base / "in"
    ups = base / "ups"
    if folhas is None:
        folhas = {tid: carregar_folha(Path(env.game), arq, nome, tw, th)
                  for tid, arq, nome, tw, th, _g in FOLHAS}
    telas, planta = montar(folhas)
    (entrada / GRUPO).mkdir(parents=True, exist_ok=True)
    for nm, tela in telas:
        tela.save(entrada / GRUPO / ("%s_%dx%d.png" % (nm, tela.width, tela.height)))
    summary = hu.run(str(entrada), str(ups), env.upscaler(MODELO, PERFIL),
                     fallback=env.upscaler(MODELO, RESERVA), work=str(base / "lote"),
                     cancel=env.cancel, progress=progress)
    falhas = {nome_captura(caminho): msg for caminho, msg in summary["errors"]}
    return medias(planta, ups, falhas)


def run(items: list[dict], env: Env) -> None:
    """Make the window cells in items. See the module docstring."""
    pendentes = []
    for item in items:
        if not serve(item):
            env.fail(item, "not served by receitas_janelas")
        elif env.done(item):
            env.emit(item)
        else:
            pendentes.append(item)
    if not pendentes:
        return
    try:
        imagens, motivo = azulejos(env, progress=env.progress(pendentes))
    except hu.Cancelled:
        raise
    except Exception as error:  # no window batch: every pending item fails with the cause
        for item in pendentes:
            env.fail(item, "windows: %s" % error)
        return
    for item in pendentes:
        if env.cancel.is_set():
            raise hu.Cancelled()
        chave = item["chave"]
        if chave in motivo:
            env.fail(item, motivo[chave])
        elif chave not in imagens:
            env.fail(item, "key %s does not come out of the windows" % chave)
        else:
            env.save(item, imagens[chave])
            env.emit(item)
