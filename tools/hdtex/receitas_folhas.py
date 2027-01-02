"""Whole folhas of the interface, the shop wallpaper, the mapaicones folhas and the window cells
of the folhas (phase 5).

Items served (serve), 68 of the approved package:
* paineis: the 18 folhas of folhas.json (whole sheet, recorte) and the wallpapers (nmlcmd2 and the
  periodic pieces, "periodico" in folhas.json);
* mapaicones: the 9 folhas of folhas.json;
* paineis celula: the 40 cells of the grids of the paineis folhas (celulas of folhas.json). Each
  one is the azulejo of its key from receitas_janelas.azulejos, the cell that composes the folha.

Recipe (gerar_folhas.py, compor.py, gerar_fundo.py and isola.py of phase 5):
* mapaicones: the whole folha upscaled with the model of its record ("modelo", default
  realesrgan-x4plus-anime), no composition.
* paineis: the folha upscaled with realesrgan-x4plus, then composed: the old approved cells sit
  at their region places, the window cells of receitas_janelas go on the grids, and the coin,
  balloon and dotted frame get their fixes. Then isola fixes the edges cut by the pieces listed
  in folhas.json (pecas), except menu_bg_s and renkin, which keep the composed result. A folha
  whose rotulo is not in pecas is not isolated.
* wallpapers (the shop wallpaper nmlcmd2 and the periodic pieces, "periodico"): the piece of the
  folha tiled 3 x 3 and cut back with a periodic margin (hdtex_frames).

Dependencies:
* env.game: DATA.HD6 and DATA.DAT.
* receitas_janelas.azulejos(env): the window cells of the grids, kept under env.work/janelas.
  They are also the 40 celulas, so a celula needs no old cell and no GPU work of its own.
* env.out: the old cells that the composition pastes, of any group the regions of
  regioes_antes_fase5 name for these folha states (paineis, icones, glifos, botoes, moedas,
  retratos). They are the output of receitas_basicas.py, of receitas_icones.py (icones and
  retratos, which run before this module) and of the older recipes. An item fails with the missing
  file named when one is absent. Which keys are old: every item of pacote.json that is not a
  recorte nor a celula, and whose linha_regioes is a line of regioes_antes_fase5 (ANTIGAS).
* The composition uses the regions of regioes_antes_fase5 (frozen state from before phase 5),
  as compor.py and isola.py did.
"""

from __future__ import annotations

import json
import math
import shutil
from pathlib import Path

from PIL import Image, ImageChops

import hdtex_frames as hf
import hdtex_upscale as hu
import receitas_janelas as janelas
from receitas_comum import Env

HERE = Path(__file__).resolve().parent
FATOR = hu.FACTOR
M = 8  # context texels around a piece in isola
BICUBIC = Image.Resampling.BICUBIC
NEAREST = Image.Resampling.NEAREST
MODELO_PAINEIS = "realesrgan-x4plus"
MODELO_MAPAS = "realesrgan-x4plus-anime"
SEM_ISOLA = ("menu_bg_s", "renkin")
PERFIL = janelas.PERFIL
RESERVA = janelas.RESERVA

# Pieces of isola.py: rotulo -> [[u0, v0, u1, v1, [[scale x, scale y, origin], ...], times], ...]
_FOLHAS_JSON = json.loads((HERE / "folhas.json").read_text(encoding="utf-8"))
_PACOTE = json.loads((HERE / "pacote.json").read_text(encoding="utf-8"))
PECAS = _FOLHAS_JSON["pecas"]
FUNDO = _FOLHAS_JSON["fundo"]
# (grupo, chave) -> folha record, the folhas of folhas.json and the wallpaper
REC = {(f["grupo"], f["chave"]): f for f in _FOLHAS_JSON["folhas"]}
REC[(FUNDO["grupo"], FUNDO["chave"])] = FUNDO
# (grupo, chave) -> celula record of folhas.json: the 40 window cells of the grids of the folhas.
CELULAS = {(c["grupo"], c["chave"]): c for c in _FOLHAS_JSON["celulas"]}
# Keys of the approved items that are not recortes nor celulas, and whose linha_regioes is a line of
# regioes_antes_fase5: the package as it was before phase 5. The celulas are made here, so the
# composition does not read them from env.out. The items added after phase 5 (linha_regioes past
# that list, the portraits of menu/mticon.pac) are left out, so they do not enter the sheets.
ANTIGAS = frozenset((i["grupo"], i["chave"]) for i in _PACOTE["imagens"]
                    if i["receita"]["tipo"] != "recorte" and (i["grupo"], i["chave"]) not in CELULAS
                    and i["receita"]["linha_regioes"] <= len(_PACOTE["regioes_antes_fase5"]))

