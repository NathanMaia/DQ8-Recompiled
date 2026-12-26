"""Testes do converter_anime4k. Só dados sintéticos; nenhum arquivo de jogo é usado.

Dois avaliadores independentes, em Python puro (sem numpy):
- avaliador do GLSL: lê Anime4K_Upscale_CNN_x2_VL.glsl e segue o shader passe a
  passe, com amostragem de borda estendida (GL_CLAMP_TO_EDGE);
- avaliador ncnn: lê o .param e o .bin gerados e executa as camadas
  (Convolution com ReLU embutida, Split, Concat, PixelShuffle, Interp bilinear,
  BinaryOp), com padding zero como o ncnn.

Os dois concordam no interior da imagem. A borda difere por construção (padding
diferente), então a comparação exclui MARGEM_BAIXA pixels de baixa resolução em
cada lado, que é o campo receptivo do modelo (7 convoluções 3x3).
"""

from __future__ import annotations

import hashlib
import math
import random
import re
import struct
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import converter_anime4k as cv  # noqa: E402

MARGEM_BAIXA = 7  # 7 convoluções 3x3: campo receptivo de 7 pixels em baixa resolução
TOLERANCIA = 1e-4  # float32 do .bin contra float64 do avaliador do GLSL


# ---------------------------------------------------------------- avaliador do GLSL

def _passes_do_glsl(texto: str) -> list:
    passes = []
    for bloco in re.split(r"(?=^//!DESC)", texto, flags=re.M):
        if not bloco.startswith("//!DESC"):
            continue
        linhas = bloco.splitlines()
        salva = next(re.match(r"^//!SAVE\s+(\S+)", ln).group(1)
                     for ln in linhas if ln.startswith("//!SAVE"))
        grupos, termos, vies = {}, [], None
        for ln in linhas:
            m = re.match(r"^#define\s+(?:go|g)_(\d+)", ln)
            if m:
                tex = re.search(r"(\w+?)_tex(?:Off)?\(", ln).group(1)
                sinal = -1 if re.search(r"max\(\s*-\s*\(", ln) else 1
                grupos[int(m.group(1))] = (tex, sinal, "max(" in ln)
                continue
            m = re.match(r"^\s*(?:vec4\s+)?result\s*(?:\+=|=)\s*mat4\(([^)]*)\)\s*\*\s*"
                         r"(?:go|g)_(\d+)(?:\(([^,]+),\s*([^)]+)\))?;", ln)
            if m:
                M = [float(v) for v in m.group(1).split(",")]
                dx = int(round(float(m.group(3)))) if m.group(3) else 0
                dy = int(round(float(m.group(4)))) if m.group(4) else 0
                termos.append((int(m.group(2)), dx, dy, M))
                continue
            m = re.match(r"^\s*result\s*\+=\s*vec4\(([^)]*)\);", ln)
            if m:
                vies = [float(v) for v in m.group(1).split(",")]
        passes.append({"salva": salva, "grupos": grupos, "termos": termos, "vies": vies})
    return passes


def _bilinear(grade: list, u: float, v: float, w: int, h: int) -> list:
    x0, y0 = math.floor(u), math.floor(v)
    fx, fy = u - x0, v - y0
    xa, xb = min(max(x0, 0), w - 1), min(max(x0 + 1, 0), w - 1)
    ya, yb = min(max(y0, 0), h - 1), min(max(y0 + 1, 0), h - 1)
    p00, p10, p01, p11 = grade[ya][xa], grade[ya][xb], grade[yb][xa], grade[yb][xb]
    return [(1 - fy) * ((1 - fx) * p00[c] + fx * p10[c]) + fy * ((1 - fx) * p01[c] + fx * p11[c])
            for c in range(4)]


def avaliar_glsl(texto: str, img: list, w: int, h: int) -> list:
    """img[y][x] = [r, g, b]. Devolve grade [2h][2w] de [r, g, b] (saída do depth-to-space)."""
    entrada = [[[px[0], px[1], px[2], 1.0] for px in linha] for linha in img]
    texturas = {"MAIN": entrada}

    def amostra(grade, x, y):
        return grade[min(max(y, 0), h - 1)][min(max(x, 0), w - 1)]

    for p in _passes_do_glsl(texto):
        if p["salva"] == "MAIN":
            continue
        grade = [[None] * w for _ in range(h)]
        for y in range(h):
            for x in range(w):
                acc = list(p["vies"])
                for k, dx, dy, M in p["termos"]:
                    tex, sinal, relu = p["grupos"][k]
                    v = amostra(texturas[tex], x + dx, y + dy)
                    if relu:
                        v = [max(sinal * vi, 0.0) for vi in v]
                    for r in range(4):
                        acc[r] += M[r] * v[0] + M[4 + r] * v[1] + M[8 + r] * v[2] + M[12 + r] * v[3]
                grade[y][x] = acc
        texturas[p["salva"]] = grade

    ult = [texturas["conv2d_last_tf"], texturas["conv2d_last_tf1"], texturas["conv2d_last_tf2"]]
    saida = []
    for Y in range(2 * h):
        linha = []
        for X in range(2 * w):
            a, b = X // 2, Y // 2
            s = (Y % 2) * 2 + (X % 2)
            bil = _bilinear(entrada, (X + 0.5) / 2 - 0.5, (Y + 0.5) / 2 - 0.5, w, h)
            linha.append([ult[t][b][a][s] + bil[t] for t in range(3)])
        saida.append(linha)
    return saida


