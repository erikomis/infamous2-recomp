# inFAMOUS 2 — recompilação estática para macOS (e Android, experimental)

<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

🌐 [English](README.md) · **Português (BR)**

Port nativo do **inFAMOUS 2** (PS3, versão digital `NPUA80638`) para
**macOS/arm64**, feito com recompilação estática: o código PowerPC e SPU do
jogo é traduzido para C/C++ e compilado como um executável nativo, com
gráficos em Metal. Não é um emulador.

**O jogo inicia, mostra os menus e as cutscenes, e New Marais é jogável**, a
~38-40 fps em Macs com Apple silicon nas execuções sem janela (o jogo não tem
limite de 30 fps no gameplay). Baixe o app na
[**release alpha v0.2.24**](https://github.com/erikomis/infamous2-recomp/releases/tag/v0.2.24)
e ele recompila o jogo a partir da sua própria cópia ([como](#baixar-e-jogar));
a partir da v0.2.7, o app se atualiza sozinho.

Desde dezembro de 2026 o mesmo jogo recompilado também é montado para
**Android** (arm64, Vulkan). Essa versão é experimental e só pode ser
montada a partir do código: nenhum APK foi publicado ([detalhes](#android-experimental)).

| | |
| --- | --- |
| [<img src="docs/screenshots/01-boot-sucker-punch-logo.jpg" width="420" alt="Logo da Sucker Punch no boot">](docs/screenshots/01-boot-sucker-punch-logo.jpg)<br>Boot: os logos dos estúdios | [<img src="docs/screenshots/02-main-menu.jpg" width="420" alt="Menu principal, COMEÇAR UM JOGO NOVO">](docs/screenshots/02-main-menu.jpg)<br>Menu principal 3D |
| [<img src="docs/screenshots/03-intro-comic.jpg" width="420" alt="Vídeo de abertura em quadrinhos">](docs/screenshots/03-intro-comic.jpg)<br>Abertura em quadrinhos (vídeo Bink) | [<img src="docs/screenshots/04-cutscene-sunset-docks.jpg" width="420" alt="Cutscene no motor, barco no cais ao pôr do sol">](docs/screenshots/04-cutscene-sunset-docks.jpg)<br>Chegada a New Marais (cutscene no motor do jogo) |
| [<img src="docs/screenshots/05-cutscene-kuo.jpg" width="420" alt="Cutscene no motor, Kuo no píer">](docs/screenshots/05-cutscene-kuo.jpg)<br>Kuo no píer (cutscene no motor do jogo) | [<img src="docs/screenshots/06-pier-gameplay.jpg" width="420" alt="Cole no píer, de dia">](docs/screenshots/06-pier-gameplay.jpg)<br>Gameplay: o píer de dia |
| [<img src="docs/screenshots/07-street-amp.jpg" width="420" alt="Cole com o Amp numa rua de New Marais">](docs/screenshots/07-street-amp.jpg)<br>As ruas de New Marais, com o Amp na mão | [<img src="docs/screenshots/08-street-corner.jpg" width="420" alt="Esquina de New Marais no fim da tarde">](docs/screenshots/08-street-corner.jpg)<br>Fim de tarde na cidade |
| [<img src="docs/screenshots/09-dusk-neon-taxi.jpg" width="420" alt="Letreiros de neon e um táxi ao entardecer">](docs/screenshots/09-dusk-neon-taxi.jpg)<br>Neon ao entardecer |  |

<sub>Quadros do próprio port rodando num Mac com Apple silicon (M4 Pro),
montado a partir da cópia do próprio jogador, nos 1280×720 do jogo; as
legendas estão em português do Brasil, a dublagem padrão do port. inFAMOUS 2 ©
Sony Interactive Entertainment, desenvolvido pela Sucker Punch Productions;
mostrado só para documentar o port.</sub>

Construído sobre o [ps3recomp](https://github.com/sp00nznet/ps3recomp) e,
principalmente, sobre o **fork do inFAMOUS 1** do
[NoahBPeterson](https://github.com/NoahBPeterson/ps3recomp), que trouxe o
firmware em LLE e as correções que fizeram o primeiro jogo rodar no Mac. Veja
[CREDITS.pt-BR.md](CREDITS.pt-BR.md).

> [!WARNING]
> **Alpha, ainda não testado do começo ao fim.** O jogo roda do boot até as
> primeiras missões de New Marais no macOS com Apple silicon (e, de forma
> experimental e mais lenta, num tablet Android). Ninguém
> passou ainda de 1% da história, então missões mais adiante podem quebrar. O
> que falta está no [ROADMAP.pt-BR.md](ROADMAP.pt-BR.md).

> **Este repositório não contém o jogo, o firmware, chaves da Sony nem nada
> traduzido a partir deles.** Cada pessoa gera tudo localmente a partir da
> própria cópia legítima. Projeto de fãs, sem afiliação com a Sony Interactive
> Entertainment nem com a Sucker Punch Productions.

## Estado

| | |
| --- | --- |
| Boot, firmware em LLE, SPURS, áudio Wwise (jobs SPU) | ✅ |
| Aviso de saúde, logos dos estúdios, vídeos Bink, telas de loading | ✅ |
| Menu principal 3D, menu de pausa, opções | ✅ |
| Jogo novo → abertura em quadrinhos → cutscenes no motor do jogo | ✅ |
| Prólogo em Empire City (a Besta, o cargueiro) | ✅ |
| New Marais: primeiras missões, jogadas com janela e DualSense | ✅ |
| Desempenho | ✅ ~38-40 fps na caminhada por New Marais sem janela em Apple silicon. O jogo não tem limite de 30 fps no gameplay; menus e quadrinhos ficam em 30, como no console. Falta confirmar numa sessão longa com janela |
| Resolução interna 1080p / 1440p / 4K | ✅ desde a v0.2.9; 1080p roda a ~37 fps sem janela desde a correção com framebuffer fetch (v0.2.11); 4K ainda é pesado demais |
| Ultrawide 21:9 e 32:9 (visão mais larga, HUD em 16:9 no centro) | ✅ desde a v0.2.10, conferido sem janela |
| Controle (DualSense testado; DualShock 4 e Xbox pelo SDL), vibração, reconexão sem reiniciar | ✅ |
| Teclado e mouse (câmera no mouse, remapeáveis, também ao vivo no menu dentro do jogo) | 🧪 mapeados, pouco testados com janela |
| Avisos de botão que seguem o controle (A/B/X/Y do Xbox, teclas do teclado) | 🧪 desde a v0.2.6, conferidos sem janela, falta testar com janela |
| Menu dentro do jogo (F1 / Cmd+, / L3+R3): imagem, áudio, controles, idiomas do jogo, HUD de desempenho | ✅ desde a v0.2.4 (mudanças ao vivo) |
| Sair do jogo (F1 > Sair do jogo, Cmd+Q, fechar a janela) | ✅ desde a v0.2.10, conferido sem janela; um save sendo gravado termina antes |
| Pacotes de texturas e mais efeitos de imagem (claridade, curvas, predefinições de cor) | 🧪 desde a v0.2.8, falta testar com janela |
| Saves e troféus (em `~/Library/Application Support`), gerenciador de saves no app | ✅ |
| Dublagem e legendas em português do Brasil (padrão), outros idiomas que a sua cópia traz, DLC | ✅ |
| O app: instalar, recompilar, jogar, ajustes, controles, saves, modo de depuração | ✅ [alpha v0.2.24](https://github.com/erikomis/infamous2-recomp/releases/tag/v0.2.24) |
| O app se atualiza sozinho | ✅ desde a v0.2.7 (confirmado em 2026-10-23: a 0.2.7 se atualizou sozinha para a 0.2.9) |
| Adicionar à Steam (Big Picture com o controle) | 🧪 desde a v0.2.7, falta testar com a Steam |
| Jogo inteiro | ❓ ninguém passou ainda de 1% |
| Android (arm64, Vulkan) | 🧪 experimental, só montada a partir do código (nenhum APK publicado); ~21,5-23 fps na caminhada por New Marais em 720p num tablet com Snapdragon 8s Gen 4, com a meta de 30 estáveis ([detalhes](#android-experimental)) |
| Linux e Windows | ⏳ planejado |

Detalhes e próximos passos em [ROADMAP.pt-BR.md](ROADMAP.pt-BR.md).

Os metadados do projeto para catálogos e ferramentas ficam em [`.recomp.json`](.recomp.json),
conforme a [especificação do recomp.board](https://recomp.fyi/spec). Mantenha o arquivo
atualizado quando mudar o estado do projeto, a versão do jogo suportada ou as plataformas de destino.

## Baixar e jogar

Você precisa de um Mac com Apple silicon e da sua própria cópia do inFAMOUS 2
(a versão da PSN `NPUA80638`, por exemplo instalada no
[RPCS3](https://rpcs3.net) com a licença `.rap`).

> **Versão do jogo: só a 1.03.** O port é feito para o jogo com a
> **atualização 1.03** (`APP_VER 01.03`). O jogo base (01.00) não funciona: o
> executável e os módulos de job das SPUs são outros, e a recompilação para
> na etapa *jobs*. Instale a atualização 1.03 no RPCS3 (*File → Install
> Packages/Raps/Edats*, o `.pkg` da atualização); depois a lista de jogos do
> RPCS3 mostra o jogo como 01.03.

1. Baixe o `infamous2-recomp_0.2.24_aarch64.dmg` da
   [release v0.2.24](https://github.com/erikomis/infamous2-recomp/releases/tag/v0.2.24)
   (a [página de releases](https://github.com/erikomis/infamous2-recomp/releases) mostra se saiu uma mais nova)
   e arraste o app para Aplicativos. Ele não é notarizado: na primeira vez,
   botão direito > Abrir (ou Ajustes do Sistema > Privacidade e Segurança >
   Abrir Mesmo Assim).
2. O app lista o que ainda falta no seu Mac (Xcode Command Line Tools, alguns
   pacotes do Homebrew) e instala com o seu OK.
3. Escolha a pasta do jogo; o `.rap` é encontrado sozinho. A descriptografia
   usa o RPCS3 se você tiver, ou o seu próprio arquivo de chaves e o firmware
   do PS3 (uma pasta `dev_flash` ou o `PS3UPDAT.PUP` da Sony). Nenhuma chave
   vem com o app.
4. **Instalar** (a primeira recompilação leva alguns minutos), depois
   **Jogar**.

A partir da v0.2.7, o app se atualiza sozinho: o cartão de Atualizações na
tela inicial oferece **Baixar e instalar** e depois **Reiniciar para
concluir** (assinado e conferido; "Procurar atualizações automaticamente"
pode ser desligado). Depois de atualizar, ele oferece **Recompilar o jogo**.
Na v0.2.6 ou anterior, instale o app novo à mão uma vez. A release não traz
arquivos do jogo: o app recompila o jogo no seu Mac.

## O app

[`launcher/`](launcher/README.md) é um app de desktop (Tauri) que faz tudo
isso sem terminal, com o visual do próprio jogo: Início (a arte da sua cópia,
JOGAR, ajustes rápidos, último save, estado), Gráficos, Desempenho, Jogo,
Controles e Avançado.

- **Instalar / recompilar** com barra de progresso: confere e instala as
  ferramentas, acha a sua cópia e o `.rap`, descriptografa com ou sem o RPCS3.
- **Gráficos:** janela, tela cheia ou sem bordas, tela, vsync, gamma, filtragem
  anisotrópica, FXAA ou SMAA, nitidez (CAS), vibrance, contraste, ampliação
  MetalFX, contador de fps e perfis prontos (Desempenho / Equilibrado /
  Qualidade). O Modo Jogo do macOS liga em tela cheia.
- **Controles:** remapeamento de teclado, mouse e controle, câmera no mouse,
  vibração; **áudio** (volume e saída); **idioma do jogo** (os que a sua
  cópia traz), com a voz e as legendas/menus cada um no seu idioma se quiser
  (ex.: voz em inglês, legendas em português).
- **Saves:** listar, fazer backup, restaurar, importar/exportar com o RPCS3,
  `.zip`.
- **Troféus:** os troféus do jogo com os seus desbloqueios (nomes e ícones da
  sua cópia), e um aviso "Troféu desbloqueado" dentro do jogo.
- **Patches da comunidade** do seu próprio arquivo de patches do RPCS3: pular
  a abertura, campo de visão maior.
- **Modo de depuração** (Avançado > Modo de depuração): jogue normalmente
  enquanto o jogo anota o que dá errado (funções que faltam, falhas de
  shader/textura, travadas da GPU, falhas das SPUs, áudio atrasando, arquivos
  que não abrem, quedas de fps) e mantém um índice da sessão com os horários;
  aperte **F12** no jogo (ou **Capturar este quadro** no app) quando algo
  parecer errado: ele salva os render targets do quadro e uma captura de tela
  do quadro seguinte exatamente como a janela mostra
  (`surf/screen_<data>-<hora>.png`, depois do supersampling, da nitidez, dos
  efeitos de cor e do menu F1). Depois,
  **Analisar** roda `infamous2-lle/tools/log_triage.py` na sessão e lista os
  principais problemas (também em `triage.md` na pasta da sessão, para um
  desenvolvedor ou um agente percorrer), e **Criar .zip** junta tudo para uma
  issue. Detalhes em [launcher/README.md](launcher/README.md#debug-mode-report-a-problem).
  E um **visualizador do log do jogo** que acompanha o log ao vivo.
- **Cartão de Atualizações:** baixa e instala uma versão nova do app
  (assinada, conferida, um clique e reiniciar), e oferece recompilar quando o
  jogo instalado é mais antigo que as fontes do app.
- **O ícone da sua cópia** no Dock para o app e para o jogo (lido da sua
  instalação, nunca distribuído).
- **Atalho Jogar** (Início > Status): um ícone "Play inFAMOUS 2" na Mesa que
  abre o app e já começa o jogo com os seus ajustes.
- **Adicionar à Steam** (Início > Status, opcional): o inFAMOUS 2 como jogo
  não-Steam, com capas feitas a partir da sua cópia, para abrir pelo Big
  Picture com o controle; **Remover da Steam** tira de novo.

**Dentro do jogo,** F1 (fn+F1), Cmd+, ou L3+R3 abre o **menu dentro do
jogo**: imagem (gama, nitidez, FXAA/SMAA, vibrance, contraste, claridade,
curvas, predefinições de cor, MetalFX, vsync, modo de tela, resolução interna,
proporção da tela), volume, controles (remapeamento ao vivo de teclado, mouse
e controle, "jogar com" controle / teclado e mouse / os dois, vibração,
mouse), os idiomas da voz e do texto, um HUD de desempenho (fps, tempo de
quadro, CPU/GPU) e **Sair do jogo**. Um DualSense que desliga volta sozinho em
cerca de um segundo.

| | |
| --- | --- |
| [<img src="launcher/docs/screenshots/home.png" width="420" alt="Início do launcher">](launcher/docs/screenshots/home.png) | [<img src="launcher/docs/screenshots/graphics.png" width="420" alt="Página de Gráficos do launcher">](launcher/docs/screenshots/graphics.png) |

O CI gera o app para macOS, Windows e Linux a cada mudança (o jogo em si por
enquanto só compila no macOS, além da versão experimental para Android, que é
montada num Mac); os instaladores ainda não são assinados.

## Android (experimental)

Desde 2026-12-17 o jogo também é montado para Android (arm64), com gráficos
em Vulkan. **É experimental e não há APK para baixar.** Ele é montado a
partir do código num Mac que já recompilou o jogo a partir da cópia do
próprio jogador, e depois instalado no aparelho por USB (`adb`), junto com os
arquivos do jogo. O APK não leva dados do jogo nem chaves. Como montar:
[`infamous2-lle/notes/android/README.md`](infamous2-lle/notes/android/README.md)
(em inglês).

Testado num aparelho só: um tablet Lenovo com Snapdragon 8s Gen 4 (Adreno
825), em 720p.

- **Funciona:** boot, menus, carregar um save e jogar em New Marais, com
  controle (DualSense ou qualquer controle que o SDL reconheça) ou com os
  controles na tela.
- **Imagem:** os passes de luz e de SSAO rodam na GPU, como no Mac. As opções
  que só existem no Metal (MetalFX, geração de quadros, resolução interna)
  não se aplicam. A distância de desenho fica em 0,9 da do PS3, nunca menos.
- **Velocidade:** ~13 fps no píer em 2026-12-18. Numa caminhada por script
  de 240 s em New Marais (de uma execução para outra varia cerca de ±2 fps):
  ~17 fps em 2026-12-23, ~19,5 fps na manhã de 2026-12-27 e ~21,5-23 fps à
  noite.
- **Meta:** 30 fps estáveis em 720p, com código mais rápido: sem geração de
  quadros e sem cortar gráficos.

O que subiu o fps em dezembro (cada mudança medida no tablet e conferida em
vídeo, procurando piscadas e pontinhos escuros):

- Agrupamento de draws no Vulkan, framebuffer fetch nos decals e threads
  distribuídas por tipo de núcleo: ~13 -> ~20 fps no píer.
- Um cache de texturas do tamanho certo para andar, nenhuma espera da GPU a
  cada textura nova, e o congelamento em cerca de uma caminhada a cada quatro
  corrigido (o RSX lia um buffer de comandos do Edge que a SPU ainda estava
  preenchendo).
- Passes só do Android sobre o código traduzido (tail calls diretas, as
  proteções de memória numa tabela, registradores da SPU em variáveis locais)
  e o skinning e o culling do Edge como uma região exata cada.
- O job de SPU que monta a lista de render em C nativo (cerca de +7-9% de
  fps), vindo de outros ports do inFAMOUS 2 (veja
  [CREDITS.pt-BR.md](CREDITS.pt-BR.md)); um runtime de SPU mais enxuto a cada
  comando de DMA (`PS3_SPURT`, +10% numa execução); helpers de SPU em NEON
  inline (mesmos resultados, menos CPU nas SPUs).
- A thread principal cochila em vez de girar em vão enquanto espera os jobs
  de SPU (+7,4% de fps, -6,4% de CPU), e dados de vértice e de textura que não
  mudaram pulam o hash (-2% de CPU).
- Padrões mais frios, para esquentar menos o aparelho (dicas de energia,
  power-gating da Adreno, timer slack).
- Corrigido: a sombra de um prédio próximo deslizava com a câmera e sumia
  quando o Cole escalava (o backend Vulkan ignorava o depth clamp que o jogo
  pede para quem projeta sombra; o Metal respeita desde a v0.2.14).

Em andamento: o job de SPU da animação dos personagens em C nativo, mais
jobs em C nativo vindos de outros ports do inFAMOUS 2 com licença MIT, uma
dica de taxa de quadros para a tela do Android e menos aquecimento. Testado e
descartado: o driver Vulkan Turnip (pontinhos pretos na tela) e cortes só na
thread do RSX (exatos, mas sem ganho de fps: o quadro espera a thread
principal do PPU, que espera os jobs de SPU).

## Problemas conhecidos

- Corrigido na v0.2.12: as sombras do sol estavam invertidas e fora do
  lugar (chão escuro com faixas claras de borda dura, sem sombra embaixo do
  Cole, sombras soltas do que as projetava). A comparação do shadow map
  estava ao contrário, e os mapas eram lidos por uma cópia 1,25x larga
  demais. As sombras duplicadas em alguns chãos de dia provavelmente tinham
  a mesma causa; ainda não foi confirmado com janela.
- As sombras do sol perto de prédios podem parecer acompanhar o Cole em
  algumas ruas, no Mac. Ainda não foi reproduzido; uma gravação de tela curta
  ajuda. (Um defeito parecido no Android tinha outra causa e foi corrigido em
  2026-12-27.)
- Um travamento raro no carregamento da cidade: apareceu em 2 de 9
  execuções sem janela num Mac muito carregado, com e sem a correção das
  sombras da v0.2.12. Avise se acontecer com você.
- Na primeira vez que o jogo mostra um efeito novo, os shaders dele precisam
  ser montados, e isso trava o jogo. Agora os shaders novos de um frame são
  montados em paralelo em algumas threads auxiliares, e nada é desenhado sem
  eles (`PS3_SHADER_PARALLEL=0` volta à montagem de um por vez): em New
  Marais o pior frame desses caiu de ~340 ms para ~100 ms com o cache de
  shaders cheio e de ~3 s para ~1 s com ele vazio. Com janela as traduções
  ficam em cache, então cada uma é paga uma vez só; `PS3_SHADER_ASYNC=1`
  compila em segundo plano (alguns objetos aparecem um instante depois).
- Corrigido na v0.2.5: fachadas viradas para longe do sol (e as costas e os
  lados do Cole) ficavam pretas, e as sombras do sol faltavam no jogo todo. Os
  mapas de sombra do sol eram lidos de um buffer de cor vazio no mesmo
  endereço do buffer de profundidade, então tudo contava como no sol e o termo
  do sol, sem limite, ficava negativo do lado oposto. Os passes de occlusion
  volume (a sombra suave de contato), desligados enquanto eram suspeitos,
  voltaram a ser desenhados desde a v0.2.8.
- Windows e Linux ainda não são suportados. O Android é experimental e não
  tem APK publicado.
- Com menos de uns 3 GB livres no disco o jogo mostra um erro de "espaço
  insuficiente" no boot, que na janela aparece só como tela preta.

## Em andamento

O que está sendo feito agora (detalhes no [ROADMAP.pt-BR.md](ROADMAP.pt-BR.md)):

- **Jogar a história inteira:** ninguém passou ainda de 1%, então missões
  mais adiante podem quebrar; o `tools/play_capture.sh` grava o que um
  defeito de imagem precisa numa sessão com janela.
- **Sombras do sol duplicadas de dia:** provavelmente sumiram com a correção
  das sombras da v0.2.12; falta olhar com janela, de dia.
- **O travamento raro no carregamento da cidade** (veja Problemas
  conhecidos): até agora só num Mac muito carregado.
- **Sombras do sol que parecem acompanhar o Cole** nas ruas com prédios:
  ainda não reproduzidas.
- **Android a 30 fps estáveis** em 720p (hoje ~21,5-23 fps andando) e menos
  aquecimento no aparelho: veja [Android](#android-experimental).
- **MetalFX temporal, HDR (EDR) e TAA:** não começados; os temporais
  precisam de vetores de movimento.
- **Windows e Linux:** planejados.
- **Pull requests para o [ps3recomp](https://github.com/sp00nznet/ps3recomp):**
  74 PRs do Erik já foram aceitos, o último em 2026-11-21 (#785,
  `PS3_UPSCALE=metalfx`). Dois mais novos estão abertos (#854 e #859), mais a
  issue #546, uma proposta de resolução interna, pacotes de texturas e mais
  ajustes de cor no upstream.

## Montar a partir do código

O app faz tudo isso por você; à mão, pelo terminal:

### O que você precisa

- Mac com Apple Silicon (testado num M4 Pro, macOS 27).
- Uma cópia legítima do inFAMOUS 2 instalada no [RPCS3](https://rpcs3.net),
  **com a atualização 1.03** (`APP_VER 01.03`; o jogo base 01.00 não
  funciona), a licença (`.rap`) e o firmware do PS3 instalados nele.
- Xcode Command Line Tools e Homebrew:

```sh
brew install cmake ninja sdl2 glslang spirv-cross spirv-tools python@3.12
python3.12 -m venv .venv
```

### Como montar

```sh
git clone https://github.com/erikomis/infamous2-recomp.git
cd infamous2-recomp
tools/setup_toolkit.sh                        # toolkit em ./ps3recomp-fork
.venv/bin/pip install -r ps3recomp-fork/requirements.txt
```

Depois um comando faz o resto (descriptografar, traduzir, compilar) a partir
da sua cópia e da licença dela:

```sh
python3 infamous2-lle/tools/rebuild.py --game "<RPCS3>/dev_hdd0/game/NPUA80638" --rap <NPUA80638...rap>
```

`--dry-run` lista as etapas e confere antes cada pré-requisito. Por padrão o
EBOOT e o firmware são descriptografados com o RPCS3; sem o RPCS3, passe o seu
próprio arquivo de chaves (formato scetool) com `--keys ARQUIVO` e o firmware
como o `PS3UPDAT.PUP` da Sony com `--firmware PS3UPDAT.PUP`. Nenhuma chave vem
com este repositório. A receita manual está em
[`infamous2-lle/README.md`](infamous2-lle/README.md#rebuilding).

A tradução leva poucos minutos e a compilação ~80 s num M4 Pro.

## Jogar pelo terminal

```sh
cd infamous2-lle
./run.sh
```

Um controle (DualSense testado) funciona direto. Se ele for desligado e ligado
de novo no meio do jogo (um DualSense no Bluetooth que dormiu), ou conectado
depois, o jogo o reconhece sozinho, na mesma porta do PS3; não precisa
reiniciar. Teclado e mouse somam com ele:

| Tecla | PS3 |
| ----- | --- |
| W A S D | analógico esquerdo |
| I J K L ou mouse | analógico direito (câmera) |
| Setas | D-pad |
| Espaço | ✕ |
| Q / E / R | ○ / □ / △ |
| U / O | L1 / R1 |
| Y / P | L2 / R2 |
| G / H | L3 / R3 |
| Return / Tab | START / SELECT |
| Botão esquerdo / direito / do meio do mouse | R1 / R2 / L1 |

O mouse se ajusta com `PS3_MOUSE_SENS`, `PS3_MOUSE_INVERT_Y=1`,
`PS3_MOUSE_INVERT_X=1` e `PS3_MOUSE_DEADZONE`; `PS3_MOUSE=0` desliga. Um
clique no jogo captura o mouse (o cursor some e a câmera segue o mouse); Esc
ou Cmd solta, assim como trocar de app. `PS3_MOUSE_CAPTURE=0` volta para a
câmera sem captura.

Todas as associações acima podem ser trocadas num arquivo de controles: a
tela **Controles** do launcher grava esse arquivo, a aba **Controles** do menu
do jogo (F1, abaixo) também (a mudança vale na hora), ou escreva à mão em
`~/Library/Application Support/infamous2-recomp/input.toml` (`input.ini`
também serve; `PS3_INPUT_MAP=<arquivo>` escolhe outro, `PS3_INPUT_MAP=`
nenhum). O que o arquivo não cita fica como na tabela acima (os botões laterais do
mouse apertam L1, como o do meio), só que uma entrada que o arquivo associa
sai dos controles que ele não cita: `cross = "Q"` tira o Q do ○ (cite nos
dois para manter nos dois). Os nomes não diferenciam maiúsculas, e um nome
desconhecido aparece uma vez no log e é ignorado.

```toml
[keyboard]                  # controle do PS3 = teclas
cross    = "Space"
circle   = "F"
start    = "Return, KeypadEnter"   # várias teclas
l3       = "Shift"
r3       = ""                      # sem associação

[mouse_buttons]             # controle do PS3 = botões do mouse
r1   = "Left"
up   = "WheelUp"            # cada passo da roda é um aperto
down = "WheelDown"
l1   = "Button4"

[mouse]                     # as variáveis de ambiente acima valem mais que estes
camera      = true
sensitivity = 1.5
invert_x    = false
invert_y    = false
deadzone    = 30
capture     = true

[controller]                # controle do PS3 = entradas do controle (SDL)
cross  = "a"                # ✕ no DualSense, A no controle de Xbox
circle = "b"
select = "touchpad"
```

- Controles do PS3: `cross circle square triangle l1 r1 l2 r2 l3 r3 start
  select`, `up down left right` (D-pad), `ls_up ls_down ls_left ls_right` e
  `rs_up rs_down rs_left rs_right` (analógicos).
- Teclas, pela posição num teclado Mac americano: `A`-`Z`, `0`-`9`,
  `F1`-`F20`, `Space Return Tab Escape Backspace ForwardDelete Up Down Left
  Right Home End PageUp PageDown`, `Minus Equal LeftBracket RightBracket
  Backslash Semicolon Quote Comma Period Slash Grave Section`,
  `Keypad0`-`Keypad9 KeypadEnter KeypadPlus KeypadMinus KeypadMultiply
  KeypadDivide KeypadDecimal KeypadEquals KeypadClear`, `Shift RightShift
  Control RightControl Option RightOption`, ou um código de tecla
  (`0x00`-`0x7F`). Cmd não pode ser associado, e Esc solta o mouse capturado
  antes de chegar ao jogo.
- Botões do mouse: `Left Right Middle Button4`-`Button8 WheelUp WheelDown`.
- Controle (nomes do SDL): `a b x y back guide start leftstick rightstick
  leftshoulder rightshoulder lefttrigger righttrigger dpup dpdown dpleft
  dpright touchpad misc1 paddle1`-`paddle4`; nomes de PlayStation e Xbox
  também valem (`cross`, `options`, `share`, `l1`, `r2`, `lb`, `rt`, ...). Os
  analógicos físicos sempre movem os analógicos do PS3.

A janela muda de tamanho livremente e a imagem mantém o formato 16:9 (ou o
do `PS3_ASPECT`), com faixas pretas quando a janela tem outro formato.

| Atalho | O que faz |
| --- | --- |
| Cmd+F ou Option+Return | liga/desliga a tela cheia (sem bordas com `PS3_WINDOW_MODE=borderless`, a do macOS nos outros casos) |
| Cmd+Ctrl+F | liga/desliga a tela cheia do macOS |
| Esc / Cmd | solta o mouse |
| F1 (fn+F1 no teclado do Mac), Insert ou Cmd+, ; L3+R3 no controle | o menu dentro do jogo (abaixo) |
| Cmd+Q | sai do jogo na hora (como o **Sair do jogo** do menu, sem a pergunta) |

### Menu dentro do jogo

F1 (fn+F1 no teclado do Mac, onde F1 é a tecla de brilho), Insert (Help nos
teclados Mac antigos) ou Cmd+, abre e fecha o menu; no controle, aperte L3 e R3
(os dois analógicos) juntos. Esc ou ○ também fecha, L1/R1 trocam de aba, o
D-pad/analógico esquerdo e ✕ mexem nos controles, e o mouse clica. Com o menu
aberto o jogo não recebe comandos (controle, teclas e mouse ficam neutros e o
cursor é solto), mas continua rodando: pause antes com START se precisar. Um
clique de analógico sozinho continua chegando ao jogo como antes; com os dois
apertados, nenhum chega. `PS3_OVERLAY_PAD=0` desliga a combinação no controle,
`PS3_OVERLAY=0` o menu inteiro.

**Sair do jogo**, embaixo ao lado de Fechar, pergunta antes ("O progresso não
salvo desde o último salvamento automático será perdido"; o foco fica em
Cancelar, Esc ou ○ desistem). Sair faz o que o Sair do Jogo do console faz:
pede ao jogo que feche (`CELL_SYSUTIL_REQUEST_EXITGAME`) e, se ele não fechar
em 3 s, encerra por ele, nunca no meio da gravação de um save, com status de
saída 0, então o launcher (e o `--exit-with-game`, o atalho da Steam) vê um fim
normal. O progresso vale até o último salvamento automático, como no console.

| Aba | O que muda, na hora |
| --- | --- |
| Imagem | a gama própria (ou o brilho do próprio jogo), nitidez, FXAA ou SMAA, vibrance, contraste, claridade, a curva de tons, uma predefinição de cor ou LUT, vinheta, granulado, escala MetalFX, vsync, janela / tela cheia do macOS / sem bordas; a filtragem anisotrópica, a resolução interna e a proporção da tela valem no próximo início |
| Áudio | volume geral (os vídeos também) |
| Controles | jogar com controle + teclado/mouse, só o controle ou só teclado/mouse; os ícones dos botões nos avisos do jogo (automático, PlayStation, Xbox, teclado e mouse); vibração liga/desliga e força; câmera no mouse liga/desliga, sensibilidade e inversão vertical/horizontal; uma tabela com cada botão do PS3 e sua tecla, botão do mouse e botão do controle: clique numa célula (ou escolha com o controle e aperte ✕), aperte a nova entrada e ela vale na hora (Esc cancela, botão direito limpa, "Restaurar padrões"). O aperto vai para o menu, nunca para o jogo. As trocas são salvas na hora no mesmo `input.toml` que a tela Controles do launcher edita |
| Desempenho | um painel pequeno num canto que fica com o menu fechado: fps, tempo de quadro com gráfico, núcleos de CPU em uso e threads ocupadas (≥ 80% de um núcleo: aqui sobretudo as das SPUs), o tempo de codificação Metal do RSX e a espera pela GPU por quadro; canto, opacidade e gráfico são opções |
| Jogo | o idioma do jogo, a voz e o texto (menus e legendas), cada um entre os idiomas que a sua cópia traz, e quais estão em uso agora. O jogo carrega o idioma ao abrir, então valem quando ele reiniciar (o menu avisa) |

O que o menu muda é salvo quando ele fecha, em
`~/Library/Application Support/infamous2-recomp/overlay.ini` (o `run.sh`
aponta `PS3_OVERLAY_INI` para ele no jogo em janela; `PS3_OVERLAY_INI=` deixa as
mudanças só na sessão). O arquivo guarda só o que foi mudado no menu, em linhas
com os mesmos nomes e valores das variáveis (`PS3_SHARPEN=0.40`,
`PS3_AUDIO_VOLUME=70`, `PS3_OVERLAY_HUD=1`, ...). Precedência ao abrir:

1. uma variável definida quando o jogo abre vence (o terminal, ou o launcher,
   que passa só os ajustes que estão fora do padrão);
2. senão, a linha do menu no `overlay.ini`;
3. senão, o padrão embutido (e, para o mouse, o `[mouse]` do arquivo de
   controles).

O menu marca com um "env" laranja um ajuste cuja variável estava definida: a
mudança vale na hora, mas a variável vence de novo na próxima vez. Para o valor
do menu ficar, volte o ajuste do launcher ao padrão. Um aviso pequeno no canto
diz quando os ajustes foram salvos. Execuções headless nunca leem o arquivo e
não desenham nada; `PS3_OVERLAY_FORCE_OPEN=1` / `PS3_OVERLAY_HUD=1` desenham o
menu / o painel lá também, nos quadros que o `tools/capture.sh` guarda (um
interruptor de teste).

**Modo Jogo.** No macOS a compilação gera um app,
`build/Infamous2Recomp.app` (`build/Infamous2Recomp` é um link para o
executável dele, e o `run.sh` o abre direto, então as variáveis e o log
funcionam como antes). O Info.plist dele diz que é um jogo, e assim o macOS 14+
liga o Modo Jogo enquanto o jogo está em tela cheia e na frente: prioridade na
CPU e na GPU, metade da latência Bluetooth para controles e AirPods. A tela
cheia do macOS liga o Modo Jogo; a sem bordas pode não ligar. O jogo também
impede o macOS de colocá-lo em App Nap. `PS3_QOS=1` (experimental) põe as
threads de PPU, SPU e RSX na classe de QoS mais alta; nos testes não aumentou o
fps e coincidiu com travamentos.

| Variável | O que faz |
| --- | --- |
| `PS3_LANG=pt\|en\|es\|fr\|ru\|ja\|...` | o idioma do console (padrão `pt`: português do Brasil). Esta versão das Américas só escolhe os próprios arquivos para `pt` (brazilian), `es` (latino), `en` e `fr`, e joga todos os outros idiomas em inglês; o port então serve ele mesmo os arquivos desse idioma, então `ru`, `ja`, `de`, `it`, `nl`, `pl`, `tr`, `ko`, `zh-t`, `en-gb`, `pt-pt` (português de Portugal) e `es-es` (espanhol da Espanha) também funcionam (coreano, chinês e inglês do Reino Unido não têm dublagem: voz em inglês). Lido uma vez ao abrir |
| `PS3_VOICE_LANG=<nome>` | a dublagem em outro idioma: os diálogos e a faixa de voz dos filmes. `<nome>` é o nome do arquivo na sua cópia: `english`, `brazilian`, `portuguese`, `latino`, `spanish`, `french`, `german`, `italian`, `dutch`, `polish`, `russian`, `turkish`, `japanese`. Sem ela: a do idioma do jogo. Ex.: `PS3_LANG=pt PS3_VOICE_LANG=english` = voz em inglês, texto em português |
| `PS3_TEXT_LANG=<nome>` | menus, HUD e legendas em outro idioma (mudam juntos: a fonte com as letras vem com os menus); os nomes acima mais `british`, `korean`, `chinese`. Sem ela: o do idioma do jogo. O log mostra cada arquivo servido (`[lang] ...`) |
| `PS3_WINDOW_MODE=windowed\|fullscreen\|borderless` | como o jogo abre: em janela (padrão), na tela cheia do macOS (um Space só dele) ou em tela cheia sem bordas (cobre a tela no lugar, sem barra de menus nem Dock, troca de app na hora) |
| `PS3_WINDOW_SIZE=<l>x<a>` | o tamanho da janela em pontos, p. ex. `1920x1080` (padrão 1280x720, reduzido para caber na tela) |
| `PS3_WINDOW_ICON=game\|<arquivo>\|none` | o ícone no Dock: por padrão o `PS3_GAME/ICON0.PNG` da sua própria cópia (`game`; lido da sua cópia, nada é distribuído), ou o placeholder original do launcher (`infamous2-lle/window_icon.png`) quando a cópia não tem um ou o "Ícone da sua cópia" do launcher está desligado |
| `PS3_DISPLAY=<n>\|<nome>` | a tela em que o jogo abre, que a tela cheia e a sem bordas passam a cobrir: `1` é a da barra de menus, `2` a seguinte, ou o nome da tela como aparece nos Ajustes do Sistema (`DELL U2720Q`; sem diferenciar maiúsculas, ou só um pedaço). Padrão: a tela principal |
| `PS3_VSYNC=0` | apresenta os quadros sem esperar a atualização da tela (menos atraso, pode rasgar a imagem em tela cheia). O ritmo de 30 fps do jogo vem do próprio relógio de vblank e não muda |
| `PS3_ANISO=2\|4\|8\|16` | filtragem anisotrópica: chão e paredes vistos de lado ficam nítidos. Só mudam as texturas do jogo com mipmaps. Padrão desligada |
| `PS3_PATCHES="Skip Intro,Extended FOV"` | Patches da comunidade pelo nome, lidos do seu próprio `patches/patch.yml` do RPCS3 (`PS3_PATCH_YML` para outro arquivo) e aplicados quando o jogo abre; só vale o bloco cujo `PPU-<sha1>` bate com este EBOOT. No app: Jogo > Patches da comunidade |
| `PS3_LUT=<arquivo.png>` | Um LUT de cor no formato `LUT.png` do ReShade (1024x32 ou 4096x64), o seu próprio arquivo; `PS3_LUT_STRENGTH=0..1` mistura (padrão 1) |
| `PS3_VIGNETTE=0..1`, `PS3_GRAIN=0..1` | Cantos mais escuros; granulado. Padrão 0 (desligado) |
| `PS3_VIBRANCE=-1..1` | Vibrance: satura mais as cores apagadas (negativo deixa mais sóbrio). Padrão 0 (desligado) |
| `PS3_CONTRAST=0.5..1.5` | Contraste em torno do cinza médio. Padrão 1 (desligado) |
| `PS3_CLARITY=-1..1` | Claridade (contraste local): a luminância menos um desfoque largo dela, somada de volta puxando para os meios-tons, para as formas grandes se destacarem sem o chuvisco que a nitidez traz; negativo suaviza. Padrão 0 (desligado) |
| `PS3_SHADOWS`, `PS3_MIDTONES`, `PS3_HIGHLIGHTS=-1..1` | Uma curva de tons: cada um clareia (ou, negativo, escurece) o seu terço da faixa, sem mexer no preto nem no branco. Padrão 0 (desligado) |
| `PS3_LUT_PRESET=warm\|cool\|film\|vivid` | Um ajuste de cor embutido (escrito para este port, gerado como um LUT 32³) no lugar do arquivo `PS3_LUT`; `PS3_LUT_STRENGTH` dosa. Padrão desligado |
| `PS3_MODS=<pacote>,<pacote>` | Pacotes de texturas: pastas em `PS3_MODS_DIR` (`run.sh`: `~/Library/Application Support/infamous2-recomp/mods`) com PNGs nomeados pela chave da textura que trocam (`<16 dígitos hex>.png`, opcionalmente `_qualquercoisa` antes do `.png`); o primeiro pacote vence. Qualquer tamanho (um PNG de resolução maior ganha a sua própria cadeia de mipmaps); o sampler e o remapeamento de canais do original continuam. Só texturas de cor (RGBA8 e DXT); uma que o jogo lê em texels precisa manter o tamanho. No app: Jogo > Pacotes de texturas. Padrão nenhum |
| `PS3_MODS_DUMP=<pasta>` | Grava cada textura de cor que o jogo envia, uma vez cada, como `<pasta>/<chave>.png` (o nome que um pacote usa), com uma linha em `<pasta>/textures.txt` (chave, tamanho, formato, endereço): extraia, edite, ponha num pacote |
| `PS3_AA=fxaa` / `smaa` | Antisserrilhamento na imagem de 1280x720 do jogo, antes de qualquer ampliação: FXAA (o mais leve, um pouco suave) ou SMAA 1x (textos e texturas mais nítidos). Padrão desligado |
| `PS3_SHARPEN=<0..1>` | nitidez adaptativa ao contraste (estilo AMD CAS) na resolução de saída; 0 (padrão) desliga |
| `PS3_RES_SCALE=1.5\|2\|3` | Resolução interna: os render targets do jogo em 1,5x (1080p), 2x (1440p) ou 3x (4K) de 1280x720; 3D, efeitos, HUD e textos ficam mais nítidos. Aceita de 1 a 4 (ou `1080p`, `1440p`, `4k`); sem valor ou 1 é o caminho antigo. O que o código do PS3 lê de volta continua em 720p. Vale ao reiniciar (menu do jogo: Imagem > Resolução interna; launcher: Gráficos > Tela). Custo, New Marais headless: 43 fps em 1x, 36 em 1,5x, 32 em 2x, 16 em 3x. `auto` (no `main` desde 2026-12-11, ainda fora de release; launcher: Gráficos > Resolução interna > "Automática (a da tela)") escolhe o maior passo de um quarto cuja imagem ainda cabe na tela em tela cheia, ou na janela: uma tela de 1440p fica com 2x, mostrada 1:1 |
| `PS3_DRAW_DISTANCE=<0.9..4>` | Objetos desenhados até essa vez mais longe (1 = a distância do PS3, o padrão no Mac; o Android usa 0,9, o mínimo permitido). O trabalho das SPUs cresce com o quadrado da distância. No `main` desde 2026-12-21, ainda fora de release |
| `PS3_ASPECT=21:9\|32:9` | Ultrawide: as câmeras veem mais dos lados com a mesma visão vertical (hor+), a imagem é desenhada mais larga e preenche uma tela 21:9 (ou 32:9) sem faixas; o HUD fica em 16:9 no meio, e menus, quadrinhos e vídeos ganham faixas pretas ao lado. Sem valor (ou `16:9`) é o caminho antigo. Vale ao reiniciar (menu do jogo: Imagem > Proporção da tela; launcher: Gráficos > Tela). Combina com `PS3_RES_SCALE`. Custo, New Marais headless: 21:9 dentro do ruído do 16:9 (~37 fps nos dois), 32:9 ~33 fps |
| `PS3_MESH_TRIM=1\|0` | O culling de triângulos do Edge geometry nas SPUs ("mesh trimming"). Sem valor: desligado enquanto `PS3_RES_SCALE` ou `PS3_ASPECT` escala a imagem, ligado em 1x como no PS3. Ele descarta todo triângulo pequeno demais para cobrir um pixel da grade 1280x720 do PS3, então numa resolução interna maior as malhas densas (rosto, orelhas e mãos do Cole) saíam cheias de buracos; o patch "Disable Mesh Trimming" do RPCS3 faz o mesmo que o valor padrão faz quando escalado. `1` sempre corta (a imagem antiga), `0` nunca. Precisa de um rebuild da tradução do jogo (o rebuild de release faz) |
| `PS3_UPSCALE=metalfx` | ampliação espacial MetalFX de 1280x720 para o tamanho em pixels da janela (macOS 13+), em vez de só esticar a imagem. Onde não houver MetalFX, volta ao caminho normal com uma linha no log. Padrão desligada |
| `PS3_DOWNSCALE=0` | Supersampling, ligado por padrão. Quando o `PS3_RES_SCALE` desenha uma imagem maior que os pixels da janela (ajustados ao formato dela), cada quadro é reduzido ao tamanho da janela com um filtro Lanczos (MetalPerformanceShaders), depois do FXAA/SMAA e antes da nitidez, do gama e do menu F1, então todo pixel desenhado conta. Sem isso a layer da janela encolhe a imagem maior por amostragem bilinear: numa redução maior que 2x ela pula pixels desenhados (em 3x, 4K numa janela com os pixels de 720p, usa um de cada nove, e linhas finas viram tracinhos); em 1,5x (4K numa janela de 1440p) ela já fica perto de uma média e o Lanczos principalmente mantém a imagem um pouco mais nítida. Onde vale: na janela padrão de 1280x720 pontos de um MacBook Retina (2560x1440 pixels) a partir de `PS3_RES_SCALE=2.5` (2x ali é 1:1, 1,5x é ampliado), o mesmo em tela cheia (3024x1701 numa tela de 14 polegadas); numa tela sem Retina a partir de 1,5x; uma janela menor baixa esse limite. `0` (ou `off`) é o caminho antigo; em 1x, ou com uma janela pelo menos do tamanho da imagem, nada muda. Onde não houver MPS, volta ao caminho antigo com uma linha no log. Custa cerca de 1 ms de GPU por quadro em 4K para 1440p |
| `PS3_FRAMEGEN=1` | Geração de quadros com a interpolação de quadros do MetalFX (macOS 26+): um quadro gerado entre cada dois que o jogo renderiza, cerca do dobro da taxa exibida numa tela de 120 Hz, ao custo de aproximadamente meio quadro de latência. O movimento vem do buffer de profundidade e da câmera do jogo; o HUD não é interpolado. Precisa do passe de luz na GPU (o padrão). Volta à apresentação normal, com uma linha no log, onde não puder rodar. Experimental, desligado por padrão |
| `PS3_AUDIO_VOLUME=<0..100>` | volume geral (padrão 100). Aplicado ao que o Mac toca (o som dos filmes também: é tudo uma mixagem só), numa curva que soa uniforme: 50 é cerca de −12 dB. Ao vivo pelo menu do jogo e pelo `PS3_TOGGLE_FILE` |
| `PS3_AUDIO_DEVICE=<nome>` | a saída de áudio, pelo nome nos ajustes de Som (sem diferenciar maiúsculas, ou só um pedaço: `AirPods`); não encontrada ou sem valor, a padrão do sistema (que o jogo acompanha quando muda) |
| `PS3_RUMBLE=0` | sem vibração no controle. Ligada por padrão: a vibração do jogo chega a controles DualSense, DualShock 4 e Xbox pelo SDL |
| `PS3_RUMBLE_STRENGTH=<0..200>` | intensidade da vibração em porcentagem (padrão 100); acima de 100 reforça as vibrações fracas, limitado ao máximo dos motores. `PS3_RUMBLE_LOG=1` mostra cada pedido que o jogo faz |
| `PS3_HEARTBEAT=0` | sem batimento no controle com pouca vida. Ligado por padrão: enquanto o Cole está abaixo de 35% da vida os motores batem um "tum-tum" (a segunda batida mais fraca), 70 batidas por minuto em 35% subindo até 140 e ficando mais forte conforme a vida acaba, somado à vibração do próprio jogo; a barra de luz do DualSense / DualShock 4 pulsa em vermelho junto. Para na hora quando ele se recupera, morre ou quando entra uma cena ou um menu. O jogo em si só deixa a imagem cinza e toca o som. `PS3_HEARTBEAT_AT=<5..90>` define a porcentagem de vida abaixo da qual começa, `PS3_HEARTBEAT_STRENGTH=<0..200>` a força da batida em porcentagem; a intensidade da vibração vale por cima e `PS3_RUMBLE=0` também o silencia. `PS3_HEARTBEAT_LOG=1` mostra a vida do Cole quando muda e cada batida. Launcher: Controles > Vibração > Batimento com pouca vida. |
| `PS3_PAD_ADAPTIVE=0` | desliga os gatilhos adaptáveis do DualSense (ligados por padrão): o R2, a granada, dá um clique de gatilho de arma e conta como apertado no clique; o L2 tem uma resistência leve; com o R2 apertado e a vibração do jogo ligada, o R2 vibra junto. Os efeitos seguem os gatilhos físicos. `PS3_PAD_FIRE_AT=<10..90>` muda o ponto em que o R2 conta como apertado (porcentagem do curso, padrão 50). Launcher: Controles > Vibração > Gatilhos adaptáveis do DualSense. |
| `PS3_PAD_LIGHT=<RRGGBB>\|off`, `PS3_PAD_LIGHT_HIT=0` | a barra de luz do DualSense / DualShock 4: o azul elétrico do Cole (`1e78ff`) por padrão, outra cor ou `off`; ela fica vermelha com a vibração do jogo (golpes, explosões), `PS3_PAD_LIGHT_HIT=0` deixa a cor fixa. As luzes de jogador mostram a porta do controle. O Steam com o Steam Input ligado toma conta do DualSense e a barra de luz e os gatilhos adaptáveis ficam desligados: feche o Steam ou desligue o suporte a controles PlayStation nele (o log avisa quando o Steam está aberto). Launcher: Controles > Vibração > Barra de luz. |
| `PS3_PAD_GYRO=<0..400>`, `PS3_PAD_GYRO_MODE=always`, `PS3_PAD_GYRO_INVERT_Y=1`, `PS3_PAD_GYRO_DZ=<0..0.5>` | mira por giroscópio em porcentagem (desligada por padrão; 100 = o analógico direito inteiro a cerca de 115 graus por segundo): girar e inclinar o DualSense / DualShock 4 soma ao analógico direito enquanto o botão de mirar (L1, ou o que o mapa de controles liga a ele) está apertado, ou sempre; `INVERT_Y` inverte o vertical, `DZ` é o empurrão para passar da zona morta do analógico do jogo (0,10). Launcher: Controles > Vibração > Mira por giroscópio. |
| `PS3_INPUT_MODE=both\|controller\|keyboard` | com o que se joga: tudo (padrão), só o controle (teclas e mouse não fazem nada no jogo) ou só teclado e mouse (o controle ainda abre o menu com L3+R3). O menu do jogo troca na hora |
| `PS3_BUTTON_ICONS=auto\|playstation\|xbox\|keyboard` | os símbolos dos botões nos avisos do jogo ("Pressione ✕ para continuar", as dicas do HUD). `auto` (padrão) segue o último aparelho usado: um controle Xbox (360/One/Series, e os que o SDL não chama de PlayStation nem de Nintendo) mostra A/B/X/Y, LB/RB/LT/RT, View/Menu e LS/RS; um DualShock/DualSense (e, por enquanto, um controle de Switch) os símbolos originais; o teclado e mouse as teclas e botões do mouse do `input.toml`. Troca no instante em que você pega o outro aparelho. Os símbolos são desenhados pelo port (formas simples, nenhuma arte copiada) no atlas de avisos do jogo quando ele é enviado à GPU; os arquivos do jogo não mudam. O menu do jogo (Controles) e o `PS3_TOGGLE_FILE` trocam na hora |

Saves e troféus ficam em `~/Library/Application Support/infamous2-recomp/gamedata`
(Linux: `~/.local/share/infamous2-recomp`), não importa de qual pasta o jogo é aberto;
o primeiro `./run.sh` com janela copia para lá um `infamous2-lle/gamedata` antigo.
`PS3_GAMEDATA_ROOT=<dir>` escolhe outro lugar.

Opções úteis:

| Variável | O que faz |
| --- | --- |
| `PS3RECOMP_ENG_GPU_SSAO=` (vazio) | devolve o job de SSAO para os SPUs (na GPU por padrão desde 2026-10-17: ~21 → 26–28 fps andando) |
| `PS3RECOMP_ENG_GPU_LIGHT=` (vazio) | devolve a iluminação para os SPUs (mais lento; por padrão ela roda na GPU) |
| `PS3_DISPLAY_GAMMA=<0.8..1.2>` | força o gamma da saída de vídeo; por padrão vale o brilho escolhido nas opções do jogo, como no console |
| `PS3RECOMP_ENG_USER_CLIP=0` | ignora os planos de clip do usuário do RSX (ligados por padrão desde 2026-10-22: o reflexo planar da água corta no plano da água) |
| `PS3RECOMP_ENG_DEPTH_EXPORT=0` | ignora a profundidade escrita pelo fragment program (ligada por padrão desde 2026-10-22: a profundidade reduzida que as partículas suaves testam) |
| `PS3RECOMP_ENG_FBFETCH=0` | os decalques do G-buffer voltam a ler o pixel de baixo por cópias em vez do framebuffer fetch do Metal (ligado por padrão desde a v0.2.11: rostos certos em 1080p ou mais, tempo de GPU em 1080p de 19 → 9 ms por quadro) |
| `PS3RECOMP_ENG_DEPTH_BOUNDS=0` | ignora o teste de depth bounds do RSX (emulado no shader por padrão desde a v0.2.11: as cascatas de sombra do sol e os volumes de luz e de oclusão); também ao vivo |
| `PS3RECOMP_ENG_SHADOW_CMP=0`, `PS3RECOMP_ENG_ZTEX_CROP=0` | a comparação antiga do shadow map / a leitura antiga, esticada, do shadow map (os dois corrigidos na v0.2.12: sombras do sol como no PS3); ao vivo |
| `PS3RECOMP_ENG_POLY_OFFSET=0` | o draw antigo, sem o polygon offset (os objetos que projetam sombra no jogo usam um; respeitado desde a v0.2.13, sem ele voltam as faixas de acne azul em paredes e frisos da v0.2.12); ao vivo |
| `PS3RECOMP_ENG_DEPTH_CLAMP=0` | os objetos que projetam sombra do sol voltam a ser cortados nos planos near/far em vez de terem a profundidade limitada, como o jogo pede (desde a v0.2.14: as sombras de prédios não somem mais de perto); ao vivo |
| `PS3RECOMP_ENG_VCACHE_PRUNE=1` | a limpeza do cache de vértices da v0.2.13 (desde a v0.2.14 ele descarta primeiro o que só foi usado num quadro, e não recomeça do zero nas ruas movimentadas) |
| `PS3RECOMP_ENG_SHADE_BACKFACE=0` | as superfícies do cenário viradas para longe do sol voltam a ler o shadow map em vez de contarem como na sombra (desde a v0.2.16: fim das grades de pontos azuis em paredes, postes e caixotes ao entardecer); ao vivo |

`tools/play_dump.sh <nome>` abre o jogo na janela e, a cada Enter no terminal,
salva aquele frame (render targets, shaders, log de passes) em `out/<nome>/`:
o jeito mais rápido de reportar um defeito de imagem.

Para testes sem janela: `tools/capture.sh <nome> <segundos>` salva um PNG do
frame a cada 10 s, `PAD_SCRIPT="95:0x4000"` aperta ✕ aos 95 s
(`760:0x0400:400` segura L1 por 400 s) e `PAD_STICK="lx,ly,rx,ry,de,até;..."`
segura os analógicos num intervalo (0–255, 128 = centro). Foi assim que o
tutorial foi jogado: ✕ aos 95 e 110 s para o menu, o analógico direito em
cada direção por 10 s a partir dos 470 s, depois o esquerdo, o esquerdo
para a frente a partir dos 640 s ("Head towards the disturbance") e L1
segurado com toques de R1 (`0x0800`) no portão do píer ("Hold L1 to aim").
`tools/play_prologue.sh [nome] [segundos]` faz tudo isso num comando só.

Trocar opções com o jogo rodando: `PS3_TOGGLE_FILE=<arquivo>` indica um
arquivo de texto que o jogo relê a cada 250 ms quando ele muda, um
`NOME=valor` por linha (`#` começa um comentário), sendo NOME a variável de
ambiente. Uma linha sobrepõe a variável, uma linha apagada volta a ela, e cada
mudança aparece no log como `[toggle] NOME antigo -> novo`. Ao vivo:
`PS3RECOMP_ENG_VCACHE`, `PS3RECOMP_ENG_TEXHASH_FULL`, `PS3RECOMP_ENG_SKIP_FP`
(a lista inteira), `PS3_SPU_FASTJOB`, `PS3_SPU_STUB_MICRO`,
`PS3_SPU_STACK_HINT`, `PS3_SPU_DRAIN_INLINE` (a checagem de lançamento inline
do dreno), `PS3_DISPLAY_GAMMA`, `PS3_SHARPEN`, `PS3_AA`, `PS3_ANISO`,
`PS3RECOMP_METAL_FPS`, `PS3_BUTTON_ICONS` e `PS3_QUIT=1` (sai do jogo como o Sair do
jogo do menu: uma execução por script termina com status 0); o resto (entre elas as passadas de luz/SSAO na GPU)
continua lido uma vez na partida. Sem a variável nada muda.
`tools/ab_live.sh <nome> <OPÇÃO> [B] [A]` usa isso para um A/B de fps dentro
de uma só execução sem janela: alterna a opção a cada 20 s a partir dos 200 s
da receita de New Marais, e `tools/ftrace_report.py --phases` mostra os tempos
de frame de cada valor; assim os dois lados veem a mesma cena no mesmo
momento, em vez de duas execuções que se afastam uma da outra.

## Correções feitas aqui

No toolkit (em `infamous2-lle/patches/`, aplicadas pelo `setup_toolkit.sh`):

- **Lifter:** jump tables perdidas atrás de um epílogo com tail-call.
- **cellGcm:** o FIFO pulava comandos quando o jogo "estacionava" a GPU antes de religar o bloco; o menu congelava.
- **SPU:** o interpretador não voltava ao código traduzido dentro dos módulos de job WWS; o menu rodava a ~0,4 fps.
- **Fragment shaders:** os opcodes de pack/unpack do NV40 (PK4UB, UP4UB, PKG, UPG e os irmãos de 16 bits) não existiam no decompilador e eram pulados; o jogo os usa como conversão sRGB↔linear nos materiais de personagem, e sem eles o couro cabeludo do Cole saía verde e a pele com tons errados. Implementados seguindo o RPCS3.
- **Brilho:** a imagem saía escura e lamacenta, com personagens quase pretos em contraluz. O jogo pede ao RSX a conversão linear→sRGB ao escrever o framebuffer e a decodificação sRGB→linear ao ler texturas, e o motor ignorava as duas; portados os PRs #304 e #305 do upstream.
- **Devolvidas ao upstream:** seis destas correções entraram no ps3recomp
  v0.15.0 (#311–#316), e o README do ps3recomp cita este port na seção
  "In the community".
- **Upstream:** PRs abertos aplicados — #297, #275, #274, #278, #293, #303; #266, #302, #304 e #305 portados à mão (créditos em [CREDITS.pt-BR.md](CREDITS.pt-BR.md)).
- **Adotadas do upstream (2026-10-18, na v0.2.0):** #358 (origem da fonte do NV3089 em ponto fixo 12.4), #340, #326, #349, #360, #366 e o limite de log que dava a volta, da issue #364.

No port: extrator dos 27 módulos de job embutidos no EBOOT, registro do
policy module `Wws_Job`, PARAM.SFO no boot e scripts de execução e captura.

## Estrutura

| Pasta | O que é |
| ----- | ------- |
| [`infamous2-lle/`](infamous2-lle/README.md) | **Port atual.** Fork do inFAMOUS 1 + firmware em LLE. |
| [`infamous2/`](infamous2/README.md) | Primeira tentativa, contra o ps3recomp upstream v0.14.0 com SPURS em HLE. Para antes do primeiro frame; fica como referência. Suas pastas locais `game/`, `fw/` e `vfs/` também são usadas pelo port atual. |
| [`launcher/`](launcher/README.md) | O app de desktop (Tauri): instalar, recompilar, jogar, ajustes, saves. |
| [`infamous2-lle/android/`](infamous2-lle/android/) | A versão experimental para Android: scripts de build e de empacotamento, a parte Java do app e os controles na tela. Notas em [`infamous2-lle/notes/android/`](infamous2-lle/notes/android/README.md). |
| `tools/setup_toolkit.sh` | Clona o fork no commit usado e aplica os patches deste repositório. |
| `docs/screenshots/` | A galeria do topo desta página. |

## Licença

Código deste repositório: MIT ([LICENSE](LICENSE)). O toolkit e o fork são
MIT dos seus autores. inFAMOUS 2 © Sony Computer Entertainment America LLC,
desenvolvido pela Sucker Punch Productions; projeto sem afiliação com a Sony.