GRADES: dict[str, tuple] = {}
for _tid, _arq, _nome, _tw, _th, _grades in janelas.FOLHAS:
    GRADES.setdefault(_tid, _grades)

# Fixes of isola.py for the pieces that the game stretches and the smooth gradients.
SUAVES = {
    "nmlcmd1": [(176, 92, 236, 108), (180, 108, 208, 118), (180, 118, 208, 128)],
    "syscmd2": [(56, 102, 94, 128), (94, 102, 132, 128), (180, 108, 208, 118), (180, 118, 208, 128)],
}
EXTRAS = {
    "nmlcmd1": [(160, 114, 180, 128)],
    "syscmd": [(154, 0, 206, 26)],
    "syscmd2": [(192, 0, 214, 22), (196, 26, 220, 50)],
}


class Faltam(Exception):
    """An old cell that the composition needs is missing or not finished in env.out."""


def serve(item: dict) -> bool:
    """True for the 68 items this recipe makes: the folhas, the wallpapers, the mapaicones, the celulas."""
    return (item["grupo"], item["chave"]) in REC or (item["grupo"], item["chave"]) in CELULAS


def peso(item: dict) -> int:
    """Work of an item of this module in ms: a cell is copied from its window, a folha is upscaled whole."""
    if (item["grupo"], item["chave"]) in CELULAS:
        return 60
    if not serve(item):
        return 100
    if _rec(item).get("periodico"):
        return 2890
    return 1190 if item["grupo"] == "paineis" else 420


def _rec(item: dict) -> dict:
    return REC[(item["grupo"], item["chave"])]


def regioes_antes(work: Path) -> list:
    """Regions of pacote.json before phase 5, in file order (compor.py and isola.py read them)."""
    work.mkdir(parents=True, exist_ok=True)
    caminho = work / "regioes_antes_fase5.txt"
    caminho.write_text("\n".join(_PACOTE["regioes_antes_fase5"]) + "\n", encoding="utf-8",
                       newline="\n")
    return [r for lista in hu.parse_regions(str(caminho)).values() for r in lista]


def _interior(im: Image.Image, w: int, h: int) -> Image.Image:
    """The cell without its one-texel border, from a w x h cell's output."""
    im = im.convert("RGBA")
    esperado = ((w + 2) * FATOR, (h + 2) * FATOR)
    if im.size != esperado:
        raise ValueError("cell of %dx%d with size %s, expected %s" % (w, h, im.size, esperado))
    return im.crop((FATOR, FATOR, FATOR + FATOR * w, FATOR + FATOR * h))


def _ler_antiga(env: Env):
    def ler(grupo: str, chave: str, w: int, h: int) -> Image.Image:
        item = {"grupo": grupo, "chave": chave}
        caminho = env.path(item)
        if not env.done(item):
            raise Faltam("missing %s (old cell, output of receitas_basicas.py or receitas_icones.py)" % caminho)
        with Image.open(caminho) as im:
            return _interior(im, w, h)
    return ler


def _azulejo_de(imagens: dict, motivo: dict):
    def pega(chave: str) -> Image.Image:
        if chave in imagens:
            return imagens[chave]
        raise ValueError(motivo.get(chave, "window cell %s was not made" % chave))
    return pega


def dentro(a: tuple, b: tuple) -> bool:
    return a[0] >= b[0] and a[1] >= b[1] and a[2] <= b[2] and a[3] <= b[3]