# ---------------------------------------------------------------- avaliador ncnn

def _ler_param(texto: str) -> list:
    linhas = texto.split("\n")
    if linhas[0] != "7767517":
        raise ValueError("magic do param inesperado")
    camadas = []
    for ln in linhas[2:]:
        if not ln:
            continue
        t = ln.split()
        nin, nout = int(t[2]), int(t[3])
        entradas = t[4:4 + nin]
        saidas = t[4 + nin:4 + nin + nout]
        par = {}
        for tok in t[4 + nin + nout:]:
            k, v = tok.split("=", 1)
            par[int(k)] = v
        camadas.append((t[0], t[1], entradas, saidas, par))
    return camadas


def _conv(x: list, Wt, Bv, nout: int, ks: int, act: int) -> list:
    C, H, Wd = len(x), len(x[0]), len(x[0][0])
    pad = (ks - 1) // 2
    xp = []
    for canal in x:
        zeros = [0.0] * (Wd + 2 * pad)
        linhas = [zeros[:] for _ in range(pad)]
        for linha in canal:
            linhas.append([0.0] * pad + linha + [0.0] * pad)
        linhas += [zeros[:] for _ in range(pad)]
        xp.append(linhas)
    kk = ks * ks
    out = []
    for o in range(nout):
        bo = Bv[o] if Bv else 0.0
        mapa = []
        for y in range(H):
            linha = []
            for xx in range(Wd):
                acc = bo
                for i in range(C):
                    base = (o * C + i) * kk
                    xi = xp[i]
                    for ky in range(ks):
                        row = xi[y + ky]
                        for kx in range(ks):
                            acc += Wt[base + ky * ks + kx] * row[xx + kx]
                linha.append(max(acc, 0.0) if act == 1 else acc)
            mapa.append(linha)
        out.append(mapa)
    return out


