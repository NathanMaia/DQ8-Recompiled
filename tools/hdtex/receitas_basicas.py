"""Basic recipes of the HD package: buttons, coins, glyphs, and the painel cells of the
old grid (the ones made before phase 5). The icons and portraits are made by receitas_icones.

run(items, env) follows the contract of receitas_comum.Env. Nothing here reads a capture
folder. Every cell and every texture sheet comes from the game (env.game, DATA.DAT), and
the places where the painel pieces are drawn come from contextos_paineis.tsv.

* botoes, moedas, glifos: each cell is the rectangle its recipe declares,
  cut from the decoded record and checked against its region key. Its alpha goes to the
  model as the captures did (alfa_entrada), upscaled with realesrgan-x4plus-anime. glifos
  also take their alpha from the model.
* paineis (the cells of CHAVES_PAINEIS): each cell is upscaled in the context of the pieces
  the game draws around it, with realesrgan-x4plus (hdtex_frames). The table holds each
  draw (folha, rectangle, screen position) and the sheet of each folha comes from the game.
  A row that reads beyond its sheet fails the painel items, it is never passed over.

The outputs are written through env.save, so a finished file is never overwritten.
"""

from __future__ import annotations

import csv
import hashlib
import shutil
import sys
from collections.abc import Callable
from pathlib import Path

from PIL import Image

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import dq8_textures as dq  # noqa: E402
import hdtex_frames as hf  # noqa: E402
import hdtex_upscale as hu  # noqa: E402
from receitas_comum import Env  # noqa: E402

CONTEXTOS = HERE / "contextos_paineis.tsv"
CAMPOS_CONTEXTO = ("captura", "folha", "modo", "psm", "tex_w", "tex_h",
                   "x0", "y0", "x1", "y1", "sx", "sy", "escala1")
GRUPOS_CELULA = frozenset({"botoes", "moedas", "glifos"})
GRUPO_PAINEIS = "paineis"
MODELO_CELULA = "realesrgan-x4plus-anime"
MODELO_PAINEIS = "realesrgan-x4plus"
# Groups whose alpha the model upscales too (hdtex_upscale --model-alpha).
ALFA_PELO_MODELO = frozenset({"glifos"})
# Cells are read, upscaled and emitted in blocks of this many, so that a stop is seen between blocks.
BLOCO_CELULAS = 64
# Work of an item in ms (the estimate gerar_pacote uses for progress): a painel is upscaled in its
# context, a cell alone. Measured per item in a full generation from scratch (465 ms and 43 ms on
# average, the cells of all groups together).
PESO_PAINEIS = 465
PESO_DEMAIS = 43

# The region file as it stood before phase 5 (pacote.json, regioes_antes_fase5). The
# painel contexts were built against it, so it is kept here and not read from regioes.txt.
GRADE_ANTIGA = (
    "version 1",
    "retratos 256 128 0 0 96 96 48 48 nearest",
    "paineis 256 512 0 0 256 128 32 32 nearest",
    "paineis 256 512 60 128 98 90 98 30 nearest",
    "paineis 256 512 158 158 98 30 98 30 nearest",
    "paineis 256 512 0 182 40 18 40 18 nearest",
    "paineis 256 512 0 200 50 18 50 18 nearest",
    "paineis 256 512 0 272 128 18 128 18 nearest",
    "paineis 256 128 0 0 128 128 32 32 nearest",
    "paineis 256 128 224 0 32 12 16 6 nearest parcial",
    "paineis 256 128 128 0 56 60 56 60 nearest",
    "paineis 256 128 96 0 48 48 48 48 nearest",
    "paineis 256 128 144 48 48 48 48 48 nearest",
    "paineis 256 128 132 96 48 16 24 8 nearest",
    "paineis 256 128 208 56 48 24 24 24 nearest parcial",
    "paineis 256 128 0 98 56 30 28 30 nearest parcial",
    "paineis 256 128 56 102 36 24 36 24 nearest parcial",
    "paineis 256 128 208 104 24 24 24 24 nearest parcial",
    "paineis 256 128 180 108 26 8 26 8 nearest parcial",
    "paineis 256 128 220 22 10 14 10 14 nearest parcial",
    "paineis 512 256 256 128 256 128 256 128 nearest",
    "paineis 256 256 0 0 256 48 64 48 linear",
    "paineis 256 256 0 48 256 208 256 208 linear",
    "icones 256 256 0 0 256 256 32 32 linear",
    "moedas 256 256 80 68 16 40 16 20 linear",
    "glifos 256 256 0 112 154 48 22 24 linear",
    "glifos 256 256 0 160 242 96 22 24 linear",
    "paineis 256 256 0 128 128 128 32 32 nearest parcial",
    "botoes 256 256 0 20 88 22 22 22 linear",
    "mapas 512 512 0 0 512 448 512 448 linear parcial",
    "mapaicones 128 128 0 0 40 32 40 32 nearest parcial",
    "mapaicones 128 128 0 32 96 96 32 32 nearest parcial",
    "marcador 64 64 0 0 64 64 32 32 linear parcial",
)