def agrupa(r: list) -> list:
    """Joins the readings of one piece that differ by one texel (a mirrored sprite reads it shifted)."""
    r = sorted(set(r))
    pai = list(range(len(r)))

    def raiz(i: int) -> int:
        while pai[i] != i:
            i = pai[i]
        return i
    for i in range(len(r)):
        for j in range(i):
            if all(abs(r[i][k] - r[j][k]) <= 1 for k in range(4)):
                pai[raiz(i)] = raiz(j)
    gr: dict[int, list] = {}
    for i in range(len(r)):
        gr.setdefault(raiz(i), []).append(r[i])
    out = []
    for lista in gr.values():
        b = []
        for e in (0, 1):
            hi = max(q[e + 2] for q in lista)
            b.append((min(q[e] for q in lista if q[e + 2] == hi), hi))
        out.append((b[0][0], b[1][0], b[0][1], b[1][1]))
    return out


def amplia(orig: Image.Image, r: tuple):
    """4x bicubic of the region r with its colour and alpha, the border repeated (isola.amplia)."""
    c = orig.crop(r)
    rgb = hu.pad_edge(hu.fill_transparent_colour(c), M)
    al = hu.pad_edge(c.getchannel("A"), M)
    b = (FATOR * M, FATOR * M, FATOR * (M + c.width), FATOR * (M + c.height))
    return rgb.resize((rgb.width * FATOR, rgb.height * FATOR), BICUBIC).crop(b), \
        hu.upscale_alpha(al).crop(b)


def soma(a: Image.Image, b: Image.Image, c: Image.Image) -> Image.Image:
    """a + b - c, saturated (isola.soma)."""
    d = ImageChops.subtract(b, c)
    e = ImageChops.subtract(c, b)
    return ImageChops.subtract(ImageChops.add(a, d), e)


def compor(base: Image.Image, orig: Image.Image, rec: dict, regioes: list, antiga, azulejo) -> Image.Image:
    """The model's folha with the old cells and the window cells put in place (compor.py).

    antiga(grupo, chave, w, h) gives an old cell; azulejo(chave) gives a window cell.
    Only paineis is composed; the mapaicones folhas stay as the model made them.
    """
    x0, y0, x1, y1 = rec["reg"]
    w, h = x1 - x0, y1 - y0
    rot = rec["rotulo"]
    base = base.copy()
    bic = orig.resize((w * FATOR, h * FATOR), BICUBIC)

    def cola(im: Image.Image, x: int, y: int) -> None:
        base.paste(im, (FATOR + FATOR * x, FATOR + FATOR * y))

    if rec["grupo"] != "paineis":
        return base
    for r in regioes:
        if (r.tex_w, r.tex_h) != tuple(rec["estado"]):
            continue
        for cy in range(r.y, r.y + r.h, r.cell_h):
            for cx in range(r.x, r.x + r.w, r.cell_w):
                if cx < x0 or cy < y0 or cx + r.cell_w > x1 or cy + r.cell_h > y1:
                    continue
                c = orig.crop((cx - x0, cy - y0, cx - x0 + r.cell_w, cy - y0 + r.cell_h))
                if (r.group, hf.cell_key(c)) in ANTIGAS:
                    cola(antiga(r.group, hf.cell_key(c), r.cell_w, r.cell_h), cx - x0, cy - y0)
    for gx, gy, c in GRADES.get(rot, ()):
        for k in range(16):
            cx, cy = gx + k % 4 * c, gy + k // 4 * c
            cel = orig.crop((cx, cy, cx + c, cy + c))
            im = _interior(azulejo(hf.cell_key(cel)), c, c)
            if rot == "nmlcmd4" and gx == 168:
                im = Image.blend(bic.crop((FATOR * cx, FATOR * cy, FATOR * (cx + c), FATOR * (cy + c))), im, 0.5)
            cola(im, cx, cy)
    if rot == "gaiji2":
        m = orig.crop((80, 68, 96, 108))
        cola(m.resize((64, 160), NEAREST), 80, 68)
    if rot == "nmlcmd1":
        cola(bic.crop((184 * FATOR, 0, 220 * FATOR, 76 * FATOR)), 184, 0)
    return base


