# Anime4K (thirdparty)

Cópia de contingência do shader Anime4K (bloc97) para upscale 2x, e do modelo ncnn convertido a partir dele. Existe para o projeto não depender da disponibilidade do repositório original.

## Origem

| Item | Valor |
|---|---|
| Projeto | Anime4K, https://github.com/bloc97/Anime4K |
| Versão | v4.0.1 (release do GitHub) |
| Arquivo | `Anime4K_Upscale_CNN_x2_VL.glsl` |
| SHA-256 | `5638fe31c37c151a3443fea3451a3ef91af073f4dbb9615f6c0d1e29db11493d` |
| Licença | MIT, Copyright (c) 2019-2021 bloc97 (ver `LICENSE.txt`) |

O shader é cópia byte a byte do arquivo de referência usado nos testes locais. Não foi alterado.

Observação: os blocos internos do shader trazem o rótulo `Anime4K-v3.2`. A versão v4.0.1 é a da release v4.0.1 do GitHub, de onde o arquivo foi obtido.

## Modelo convertido

`models/anime4k-x2-vl.param` e `models/anime4k-x2-vl.bin` (ncnn, fp32), gerados por `tools/hdtex/converter_anime4k.py` a partir do shader. Não editar à mão.

| Item | Valor |
|---|---|
| SHA-256 `models/anime4k-x2-vl.param` | `8f541ebc58a2193afdbfdaf851e536fe170eaedba4bf8dd7eda3be814462d36c` |
| SHA-256 `models/anime4k-x2-vl.bin` | `e23821e77b1a0bd90e75dd23be9440b582fc18f41eac70d68568e266dd321bea` |

Uso com `tools/upscaler/realesrgan-ncnn-vulkan.exe`:

```
realesrgan-ncnn-vulkan -i entrada.png -o saida.png -m thirdparty/anime4k/models -n anime4k-x2-vl -s 2
```

O caminho de `-m` precisa conter `models`. A entrada e a saída do modelo ficam em [0, 1]; o executável faz a conversão de 0 a 255.

Mapeamento do GLSL para o modelo:
- 7 convoluções 3x3 de 8 canais (tf e tf1). Cada uma vira uma Convolution de 16 saídas com ReLU embutida: pesos W e -W, bias b e -b, na ordem [tf, tf1, -tf, -tf1]. Isso é o CReLU do shader.
- Concat das 7 saídas (112 canais), na ordem da cadeia.
- Convolution 1x1 de 112 para 12 canais.
- PixelShuffle 2 (12 para 3 canais).
- BinaryOp soma com Interp bilinear 2x da entrada.

O conversor confirma que a 4ª coluna (alfa) da primeira camada do GLSL tem peso zero, então o modelo recebe só RGB.

Diferença conhecida: as convoluções do ncnn usam padding zero, e o GLSL amostra com borda estendida. A diferença fica nas bordas da imagem, cerca de 8 px na saída 2x.

## Verificação

Testes, a partir da raiz de `DQ8Recomp-source`:

```
python -B -m unittest discover -s tools/hdtex -p "test_converter_anime4k.py"
```

Regerar o modelo:

```
python -B tools/hdtex/converter_anime4k.py
```

Números medidos nesta versão:
- Dois avaliadores independentes em Python puro (um lê o GLSL, outro lê o `.param` e o `.bin`) concordam no interior de uma imagem sintética 24x24. Diferença máxima de 3e-8.
- Executável com GPU (AMD, Vulkan) contra o FFmpeg com libplacebo e o mesmo shader, saída 2x, quatro células RGB. Diferença máxima de 2 níveis e média de 0,1 a partir de 8 px da borda.
- Duas passadas (4x): diferença máxima de 3 níveis no interior e média de 0,2. Não é critério de aceite; fica registrado.

Não verificado: outras GPUs e outros sistemas operacionais.
