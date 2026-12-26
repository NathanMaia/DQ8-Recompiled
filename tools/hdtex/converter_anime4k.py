"""Converte o shader Anime4K_Upscale_CNN_x2_VL.glsl (bloc97, MIT) em modelo ncnn.

Gera anime4k-x2-vl.param e anime4k-x2-vl.bin para o realesrgan-ncnn-vulkan
(-m com um caminho que contenha "models", -n anime4k-x2-vl, -s 2).
Usa só a biblioteca padrão do Python.

Mapeamento (conferido contra o GLSL por test_converter_anime4k.py):
- Entrada "data": RGB em [0, 1]. A 4ª coluna (alfa) da primeira camada do GLSL
  tem peso zero; o conversor confirma isso e gera a convolução com 3 canais.
- 7 convoluções 3x3 de 8 canais (tf e tf1). Cada uma vira uma Convolution de
  16 saídas com ReLU embutida (9=1): pesos W e -W, bias b e -b, na ordem
  [tf, tf1, -tf, -tf1], cada bloco com 4 canais. É o CReLU do GLSL.
- Concat das 7 saídas (112 canais), na ordem da cadeia.
- Convolution 1x1 de 112 para 12 canais (3 texturas de 4 canais).
- PixelShuffle 2 (12 para 3 canais).
- BinaryOp soma com Interp bilinear 2x da entrada. Saída "output".

Layout ncnn dos pesos: [saida][entrada][ky][kx]. O mat4 do GLSL é por coluna:
out[r] = soma_c M[4*c + r] * v[c].
"""

from __future__ import annotations

import argparse
import re
import struct
import sys
from dataclasses import dataclass
from pathlib import Path

HERE = Path(__file__).resolve().parent
PASTA_ANIME4K = HERE.parents[1] / "thirdparty" / "anime4k"
GLSL_PADRAO = PASTA_ANIME4K / "Anime4K_Upscale_CNN_x2_VL.glsl"
SAIDA_PADRAO = PASTA_ANIME4K / "models"
NOME_MODELO = "anime4k-x2-vl"
N_CONVS = 7

RE_SAVE = re.compile(r"^//!SAVE\s+(\S+)", re.M)
RE_MACRO = re.compile(r"^#define\s+(?:go|g)_(\d+)(?:\(x_off, y_off\))?\s+\((.*)\)\s*$", re.M)
RE_TERMO = re.compile(
    r"^\s*(?:vec4\s+)?result\s*(?:\+=|=)\s*mat4\(([^)]*)\)\s*\*\s*(?:go|g)_(\d+)"
    r"(?:\((-?[\d.]+),\s*(-?[\d.]+)\))?;",
    re.M,
)
RE_VIES = re.compile(r"^\s*result\s*\+=\s*vec4\(([^)]*)\);", re.M)
RE_TEX = re.compile(r"(\w+?)_tex(?:Off)?\(")
RE_CONV = re.compile(r"^conv2d_(?:(\d+)_)?tf(1?)$")
RE_ATRIB = re.compile(r"\bresult\s*[-+*/]?=(?!=)")  # result = / += / -= ... (não ==)


@dataclass(frozen=True)
class Grupo:
    """Entrada de um passe: textura, sinal aplicado e se passa por ReLU (max(sinal*x, 0))."""

    textura: str
    sinal: int
    relu: bool


@dataclass
class Passe:
    salva: str
    grupos: dict
    termos: list  # (indice do grupo, dx, dy, M de 16 floats em ordem de coluna)
    vies: list  # 4 floats