def isola(folha: Image.Image, orig: Image.Image, rec: dict, regioes: list) -> Image.Image:
    """Fixes the edges that the atlas cut (isola.py). folha is the composed result."""
    x0, y0, x1, y1 = rec["reg"]
    w, h = x1 - x0, y1 - y0
    rot = rec["rotulo"]
    pronto = [(gx, gy, gx + FATOR * c, gy + FATOR * c) for gx, gy, c in GRADES.get(rot, ())]
    for r in regioes:
        if (r.tex_w, r.tex_h) != tuple(rec["estado"]):
            continue
        for cy in range(r.y, r.y + r.h, r.cell_h):
            for cx in range(r.x, r.x + r.w, r.cell_w):
                q = (cx - x0, cy - y0, cx - x0 + r.cell_w, cy - y0 + r.cell_h)
                if dentro(q, (0, 0, w, h)) and (r.group, hf.cell_key(orig.crop(q))) in ANTIGAS:
                    pronto.append(q)
    leit = [((max(0, int(u0) - x0), max(0, int(v0) - y0),
              min(w, math.ceil(u1) - x0), min(h, math.ceil(v1) - y0)), e)
            for u0, v0, u1, v1, e, _vezes in PECAS[rot]]
    leit = [(q, e) for q, e in leit if q[2] > q[0] and q[3] > q[1]]
    est = agrupa([q for q, e in leit
                  if any(max(k[0], k[1]) > 1.5 or min(k[0], k[1]) == 0 for k in e)
                  and min(q[2] - q[0], q[3] - q[1]) <= 4])
    nor = agrupa([q for q, _e in leit] + EXTRAS.get(rot, []))
    nor = [q for q in nor if not any(dentro(q, p) for p in pronto) and q not in est]
    nor = [q for q in nor if not any(p != q and dentro(q, p) for p in nor)
           and not any(dentro(q, s) for s in SUAVES.get(rot, []))]
    folha = folha.copy()
    rgbf = hu.pad_edge(hu.fill_transparent_colour(orig), M)
    al = hu.pad_edge(orig.getchannel("A"), M)
    grande = (rgbf.resize((rgbf.width * FATOR, rgbf.height * FATOR), BICUBIC), hu.upscale_alpha(al))
    for q in nor:
        ci, ai = amplia(orig, q)
        b = tuple(FATOR * (k + M) for k in q)
        cw, aw = grande[0].crop(b), grande[1].crop(b)
        d = tuple(FATOR * (k + 1) for k in q)
        a = folha.crop(d)
        rgb = Image.merge("RGB", a.split()[:3])
        n = Image.merge("RGBA", (*soma(rgb, ci, cw).split(), soma(a.getchannel("A"), ai, aw)))
        folha.paste(n, d[:2])
    for q in SUAVES.get(rot, []) + est:
        ci, ai = amplia(orig, q)
        folha.paste(Image.merge("RGBA", (*ci.split(), ai)), (FATOR * (q[0] + 1), FATOR * (q[1] + 1)))
    return hu.pad_edge(folha.crop((FATOR, FATOR, FATOR + FATOR * w, FATOR + FATOR * h)), FATOR)


def _capturar(pasta: Path, orig: Image.Image, rec: dict) -> None:
    """Writes the folha as a capture of hdtex_upscale: <grupo>/<chave>_<w>x<h>.png."""
    (pasta / rec["grupo"]).mkdir(parents=True, exist_ok=True)
    orig.save(pasta / rec["grupo"] / ("%s_%dx%d.png" % (rec["chave"], orig.width, orig.height)))


def _folha(env: Env, rec: dict) -> Image.Image:
    """The folha region of rec, read from the game; its key must be the one in the record."""
    canvas = janelas.carregar_folha(Path(env.game), rec["arq"], rec["folha"],
                                    rec["estado"][0], rec["estado"][1])
    x0, y0, x1, y1 = rec["reg"]
    orig = canvas.crop((x0, y0, x1, y1))
    chave = hf.cell_key(orig)
    if chave != rec["chave"]:
        raise ValueError("folha %s gives key %s, expected %s" % (rec["folha"], chave, rec["chave"]))
    return orig


def _ampliar(env: Env, entrada: Path, saida: Path, modelo: str, lote: Path,
             progress: hu.Progress | None = None) -> dict[str, str]:
    """One upscaler batch of the captures in entrada. Returns the reasons of failed captures by key."""
    summary = hu.run(str(entrada), str(saida), env.upscaler(modelo, PERFIL),
                     fallback=env.upscaler(modelo, RESERVA), work=str(lote), cancel=env.cancel,
                     progress=progress)
    return {janelas.nome_captura(caminho): msg for caminho, msg in summary["errors"]}


