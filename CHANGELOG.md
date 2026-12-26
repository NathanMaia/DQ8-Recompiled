# Changelog

Changes to this fork, in plain language. [Português abaixo](#português).

This project is a modified fork of [Sinan-Karakaya/DQ8-Recompiled](https://github.com/Sinan-Karakaya/DQ8-Recompiled), which did the original work of running the game natively on a computer. It is free and non-commercial, contains nothing from the game, and is not affiliated with Square Enix or Level-5.

## 2026-12-26

### New
- **High definition art (optional, Windows only).** Text, menus, icons, portraits and maps can be redrawn in higher resolution. Your computer does it from your own copy of the game, from the launcher or from the F1 menu in the game, with a progress bar. No game images are downloaded or shared.
- **Update HD art button.** When a later version improves the art, one click redoes only what changed.
- **Xbox or Nintendo button icons** in the game's prompts, to match your controller.
- **Anisotropic filtering up to 16x**, which keeps floors and walls sharp when seen at an angle.

### Better
- Item icons and character portraits are upscaled with a recipe chosen to keep the original drawing.
- The project keeps its own copies of the libraries and models it needs, so it does not depend on those websites. FFmpeg and the build tools are still downloaded from their own sites.
- Missing or damaged files are detected and reported in plain words.

### Fixed
- Walking diagonally with the left stick.

### Not in this release
- No Mac download: GitHub had no macOS machine to build it on. Macs can still build from source, or use an older release.

### Thanks
- **Sinan-Karakaya**: the original DQ8-Recompiled.
- **ran-j** and contributors: PS2Recomp, which translates the game.
- **Xintao Wang** and contributors: Real-ESRGAN, the image upscaler. **Tencent**: ncnn, which runs it.
- **Jacob**: the 4x-FSMangaV2 model (CC BY-NC-SA 4.0, non-commercial use only).
- **bloc97**: Anime4K (MIT).
- **Level-5** and **Square Enix** made Dragon Quest VIII. Please support them.
- Every other library and its author are listed in [NOTICE](NOTICE); license details are in [thirdparty/archives](thirdparty/archives/README.md).

## Português

Este projeto é um fork modificado de [Sinan-Karakaya/DQ8-Recompiled](https://github.com/Sinan-Karakaya/DQ8-Recompiled), autor do trabalho original de rodar o jogo nativamente no computador. É gratuito, sem fins lucrativos, não contém nada do jogo e não tem vínculo com a Square Enix ou a Level-5.

### 2026-12-26

**Novidades**
- **Arte em alta definição (opcional, somente Windows).** Textos, menus, ícones, retratos e mapas podem ser refeitos em resolução maior. O seu computador faz isso a partir da sua cópia do jogo, pelo launcher ou pelo menu F1, com barra de progresso.
- **Botão "Update HD art".** Quando uma versão futura melhorar a arte, um clique refaz só o que mudou.
- **Ícones de botões de Xbox ou Nintendo**, de acordo com o seu controle.
- **Filtro anisotrópico até 16x**, que mantém chão e paredes nítidos vistos de lado.

**Melhorias**
- Ícones de itens e retratos usam uma receita escolhida para preservar o desenho original.
- O projeto guarda cópias das bibliotecas e modelos de que precisa (o FFmpeg e as ferramentas de compilação ainda são baixados).
- Arquivos ausentes ou corrompidos são avisados com clareza.

**Correções**
- Andar na diagonal com o analógico esquerdo.

**Fora deste release**
- Sem download para Mac: o GitHub não tinha máquina macOS para gerá-lo. No Mac é possível compilar pelo código-fonte ou usar um release anterior.

**Créditos:** os mesmos da seção em inglês; os autores estão em [NOTICE](NOTICE) e as licenças em [thirdparty/archives](thirdparty/archives/README.md).