def ler_passes(texto: str) -> list:
    passes = []
    for bloco in re.split(r"(?=^//!DESC)", texto, flags=re.M):
        if not bloco.startswith("//!DESC"):
            continue
        salva = RE_SAVE.search(bloco).group(1)
        grupos = {}
        for m in RE_MACRO.finditer(bloco):
            corpo = m.group(2)
            textura = RE_TEX.search(corpo).group(1)
            grupos[int(m.group(1))] = Grupo(
                textura=textura,
                sinal=-1 if "max(-(" in corpo else 1,
                relu="max(" in corpo,
            )
        termos = []
        for m in RE_TERMO.finditer(bloco):
            M = [float(v) for v in m.group(1).split(",")]
            if len(M) != 16:
                raise ValueError(f"mat4 com {len(M)} valores em {salva}")
            dx = int(round(float(m.group(3)))) if m.group(3) is not None else 0
            dy = int(round(float(m.group(4)))) if m.group(4) is not None else 0
            termos.append((int(m.group(2)), dx, dy, M))
        vies = None  # depth-to-space não tem bias
        m = RE_VIES.search(bloco)
        if m:
            vies = [float(v) for v in m.group(1).split(",")]
            if len(vies) != 4:
                raise ValueError(f"vec4 de bias com {len(vies)} valores em {salva}")
        # Cada mat4( tem que virar um termo reconhecido, e cada atribuição a result tem que
        # ser um termo ou o bias. Sem isso, um termo com sinal trocado sumiria em silêncio.
        n_mat = bloco.count("mat4(")
        if n_mat != len(termos):
            raise ValueError(f"{n_mat} mat4( em {salva}, mas {len(termos)} termos reconhecidos")
        esperado = len(termos) + (1 if vies is not None else 0)
        n_atrib = len(RE_ATRIB.findall(bloco))
        if n_atrib != esperado:
            raise ValueError(f"{n_atrib} atribuições a result em {salva}, esperado {esperado}")
        passes.append(Passe(salva, grupos, termos, vies))
    return passes


def _conv_da_textura(textura: str) -> tuple:
    m = RE_CONV.match(textura)
    if not m:
        raise ValueError(f"textura inesperada: {textura}")
    j = int(m.group(1)) if m.group(1) else 0
    h = 1 if m.group(2) else 0
    return j, h


def _separar(passes: list) -> tuple:
    convs = [[None, None] for _ in range(N_CONVS)]
    last = [None, None, None]
    d2s = None
    for p in passes:
        if RE_CONV.match(p.salva):
            j, h = _conv_da_textura(p.salva)
            if not (0 <= j < N_CONVS) or convs[j][h] is not None:
                raise ValueError(f"passe 3x3 repetido ou fora da faixa: {p.salva}")
            convs[j][h] = p
        elif p.salva in ("conv2d_last_tf", "conv2d_last_tf1", "conv2d_last_tf2"):
            last[{"conv2d_last_tf": 0, "conv2d_last_tf1": 1, "conv2d_last_tf2": 2}[p.salva]] = p
        elif p.salva == "MAIN":
            d2s = p
    if any(c is None for par in convs for c in par) or any(p is None for p in last) or d2s is None:
        raise ValueError("estrutura do shader diferente da esperada (7 convs, 3 de 1x1, depth-to-space)")
    return convs, last, d2s


def _pesos_conv(j: int, convs: list) -> tuple:
    """Pesos e bias de 8 saídas (h*4 + r) da convolução j, antes do CReLU."""
    n_in = 3 if j == 0 else 16
    W = [0.0] * (8 * n_in * 9)
    B = [0.0] * 8

    def idx(o: int, i: int, kk: int) -> int:
        return (o * n_in + i) * 9 + kk

    for h in (0, 1):
        p = convs[j][h]
        for r in range(4):
            B[h * 4 + r] = p.vies[r]
        for k, dx, dy, M in p.termos:
            g = p.grupos[k]
            kk = (dy + 1) * 3 + (dx + 1)
            if g.textura == "MAIN":
                if j != 0 or g.relu or g.sinal != 1:
                    raise ValueError("entrada MAIN inesperada")
                if any(M[4 * 3:4 * 3 + 4]):
                    # o modelo recebe só RGB (o exe passa 3 canais); o alfa precisaria de fold
                    raise ValueError("peso do alfa da entrada nao nulo; fold do alfa necessario")
                for c in range(3):
                    for r in range(4):
                        W[idx(h * 4 + r, c, kk)] += M[4 * c + r]
            else:
                jin, hin = _conv_da_textura(g.textura)
                if jin != j - 1 or not g.relu:
                    raise ValueError(f"entrada de {p.salva} inesperada: {g.textura}")
                q = hin + (2 if g.sinal < 0 else 0)
                for c in range(4):
                    for r in range(4):
                        W[idx(h * 4 + r, q * 4 + c, kk)] += M[4 * c + r]
    return W, B, n_in