def _modelo(item: dict) -> str:
    """The upscaler model of a mapaicones folha: the "modelo" of its record, else MODELO_MAPAS."""
    return _rec(item).get("modelo", MODELO_MAPAS)


def _mapaicones(itens: list[dict], env: Env, work: Path) -> None:
    """The whole folhas of mapaicones: one upscaler batch for each model (see _modelo)."""
    por_modelo: dict[str, list[dict]] = {}
    for item in itens:
        por_modelo.setdefault(_modelo(item), []).append(item)
    for modelo, lote in por_modelo.items():
        _mapaicones_modelo(lote, modelo, env, work)


def _mapaicones_modelo(itens: list[dict], modelo: str, env: Env, work: Path) -> None:
    # The default model keeps the folders of the earlier runs, so their cache is used again.
    pasta = work if modelo == MODELO_MAPAS else work / modelo
    entrada = pasta / "entrada_mapaicones"
    saida = pasta / "ups_mapaicones"
    orig_de: dict[str, Image.Image] = {}
    for item in itens:
        try:
            orig_de[item["chave"]] = _folha(env, _rec(item))
            _capturar(entrada, orig_de[item["chave"]], _rec(item))
        except hu.Cancelled:
            raise
        except Exception as error:
            env.fail(item, str(error))
    if not orig_de:
        return
    falhas = _ampliar(env, entrada, saida, modelo, pasta / "lote_mapaicones", env.progress(itens))
    for item in itens:
        if item["chave"] not in orig_de:
            continue
        if env.cancel.is_set():
            raise hu.Cancelled()
        caminho = saida / "mapaicones" / (item["chave"] + ".png")
        if not caminho.is_file():
            env.fail(item, falhas.get(item["chave"], "upscaler made no output"))
            continue
        with Image.open(caminho) as im:
            env.save(item, im.convert("RGBA"))
        env.emit(item)


def _paineis(itens: list[dict], env: Env, work: Path) -> None:
    entrada = work / "entrada_paineis"
    saida = work / "ups_paineis"
    orig_de: dict[str, Image.Image] = {}
    for item in itens:
        try:
            orig_de[item["chave"]] = _folha(env, _rec(item))
            _capturar(entrada, orig_de[item["chave"]], _rec(item))
        except hu.Cancelled:
            raise
        except Exception as error:
            env.fail(item, str(error))
    if not orig_de:
        return
    falhas = _ampliar(env, entrada, saida, MODELO_PAINEIS, work / "lote_paineis",
                      env.progress(itens, 0.0, 0.45))
    try:
        imagens, motivo = janelas.azulejos(env, progress=env.progress(itens, 0.45, 0.9))
        regioes = regioes_antes(work)
    except hu.Cancelled:
        raise
    except Exception as error:
        for item in itens:
            if item["chave"] in orig_de:
                env.fail(item, "windows: %s" % error)
        return
    antiga = _ler_antiga(env)
    azulejo = _azulejo_de(imagens, motivo)
    for item in itens:
        if item["chave"] not in orig_de:
            continue
        if env.cancel.is_set():
            raise hu.Cancelled()
        rec = _rec(item)
        caminho = saida / "paineis" / (item["chave"] + ".png")
        if not caminho.is_file():
            env.fail(item, falhas.get(item["chave"], "upscaler made no output"))
            continue
        try:
            with Image.open(caminho) as im:
                base = im.convert("RGBA")
            comp = compor(base, orig_de[item["chave"]], rec, regioes, antiga, azulejo)
            final = comp
            if rec["rotulo"] in PECAS and rec["rotulo"] not in SEM_ISOLA:
                final = isola(comp, orig_de[item["chave"]], rec, regioes)
            env.save(item, final)
        except hu.Cancelled:
            raise
        except Exception as error:
            env.fail(item, str(error))
            continue
        env.emit(item)