# The 88 painel cells of the old grid built from the contexts in contextos_paineis.tsv.
# The other 40 painel cells of the grid were made in phase 5 and are not made here.
CHAVES_PAINEIS = frozenset({
    "006b55e6cc23cf37", "02a0734a14138742", "045326e317aa28a7", "071e345ecc7430eb",
    "091b46fe093faeeb", "0996828b69e8f01a", "0c4b904b3ab4ab83", "0f5ff0f4044ac571",
    "16c6f8e35929ca6c", "18f24685cdf34418", "19713c9b8c3ddd1a", "20cbf7141d3b93c3",
    "244b67017ef30d05", "255b273d62c4fc25", "256bed40f2aa060d", "29b6153d179980ee",
    "2ac76c369fbbaf77", "2afb913990ae7bc3", "2b3a5fbb3b78e58b", "322eb5b709aadd22",
    "33c2eb895a138d92", "347bd0b6e740f88a", "34984e845e62c8bb", "3fe51bddff8780e4",
    "42d3bf6e074f4408", "45c94fc92acde419", "475316a5cc0eecee", "475d3d200bee00f4",
    "4898ee459c9f2e95", "4a701cbc41877f91", "4c8236cc9a348eba", "4dca2c46368b1608",
    "53418d4b5c64a2c0", "5baa6298b559ee2f", "5cbfe061b2c251dc", "61e3f36e1ca3ed5d",
    "6373fbaafc534674", "67282a9a9fbbde66", "6ca1862f281f8e66", "71c23de6b3da45a0",
    "7276460eb85acb99", "7873fb9f2a09d659", "7aae4a4893ebe871", "7b89e4386351421b",
    "8712fe57d8f2a3ee", "87d6e3f20d36f6d5", "89cb95e423740faf", "8da42d23c7e2fe7a",
    "8e786b26ae01fd3d", "930ec32824c8c63d", "981560539aab3788", "9bdfca1b8e83589c",
    "9c327e77bf06a3c1", "9dcfea3d0d62d30d", "a01e2b455ff1f9d3", "a0c7fead98fe78d9",
    "a428340a5ea2f112", "a6ff0fe4bc1cad38", "aac79f13d513f8ed", "adacfeccc0008010",
    "b04840288be1dc16", "b24bd2bc7792dbee", "b351feec1e2e0a10", "b67122c288723c38",
    "b7979fd4def8ec7c", "b86d800b9af0fcc6", "c1502994a47892a0", "c1a9512a20da0348",
    "c8791fcaf85a7f99", "cf7156384698d1df", "d44b9ae930d02837", "dcb43c0180abe694",
    "dd044feae853f72c", "dd24076cce0efde3", "de37e3bfd61651b3", "de47d86a533aafa2",
    "e11dbdb6813237b8", "e80711f9d54f17dc", "e8b7d2908ed8c754", "e9fb777beea5414a",
    "ed9ef2fab4250f8e", "edc34701314cc29a", "f5cac14bbbb379a4", "f7b48c9d4c0a2290",
    "f8fac1cd881a9211", "fa93a43eb1771def", "fbd2eb293277fb3b", "fd1bf18acebc7e39",
})