def _fundir_crelu(W: list, B: list, n_in: int) -> tuple:
    """Monta 16 saídas [tf, tf1, -tf, -tf1] com ReLU embutida (o CReLU do GLSL)."""
    Wf = [0.0] * (16 * n_in * 9)
    Bf = [0.0] * 16
    for o_raw in range(8):
        h, r = divmod(o_raw, 4)
        for s in (0, 1):
            O = (h + 2 * s) * 4 + r
            sg = -1.0 if s else 1.0
            Bf[O] = sg * B[o_raw]
            for i in range(n_in):
                for kk in range(9):
                    Wf[(O * n_in + i) * 9 + kk] = sg * W[(o_raw * n_in + i) * 9 + kk]
    return Wf, Bf


def _pesos_ultima(last: list) -> tuple:
    """Convolution 1x1 de 112 para 12 canais. Entrada = Concat das 7 saídas CReLU (16 cada)."""
    W = [0.0] * (12 * 112)
    B = [0.0] * 12
    for t, p in enumerate(last):
        for r in range(4):
            B[t * 4 + r] = p.vies[r]
        for k, dx, dy, M in p.termos:
            g = p.grupos[k]
            if dx or dy or not g.relu:
                raise ValueError("1x1 com deslocamento ou sem ReLU")
            j, h = _conv_da_textura(g.textura)
            q = h + (2 if g.sinal < 0 else 0)
            base = j * 16 + q * 4
            for c in range(4):
                for r in range(4):
                    W[(t * 4 + r) * 112 + base + c] += M[4 * c + r]
    return W, B


def gerar(texto_glsl: str) -> tuple:
    """Devolve (texto do .param, bytes do .bin) a partir do texto do shader."""
    passes = ler_passes(texto_glsl)
    convs, last, _d2s = _separar(passes)

    linhas = ["Input input 0 1 data", "Split split_data 1 2 data data_a data_b"]
    pesos = []
    entrada = "data_a"
    for j in range(N_CONVS):
        W, B, n_in = _pesos_conv(j, convs)
        Wf, Bf = _fundir_crelu(W, B, n_in)
        saida = f"c{j}"
        linhas.append(
            f"Convolution conv{j} 1 1 {entrada} {saida} 0=16 1=3 4=1 5=1 6={len(Wf)} 9=1"
        )
        pesos.append((Wf, Bf))
        if j < N_CONVS - 1:
            linhas.append(f"Split split_{saida} 1 2 {saida} {saida}_a {saida}_b")
            entrada = f"{saida}_a"
    entradas_cat = [f"c{j}_b" for j in range(N_CONVS - 1)] + [f"c{N_CONVS - 1}"]
    linhas.append(f"Concat cat {N_CONVS} 1 " + " ".join(entradas_cat) + " cat 0=0")
    W1, B1 = _pesos_ultima(last)
    linhas.append(f"Convolution last 1 1 cat last 0=12 1=1 5=1 6={len(W1)}")
    pesos.append((W1, B1))
    linhas.append("PixelShuffle shuffle 1 1 last shuffle 0=2")
    linhas.append("Interp interp 1 1 data_b up 0=2 1=2.000000e+00 2=2.000000e+00")
    linhas.append("BinaryOp add 2 1 shuffle up output 0=0")

    blobs = set()
    for ln in linhas:
        partes = ln.split()
        nin, nout = int(partes[2]), int(partes[3])
        blobs.update(partes[4:4 + nin + nout])
    param = "7767517\n" + f"{len(linhas)} {len(blobs)}\n" + "\n".join(linhas) + "\n"

    binario = bytearray()
    for W, B in pesos:
        binario += struct.pack("<I", 0)  # flag fp32 do ncnn
        binario += struct.pack(f"<{len(W)}f", *W)
        binario += struct.pack(f"<{len(B)}f", *B)
    return param, bytes(binario)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description="Converte o shader Anime4K x2 VL para ncnn.")
    ap.add_argument("--glsl", type=Path, default=GLSL_PADRAO, help="shader de origem")
    ap.add_argument("--saida", type=Path, default=SAIDA_PADRAO, help="pasta dos arquivos gerados")
    args = ap.parse_args(argv)
    texto = args.glsl.read_text(encoding="utf-8")
    param, binario = gerar(texto)
    args.saida.mkdir(parents=True, exist_ok=True)
    (args.saida / f"{NOME_MODELO}.param").write_bytes(param.encode("ascii"))
    (args.saida / f"{NOME_MODELO}.bin").write_bytes(binario)
    print(f"{args.saida / (NOME_MODELO + '.param')}: {len(param)} bytes")
    print(f"{args.saida / (NOME_MODELO + '.bin')}: {len(binario)} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