def _fundo(item: dict, env: Env, work: Path) -> None:
    """Wallpaper (periodic record): the piece reg of its folha tiled 3 x 3 and cut with a periodic
    margin (gerar_fundo.py). The piece is the whole folha for nmlcmd2."""
    rec = _rec(item)
    pasta = work / "fundo" / item["chave"]
    cap = pasta / "cap"
    shutil.rmtree(pasta, ignore_errors=True)
    (cap / "tex").mkdir(parents=True)
    folha = janelas.carregar_folha(Path(env.game), rec["arq"], rec["folha"], rec["estado"][0], rec["estado"][1])
    x0, y0, x1, y1 = rec["reg"]
    w, h = x1 - x0, y1 - y0
    folha.crop((x0, y0, x1, y1)).save(cap / "tex" / "f.png")
    (cap / "textures.tsv").write_text("id\ttpsm\tpng\nf\tT8\tf.png\n", encoding="utf-8", newline="\n")
    linhas = ["prim\ttex_id\tu0\tv0\tu1\tv1\tsx0\tsy0\tsx1\tsy1"]
    for y in range(3):
        for x in range(3):
            linhas.append("sprite\tf\t0\t0\t%d\t%d\t%d\t%d\t%d\t%d"
                          % (w, h, w * x, h * y, w * x + w, h * y + h))
    (cap / "draws.tsv").write_text("\n".join(linhas) + "\n", encoding="utf-8", newline="\n")
    regioes = cap / "regioes.txt"
    regioes.write_text("version 1\npaineis %d %d 0 0 %d %d %d %d nearest\n" % (w, h, w, h, w, h),
                       encoding="utf-8", newline="\n")
    saida = pasta / "saida"
    resumo = hf.run([str(cap)], str(regioes), str(saida), str(pasta / "lote"),
                    env.upscaler(MODELO_PAINEIS, PERFIL), frozenset(["paineis"]),
                    fallback=env.upscaler(MODELO_PAINEIS, RESERVA), cancel=env.cancel,
                    progress=env.progress([item]))
    if resumo["upscale_errors"] or resumo["missing"] or resumo["cells"] != 1:
        razao = resumo["upscale_errors"][0][1] if resumo["upscale_errors"] else "cell not cut"
        env.fail(item, "wallpaper: %s" % razao)
        return
    caminho = saida / "paineis" / (item["chave"] + ".png")
    if not caminho.is_file():
        env.fail(item, "wallpaper: key of the cut differs from %s" % item["chave"])
        return
    with Image.open(caminho) as im:
        env.save(item, im.convert("RGBA"))
    env.emit(item)


def _celulas(itens: list[dict], env: Env) -> None:
    """The window cells of the folhas: the azulejos of receitas_janelas, the cells the folhas use."""
    try:
        imagens, motivo = janelas.azulejos(env, progress=env.progress(itens))
    except hu.Cancelled:
        raise
    except Exception as error:
        for item in itens:
            env.fail(item, "windows: %s" % error)
        return
    for item in itens:
        if env.cancel.is_set():
            raise hu.Cancelled()
        imagem = imagens.get(item["chave"])
        if imagem is None:
            env.fail(item, motivo.get(item["chave"], "window cell %s was not made" % item["chave"]))
            continue
        env.save(item, imagem)
        env.emit(item)


def run(items: list[dict], env: Env) -> None:
    """Make the items of receitas_folhas: folhas, wallpaper, mapaicones, celulas. See the docstring."""
    pendentes = []
    for item in items:
        if not serve(item):
            env.fail(item, "not served by receitas_folhas")
        elif env.done(item):
            env.emit(item)
        else:
            pendentes.append(item)
    if not pendentes:
        return
    celulas = [i for i in pendentes if (i["grupo"], i["chave"]) in CELULAS]
    if celulas:
        _celulas(celulas, env)
    pendentes = [i for i in pendentes if (i["grupo"], i["chave"]) not in CELULAS]
    if not pendentes:
        return
    work = Path(env.work) / "folhas"
    fundos = [i for i in pendentes if _rec(i).get("periodico")]
    mapas = [i for i in pendentes if i["grupo"] == "mapaicones"]
    paineis = [i for i in pendentes if i["grupo"] == "paineis" and not _rec(i).get("periodico")]
    for item in fundos:
        if env.cancel.is_set():
            raise hu.Cancelled()
        try:
            _fundo(item, env, work)
        except hu.Cancelled:
            raise
        except Exception as error:
            env.fail(item, "wallpaper: %s" % error)
    if mapas:
        _mapaicones(mapas, env, work)
    if paineis:
        _paineis(paineis, env, work)