def _pixel_shuffle(x: list, r: int) -> list:
    C, H, Wd = len(x), len(x[0]), len(x[0][0])
    Co = C // (r * r)
    out = []
    for c in range(Co):
        mapa = []
        for Y in range(H * r):
            mapa.append([x[c * r * r + (Y % r) * r + (X % r)][Y // r][X // r] for X in range(Wd * r)])
        out.append(mapa)
    return out


def _interp_bilinear(x: list, sh: float, sw: float) -> list:
    C, H, Wd = len(x), len(x[0]), len(x[0][0])
    OH, OW = int(H * sh), int(Wd * sw)
    out = []
    for c in range(C):
        mapa = []
        for Y in range(OH):
            fy = max((Y + 0.5) / sh - 0.5, 0.0)
            y0 = int(math.floor(fy))
            y1 = min(y0 + 1, H - 1)
            ay = fy - y0
            linha = []
            for X in range(OW):
                fx = max((X + 0.5) / sw - 0.5, 0.0)
                x0 = int(math.floor(fx))
                x1 = min(x0 + 1, Wd - 1)
                ax = fx - x0
                v00, v01 = x[c][y0][x0], x[c][y0][x1]
                v10, v11 = x[c][y1][x0], x[c][y1][x1]
                linha.append((1 - ay) * ((1 - ax) * v00 + ax * v01) + ay * ((1 - ax) * v10 + ax * v11))
            mapa.append(linha)
        out.append(mapa)
    return out


def avaliar_ncnn(texto_param: str, binario: bytes, img: list, w: int, h: int) -> list:
    """Devolve o blob 'output' como [canal][y][x]."""
    camadas = _ler_param(texto_param)
    pos, pesos = 0, {}
    for tipo, nome, _ent, _sai, par in camadas:
        if tipo != "Convolution":
            continue
        nout, ks, nw = int(par[0]), int(par[1]), int(par[6])
        (tag,) = struct.unpack_from("<I", binario, pos)
        pos += 4
        if tag != 0:
            raise ValueError("flag de peso diferente de fp32")
        Wt = struct.unpack_from(f"<{nw}f", binario, pos)
        pos += 4 * nw
        Bv = ()
        if int(par.get(5, 0)):
            Bv = struct.unpack_from(f"<{nout}f", binario, pos)
            pos += 4 * nout
        pesos[nome] = (Wt, Bv, nout, ks, int(par.get(9, 0)))
    if pos != len(binario):
        raise ValueError("bin com tamanho diferente do esperado pelo param")

    blobs = {"data": [[[img[y][x][c] for x in range(w)] for y in range(h)] for c in range(3)]}
    for tipo, nome, ent, sai, par in camadas:
        if tipo == "Input":
            continue
        if tipo == "Split":
            for s in sai:
                blobs[s] = blobs[ent[0]]
        elif tipo == "Convolution":
            Wt, Bv, nout, ks, act = pesos[nome]
            blobs[sai[0]] = _conv(blobs[ent[0]], Wt, Bv, nout, ks, act)
        elif tipo == "Concat":
            blobs[sai[0]] = [canal for e in ent for canal in blobs[e]]
        elif tipo == "PixelShuffle":
            blobs[sai[0]] = _pixel_shuffle(blobs[ent[0]], int(par[0]))
        elif tipo == "Interp":
            blobs[sai[0]] = _interp_bilinear(blobs[ent[0]], float(par[1]), float(par[2]))
        elif tipo == "BinaryOp":
            if int(par[0]) != 0:
                raise ValueError("BinaryOp que não é soma")
            a, b = blobs[ent[0]], blobs[ent[1]]
            blobs[sai[0]] = [[[a[c][y][x] + b[c][y][x] for x in range(len(a[0][0]))]
                              for y in range(len(a[0]))] for c in range(len(a))]
        else:
            raise ValueError(f"camada não suportada: {tipo}")
    return blobs["output"]


# ---------------------------------------------------------------- testes

def _imagem_sintetica(w: int, h: int, seed: int) -> list:
    rnd = random.Random(seed)
    return [[[rnd.random() for _ in range(3)] for _ in range(w)] for _ in range(h)]


class TesteConversorAnime4K(unittest.TestCase):
    W = H = 24

    @classmethod
    def setUpClass(cls):
        cls.glsl = cv.GLSL_PADRAO.read_bytes().decode("utf-8")
        cls.param_bytes = (cv.SAIDA_PADRAO / f"{cv.NOME_MODELO}.param").read_bytes()
        cls.bin_bytes = (cv.SAIDA_PADRAO / f"{cv.NOME_MODELO}.bin").read_bytes()

    def test_avaliadores_concordam_no_interior(self):
        img = _imagem_sintetica(self.W, self.H, seed=20261226)
        saida_glsl = avaliar_glsl(self.glsl, img, self.W, self.H)
        saida_ncnn = avaliar_ncnn(self.param_bytes.decode("ascii"), self.bin_bytes, img, self.W, self.H)
        margem = 2 * MARGEM_BAIXA
        maior_diff, maior_valor = 0.0, 0.0
        for Y in range(margem, 2 * self.H - margem):
            for X in range(margem, 2 * self.W - margem):
                for c in range(3):
                    a = saida_glsl[Y][X][c]
                    b = saida_ncnn[c][Y][X]
                    maior_diff = max(maior_diff, abs(a - b))
                    maior_valor = max(maior_valor, abs(a))
        self.assertGreater(maior_valor, 0.01, "saída do GLSL trivial; teste não exerceu o modelo")
        self.assertLess(maior_diff, TOLERANCIA)

    def test_conversor_reproduz_modelo_commitado(self):
        param, binario = cv.gerar(self.glsl)
        self.assertEqual(param.encode("ascii"), self.param_bytes)
        self.assertEqual(binario, self.bin_bytes)

    def test_estrutura_do_modelo(self):
        linhas = self.param_bytes.decode("ascii").split("\n")
        self.assertEqual(linhas[0], "7767517")
        tipos = [ln.split()[0] for ln in linhas[2:] if ln]
        self.assertEqual(tipos.count("Convolution"), 8)
        self.assertEqual(tipos.count("Concat"), 1)
        self.assertEqual(tipos.count("PixelShuffle"), 1)
        self.assertEqual(tipos.count("Interp"), 1)
        self.assertEqual(tipos.count("BinaryOp"), 1)
        convs = [ln for ln in linhas[2:] if ln.startswith("Convolution")]
        self.assertEqual(sum(" 9=1" in ln for ln in convs), 7)
        self.assertIn("6=432", convs[0])
        self.assertIn("1=1 5=1 6=1344", convs[-1])
        self.assertIn("0=12", convs[-1])

    def test_sha256_do_glsl_igual_ao_do_readme(self):
        readme = (cv.PASTA_ANIME4K / "README.md").read_text(encoding="utf-8")
        m = re.search(r"^\| SHA-256 \| `([0-9a-f]{64})` \|", readme, re.M)
        self.assertIsNotNone(m, "linha SHA-256 não encontrada no README")
        self.assertEqual(hashlib.sha256(cv.GLSL_PADRAO.read_bytes()).hexdigest(), m.group(1))

    def test_termo_com_sinal_trocado_e_rejeitado(self):
        trocado = self.glsl.replace("result += mat4(", "result -= mat4(", 1)
        self.assertNotEqual(trocado, self.glsl)
        with self.assertRaises(ValueError):
            cv.ler_passes(trocado)

    def test_linha_de_bias_duplicada_e_rejeitada(self):
        m = re.search(r"^[ \t]*result \+= vec4\(.*\r?\n", self.glsl, re.M)
        self.assertIsNotNone(m)
        duplicado = self.glsl[:m.end()] + m.group(0) + self.glsl[m.end():]
        with self.assertRaises(ValueError):
            cv.ler_passes(duplicado)


if __name__ == "__main__":
    unittest.main()