# make_upscaler(model, profile) -> hu.Upscaler; env.upscaler has this shape.
UpscalerFactory = Callable[[str, hu.Profile], hu.Upscaler]


class ContextoErro(ValueError):
    """A recipe that the game data or the tables cannot back."""


def pertence(item: dict) -> bool:
    """True when this module makes the item: the cell groups and the painel cells of the old grid."""
    if item.get("receita", {}).get("tipo") != "celula":
        return False
    if item["grupo"] in GRUPOS_CELULA:
        return True
    return item["grupo"] == GRUPO_PAINEIS and item["chave"] in CHAVES_PAINEIS


def peso(item: dict) -> int:
    """Work of an item of this module in ms (see PESO_PAINEIS)."""
    return PESO_PAINEIS if item["grupo"] == GRUPO_PAINEIS else PESO_DEMAIS


def alfa_entrada(alfa_gs: int) -> int:
    """Alpha of a cell as the model's input: GS alpha (0..0x80) scaled to 0..255.

    This is the scale the approved icon, glyph, button and coin cells were upscaled with
    (as_capture in pacote_completo.py, the tool that cut them).
    """
    return min(255, alfa_gs * 255 // 128)


def _alfa_do_modelo(gs: bytes) -> bytes:
    out = bytearray(gs)
    out[3::4] = bytes(alfa_entrada(a) for a in gs[3::4])
    return bytes(out)


class Jogo:
    """Texture records of the game, decoded on demand from DATA.HD6 and DATA.DAT."""

    def __init__(self, pasta: Path) -> None:
        self._arquivo = dq.Archive(pasta / "DATA.HD6", pasta / "DATA.DAT")
        self._conteudo: dict[str, bytes] = {}
        self._refs: dict[str, list] = {}
        self._registros: dict[tuple, tuple[int, int, bytes]] = {}

    def registro(self, arquivo: str, entrada: str, deslocamento: int, modo: str,
                 alfa: str | None = None) -> tuple[int, int, bytes]:
        """(width, height, GS RGBA bytes) of one texture record, as the recipes name it.

        The entry ENTRADA_TIM2 is a raw TIM2 record at deslocamento, in a container with no IM3
        directory. Any other entry is found in the IM3 directory of the container. alfa is the
        "alfa" of the source (dq8_textures.apply_alfa); None keeps the alpha of the record.
        """
        # The alfa is part of the cache key, so a record read with and without it is kept apart.
        chave = (arquivo, entrada, deslocamento, modo, alfa)
        if chave not in self._registros:
            if arquivo not in self._conteudo:
                self._conteudo[arquivo] = self._arquivo.read_container(arquivo)
                self._refs[arquivo] = dq.refs_in_container(arquivo, 0, self._conteudo[arquivo])
            if entrada == dq.ENTRADA_TIM2:
                dados = dq.tim2_record_at(self._conteudo[arquivo], deslocamento)
            else:
                achados = [r for r in self._refs[arquivo] if r.name == entrada and r.offset == deslocamento]
                if len(achados) != 1:
                    raise ContextoErro(f"{arquivo}/{entrada} at {deslocamento}: {len(achados)} records found")
                ref = achados[0]
                dados = self._conteudo[arquivo][ref.offset:ref.offset + ref.size]
            w, h, gs = dq.decode_record(dados, modo)
            self._registros[chave] = (w, h, dq.apply_alfa(gs, alfa))
        return self._registros[chave]


def _celula(item: dict, jogo: Jogo) -> Image.Image:
    """The cell of a cell recipe, as the model input (RGBA, alpha by alfa_entrada)."""
    fonte = item["fonte"]
    x, y, cw, ch = item["retangulo"]
    w, h, gs = jogo.registro(fonte["arquivo"], fonte["entrada"], fonte["deslocamento"],
                             item["receita"]["modo"], fonte.get("alfa"))
    if [w, h] != list(item["textura"]):
        raise ContextoErro(f"{item['chave']}: record is {w}x{h}, recipe says {item['textura']}")
    if x + cw > w or y + ch > h or list(item["tamanho"]) != [cw, ch]:
        raise ContextoErro(f"{item['chave']}: cell lies outside its record")
    recorte = b"".join(gs[((y + r) * w + x) * 4:((y + r) * w + x + cw) * 4] for r in range(ch))
    if dq.region_key(recorte, cw, ch) != item["chave"]:
        raise ContextoErro(f"{item['chave']}: region key of the cell does not match the package")
    return Image.frombytes("RGBA", (cw, ch), _alfa_do_modelo(recorte))


def _salvar(item: dict, caminho: Path, env: Env) -> None:
    with Image.open(caminho) as imagem:
        imagem.load()
        env.save(item, imagem.copy())
    env.emit(item)


def _chave_do_nome(caminho: str) -> str:
    """<chave>_<w>x<h>.png -> <chave>."""
    return Path(caminho).name.rsplit("_", 1)[0]


def _checar(env: Env) -> None:
    """Raises hu.Cancelled when the run has been asked to stop."""
    if env.cancel.is_set():
        raise hu.Cancelled()


def _produzir_celulas(itens: list[dict], env: Env, fazer_upscaler: UpscalerFactory,
                      jogo: Jogo, pasta: Path) -> None:
    """The cells in blocks of BLOCO_CELULAS. Each block is read, upscaled as one batch and emitted once
    that batch is done, so nothing is emitted during an upscale, and a stop is seen between blocks."""
    saida = pasta / "saida"
    for numero, inicio in enumerate(range(0, len(itens), BLOCO_CELULAS)):
        _checar(env)
        entrada = pasta / f"entrada_{numero:03d}"
        feitos = []
        for item in itens[inicio:inicio + BLOCO_CELULAS]:
            _checar(env)
            try:
                imagem = _celula(item, jogo)
            except (OSError, ValueError, dq.Dq8TextureError) as erro:
                env.fail(item, str(erro))
                continue
            cw, ch = item["tamanho"]
            (entrada / item["grupo"]).mkdir(parents=True, exist_ok=True)
            imagem.save(entrada / item["grupo"] / f"{item['chave']}_{cw}x{ch}.png", format="PNG")
            feitos.append(item)
        if feitos:
            _upscale_bloco(feitos, entrada, saida, pasta / "lotes", env, fazer_upscaler)


def _upscale_bloco(feitos: list[dict], entrada: Path, saida: Path, lotes: Path, env: Env,
                   fazer_upscaler: UpscalerFactory) -> None:
    """One block of cells: its upscaler run, then each cell it finished is emitted."""
    avisos: list[str] = []
    try:
        resumo = hu.run(str(entrada), str(saida), fazer_upscaler(MODELO_CELULA, hu.MAIN_PROFILE),
                        warn=avisos.append, model_alpha=ALFA_PELO_MODELO,
                        fallback=fazer_upscaler(MODELO_CELULA, hu.RESERVE_PROFILE),
                        work=str(lotes), cancel=env.cancel, progress=env.progress(feitos))
    except hu.Cancelled:
        # Keep what is finished; the rest is made again on the next run.
        for item in feitos:
            destino = saida / item["grupo"] / f"{item['chave']}.png"
            if destino.is_file():
                _salvar(item, destino, env)
        raise
    mensagens = {_chave_do_nome(caminho): mensagem for caminho, mensagem in resumo["errors"]}
    for item in feitos:
        destino = saida / item["grupo"] / f"{item['chave']}.png"
        if destino.is_file():
            _salvar(item, destino, env)
        else:
            env.fail(item, mensagens.get(item["chave"], "upscaler produced no output"))


def _folha(texto: str) -> tuple[str, str, int]:
    """'arquivo|entrada|deslocamento' of a folha of CONTEXTOS_PAINEIS."""
    partes = texto.split("|")
    if len(partes) != 3:
        raise ContextoErro(f"folha {texto!r} is not arquivo|entrada|deslocamento")
    return partes[0], partes[1], int(partes[2])


def _textura(tex_id: str, arquivo: str, entrada: str, deslocamento: int, modo: str,
             psm: str, tw: int, th: int, jogo: Jogo, pasta_tex: Path) -> tuple[hf.TextureInfo, int, int]:
    """Writes the texture of one folha in the size the draws used: the record at the top-left,
    the rows past it transparent (no draw reads them, see the check in _capturas)."""
    w, h, gs = jogo.registro(arquivo, entrada, deslocamento, modo)
    if w != tw or h > th:
        raise ContextoErro(f"{tex_id}: record {w}x{h} does not fit the texture {tw}x{th}")
    canvas = Image.new("RGBA", (tw, th), (0, 0, 0, 0))
    canvas.paste(Image.frombytes("RGBA", (w, h), dq.gs_to_png_alpha(gs)), (0, 0))
    caminho = pasta_tex / (hashlib.sha1(tex_id.encode("utf-8")).hexdigest() + ".png")
    canvas.save(caminho, format="PNG")
    return hf.TextureInfo(psm, str(caminho)), w, h


def _capturas(contextos: Path, jogo: Jogo, pasta_tex: Path) -> list[hf.Capture]:
    """One hdtex_frames.Capture per captura of the table, with the draws in table order."""
    linhas_por_captura: dict[str, list[dict]] = {}
    with open(contextos, encoding="utf-8", newline="") as f:
        leitor = csv.DictReader(f, delimiter="\t")
        if leitor.fieldnames != list(CAMPOS_CONTEXTO):
            raise ContextoErro(f"{contextos.name}: unexpected header {leitor.fieldnames}")
        for linha in leitor:
            linhas_por_captura.setdefault(linha["captura"], []).append(linha)
    pasta_tex.mkdir(parents=True, exist_ok=True)
    capturas = []
    for nome, linhas in linhas_por_captura.items():
        sprites: list[hf.Sprite] = []
        textures: dict[str, hf.TextureInfo] = {}
        registros: dict[str, tuple[int, int]] = {}
        for linha in linhas:
            arquivo, entrada, deslocamento = _folha(linha["folha"])
            tw, th = int(linha["tex_w"]), int(linha["tex_h"])
            tex_id = f"{linha['folha']}|{linha['psm']}|{tw}x{th}"
            if tex_id not in textures:
                textures[tex_id], rw, rh = _textura(tex_id, arquivo, entrada, deslocamento, linha["modo"],
                                                    linha["psm"], tw, th, jogo, pasta_tex)
                registros[tex_id] = (rw, rh)
            x0, y0, x1, y1 = (int(linha[k]) for k in ("x0", "y0", "x1", "y1"))
            rw, rh = registros[tex_id]
            if x1 > rw or y1 > rh:
                raise ContextoErro(f"{nome}: draw ({x0},{y0})-({x1},{y1}) reads past its record {rw}x{rh}")
            sprites.append(hf.Sprite(tex_id, (x0, y0, x1, y1), float(linha["sx"]), float(linha["sy"]),
                                     linha["escala1"] == "1"))
        capturas.append(hf.Capture(nome, sprites, textures))
    return capturas


def _regioes_antigas(caminho: Path, avisos: list[str]) -> list[hu.Region]:
    caminho.parent.mkdir(parents=True, exist_ok=True)
    with open(caminho, "w", encoding="utf-8", newline="\r\n") as f:
        f.write("\r\n".join(GRADE_ANTIGA) + "\r\n")
    return [r for lista in hu.parse_regions(str(caminho), avisos.append).values() for r in lista]


def _progresso_paineis(itens: list[dict], env: Env) -> hu.Progress:
    """Progress of a painel batch: the contexts are prepared up to 22 %, the upscale runs up to 95 %."""
    preparo = env.progress(itens, 0.08, 0.22, stage="prepare")
    subida = env.progress(itens, 0.22, 0.95)

    def relatar(etapa: str, feitos: int, total: int) -> None:
        preparo(etapa, feitos, total)
        subida(etapa, feitos, total)

    return relatar


def _produzir_paineis(itens: list[dict], env: Env, fazer_upscaler: UpscalerFactory,
                      jogo: Jogo, contextos: Path, pasta: Path) -> None:
    avisos: list[str] = []
    try:
        _checar(env)
        capturas = _capturas(contextos, jogo, pasta / "tex")
        _checar(env)
        regioes = _regioes_antigas(pasta / "regioes_antigas.txt", avisos)
    except (OSError, ValueError, dq.Dq8TextureError) as erro:
        for item in itens:
            env.fail(item, f"painel contexts: {erro}")
        return
    _checar(env)
    queridas = {item["chave"] for item in itens}
    quadros = [q for q in hf.collect_frames(capturas, regioes, frozenset({GRUPO_PAINEIS}), avisos.append,
                                            cancel=env.cancel)
               if q.key in queridas]
    entrada = pasta / "quadros"
    ups = pasta / "ups"
    entrada.mkdir(parents=True, exist_ok=True)
    ups.mkdir(parents=True, exist_ok=True)
    _checar(env)
    hf.write_frames(quadros, str(entrada), None)
    env.advance(itens, 0.08)
    resumo = hu.run(str(entrada), str(ups), fazer_upscaler(MODELO_PAINEIS, hu.MAIN_PROFILE),
                    warn=avisos.append, fallback=fazer_upscaler(MODELO_PAINEIS, hu.RESERVE_PROFILE),
                    work=str(pasta / "lotes"), cancel=env.cancel,
                    progress=_progresso_paineis(itens, env))
    cortes = pasta / "cortes"
    hf.cut_cells(quadros, str(ups), str(cortes), avisos.append, cancel=env.cancel)
    chave_do_quadro = {f"{q.stem}_{q.image.width}x{q.image.height}.png": q.key for q in quadros}
    mensagens = {chave_do_quadro.get(Path(caminho).name, ""): mensagem for caminho, mensagem in resumo["errors"]}
    for item in itens:
        destino = cortes / GRUPO_PAINEIS / f"{item['chave']}.png"
        if destino.is_file():
            _salvar(item, destino, env)
        else:
            env.fail(item, mensagens.get(item["chave"]) or "no painel context gave this cell")


def _produzir(itens: list[dict], env: Env, fazer_upscaler: UpscalerFactory,
              abrir_jogo: Callable[[], Jogo], contextos: Path = CONTEXTOS) -> None:
    celulas: list[dict] = []
    paineis: list[dict] = []
    for item in itens:
        if env.cancel.is_set():
            raise hu.Cancelled()
        if not pertence(item):
            env.fail(item, "outside receitas_basicas: make it with its own module")
        elif env.done(item):
            env.emit(item)
        elif item["grupo"] == GRUPO_PAINEIS:
            paineis.append(item)
        else:
            celulas.append(item)
    if not celulas and not paineis:
        return
    pasta = env.work / "receitas_basicas"
    shutil.rmtree(pasta, ignore_errors=True)
    try:
        try:
            jogo = abrir_jogo()
        except (OSError, dq.Dq8TextureError) as erro:
            for item in celulas + paineis:
                env.fail(item, f"game data: {erro}")
            return
        if celulas:
            _produzir_celulas(celulas, env, fazer_upscaler, jogo, pasta / "celulas")
        if paineis:
            _produzir_paineis(paineis, env, fazer_upscaler, jogo, contextos, pasta / "paineis")
    finally:
        shutil.rmtree(pasta, ignore_errors=True)


def run(items: list[dict], env: Env) -> None:
    """Makes the items of this module into env.out (the contract of receitas_comum.Env)."""
    _produzir(items, env, env.upscaler, lambda: Jogo(env.game))
