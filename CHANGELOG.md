# Changelog

Changes to this fork, in plain language. [Português abaixo](#português).

This project is a modified fork of [Sinan-Karakaya/DQ8-Recompiled](https://github.com/Sinan-Karakaya/DQ8-Recompiled), which did the original work of running the game natively on a computer. It is free and non-commercial, contains nothing from the game, and is not affiliated with Square Enix or Level-5.

## 2027-01-02

After updating, press **Build again** in the launcher. It takes about as long as the first build. Your saves, settings, HD art and movies stay where they are.

### Smaller and tidier game folder
- After building, the launcher deletes the files only needed to compile the game, about 2 GB on Windows. On a Mac they are kept.
- Logs are now together in a `logs` folder.
- HD art and movies share one mods folder, `Extracted_Usa/mods`. Movies in the older `mods/movies` folder still play.
- Moving your disc image to another folder no longer needs a new build. On a Mac it still does.
- **Build again** on the same version now compiles everything, because those files are gone.

## 2026-12-31

After updating, press **Build again** in the launcher. It takes about as long as the first build.

### Smoother
- A boss fight no longer slows down during some character attacks at high resolution.
- The game pauses less often to prepare textures and HD art.
- Some cutscenes now take less work to draw.

### Fixed
- Several rare picture errors, where part of the screen could show an outdated image, lose something that had been drawn or show the wrong texture. Most were found by automated tests rather than during play.

## 2026-12-30

After updating, press **Build again** in the launcher. It takes about as long as the first build.

### Faster on Windows
- The launcher checks whether your processor has AVX2 and, if so, builds the game to use it.
- Faster SSE4.1 code, which was switched off by mistake, now runs on every 64-bit PC.
- In a heavy indoor scene on one test PC, the game went from 21–25 to about 30 frames per second.

### Fixed
- Characters no longer vanish in the middle of some cutscenes. The game's math now stops at the largest number, as the console's does, instead of turning into "infinity".
- Whole numbers are turned into decimals the way the console does it, which closes a rare gap in the patterned background of the game's windows (fix from [Sinan-Karakaya/PS2Recomp](https://github.com/Sinan-Karakaya/PS2Recomp)).

### New
- **Better bug reports.** `dq8.log`, in your game folder, now records your hardware, settings, drive and performance. Your user name is removed, and nothing is sent anywhere. Set `DQ8_DIAG=0` to turn it off.

## 2026-12-26

### New
- **High definition art** (optional; Windows and Linux on x86-64, experimental on Linux on ARM): text, menus, icons, portraits and maps redrawn in higher resolution on your own computer, from your own disc.
- **HD art packs:** export and import your HD art as a .zip file. The project does not host or distribute packs.
- **HD text on Linux**, with a font that comes with the project.
- **Xbox or Nintendo button icons** in the game's prompts.
- **Anisotropic filtering** up to 16x.

### Fixed
- Walking diagonally with the left stick.
- Missing or damaged files are reported in plain words.

## Credits

**Sinan-Karakaya** made the original DQ8-Recompiled, and **ran-j** and contributors made PS2Recomp. All other authors and licenses are listed in [NOTICE](NOTICE). **Level-5** and **Square Enix** made Dragon Quest VIII; please support them.

## Português

Este projeto é um fork modificado de [Sinan-Karakaya/DQ8-Recompiled](https://github.com/Sinan-Karakaya/DQ8-Recompiled), autor do trabalho original de rodar o jogo nativamente no computador. É gratuito, sem fins lucrativos, não contém nada do jogo e não tem vínculo com a Square Enix ou a Level-5.

### 2027-01-02

Depois de atualizar, aperte **Build again** no launcher. Leva mais ou menos o mesmo tempo da primeira compilação. Seus saves, opções, arte HD e vídeos ficam onde estão.

**Pasta do jogo menor e mais organizada**
- Depois de compilar, o launcher apaga os arquivos que só servem para compilar o jogo, cerca de 2 GB no Windows. No Mac eles são mantidos.
- Os logs agora ficam juntos na pasta `logs`.
- A arte HD e os vídeos usam uma só pasta de mods, `Extracted_Usa/mods`. Vídeos na pasta antiga, `mods/movies`, continuam funcionando.
- Mudar a imagem do disco de pasta não exige mais uma nova compilação. No Mac ainda exige.
- **Build again** na mesma versão agora compila tudo, porque esses arquivos não existem mais.

### 2026-12-31

Depois de atualizar, aperte **Build again** no launcher. Leva mais ou menos o mesmo tempo da primeira compilação.

**Mais fluidez**
- Uma luta contra chefe não fica mais lenta durante alguns ataques dos personagens em resolução alta.
- O jogo faz menos pausas para preparar texturas e a arte HD.
- Algumas cutscenes agora dão menos trabalho para desenhar.

**Correções**
- Vários erros raros de imagem, em que parte da tela podia mostrar uma imagem antiga, perder algo que já tinha sido desenhado ou exibir a textura errada. A maioria foi encontrada por testes automáticos, e não durante o jogo.

### 2026-12-30

Depois de atualizar, aperte **Build again** no launcher. Leva mais ou menos o mesmo tempo da primeira compilação.

**Mais rápido no Windows**
- O launcher verifica se o processador tem AVX2 e, se tiver, compila o jogo para usá-lo.
- Um código SSE4.1 mais rápido, que estava desligado por engano, agora roda em qualquer PC de 64 bits.
- Em uma cena interna pesada, em um PC de teste, o jogo passou de 21–25 para cerca de 30 quadros por segundo.

**Correções**
- Personagens não somem mais no meio de algumas cutscenes. As contas do jogo agora param no maior número possível, como no console, em vez de virar "infinito".
- A conversão de números inteiros para decimais agora segue o console, o que fecha uma falha rara no fundo estampado das janelas do jogo (correção de [Sinan-Karakaya/PS2Recomp](https://github.com/Sinan-Karakaya/PS2Recomp)).

**Novidades**
- **Relatos de problemas melhores.** O `dq8.log`, na pasta do jogo, agora registra hardware, configurações, disco e desempenho. O seu nome de usuário é removido e nada é enviado. `DQ8_DIAG=0` desliga.

### 2026-12-26

**Novidades**
- **Arte em alta definição** (opcional; Windows e Linux x86-64, experimental no Linux em ARM): textos, menus, ícones, retratos e mapas refeitos em resolução maior no seu computador, a partir do seu disco.
- **Pacotes de arte:** exporte e importe a arte HD em um arquivo .zip. O projeto não hospeda nem distribui pacotes.
- **Texto em alta definição no Linux**, com uma fonte que vem no projeto.
- **Ícones de botões de Xbox ou Nintendo** nos avisos do jogo.
- **Filtro anisotrópico** até 16x.

**Correções**
- Andar na diagonal com o analógico esquerdo.
- Arquivos ausentes ou corrompidos são avisados com clareza.
