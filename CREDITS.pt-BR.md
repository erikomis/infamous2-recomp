# Créditos

🌐 [English](CREDITS.md) · **Português (BR)**

Este port só existe por causa do trabalho abaixo. Obrigado a todos.

## Toolkit e base

- **[ps3recomp](https://github.com/sp00nznet/ps3recomp)** — Ned Heller
  ([@sp00nznet](https://github.com/sp00nznet)) e
  [contribuidores](https://github.com/sp00nznet/ps3recomp/blob/master/CONTRIBUTORS.md).
  Runtime, HLE, lifters PPU/SPU e o template de projeto (`main.cpp`,
  `stubs.cpp`, `CMakeLists.txt` e `config.toml` dos ports partem dele). MIT.
- **Fork do inFAMOUS 1 — [NoahBPeterson/ps3recomp](https://github.com/NoahBPeterson/ps3recomp)**
  ([@NoahBPeterson](https://github.com/NoahBPeterson)), branch
  `infamous/rebase-v0.13.0`, upstream
  [PR #213](https://github.com/sp00nznet/ps3recomp/pull/213). O port atual
  (`infamous2-lle/`) roda sobre esse fork: boot com o firmware em LLE
  (liblv2, libsysmodule, libsre), as correções de PPU/SPU/lv2 e as suítes de
  conformidade que fizeram o inFAMOUS 1 rodar no macOS. Sem esse trabalho o
  inFAMOUS 2 não teria passado do primeiro frame.

## Pull requests do upstream aplicados

Diffs originais em `infamous2-lle/patches/upstream-prs/`.

- [@undecuple](https://github.com/undecuple) —
  [#297](https://github.com/sp00nznet/ps3recomp/pull/297) (lifter: `sc` não encerra função),
  [#275](https://github.com/sp00nznet/ps3recomp/pull/275) (flip no FIFO),
  [#274](https://github.com/sp00nznet/ps3recomp/pull/274) (klicensee do EDAT),
  [#278](https://github.com/sp00nznet/ps3recomp/pull/278) (escrita predicada no fragment program),
  [#268](https://github.com/sp00nznet/ps3recomp/pull/268) (`lqa`/`stqa` no micro-interpretador; já estava no fork).
- [@tekulvw](https://github.com/tekulvw) —
  [#266](https://github.com/sp00nznet/ps3recomp/pull/266) (retomar código SPU traduzido após o interpretador),
  [#302](https://github.com/sp00nznet/ps3recomp/pull/302) (comparação de profundidade / sombras),
  [#304](https://github.com/sp00nznet/ps3recomp/pull/304) (sRGB na escrita do framebuffer),
  [#305](https://github.com/sp00nznet/ps3recomp/pull/305) (gamma de textura por canal),
  [#293](https://github.com/sp00nznet/ps3recomp/pull/293) (clears no Metal),
  [#303](https://github.com/sp00nznet/ps3recomp/pull/303) (clamp das cores de entrada).

## Ports usados como referência

- [sp00nznet/tornado](https://github.com/sp00nznet/tornado) — receita de
  captura e tradução dos jobs SPURS do Wwise (`tools/lift_spu_jobs.sh`).
- [sp00nznet/youdontknowjack](https://github.com/sp00nznet/youdontknowjack) —
  padrão de carga da libsre traduzida (`infamous2/prx_init.cpp`).
- O caminho de módulos de job WWS do LittleBigPlanet no toolkit
  (`tools/lift_jobmods.py`), usado aqui para os 27 módulos do inFAMOUS 2.

## Código de outros ports

- [s7oth/new-marais-recomp-android](https://github.com/s7oth/new-marais-recomp-android)
  e [ThiagoFraga761/infamous2-pc](https://github.com/ThiagoFraga761/infamous2-pc) (MIT):
  o job que monta as listas de render em C nativo (`infamous2-lle/spu_native_j204.c`, a partir de
  `natives/spu/job204_native.c`, que segue o `work/port/ec5f_native.c` do infamous2-pc).
  Só a cola com o toolkit é nossa (`inf2_native_compat.h`, `spu_native_hook.c`).
- [SamiEnazi/infamous2-port](https://github.com/SamiEnazi/infamous2-port) (MIT, Copyright (c) 2026 Sami Enazi):
  o percorredor da árvore de culling do job de visibilidade em C nativo (`infamous2-lle/spu_native_j210.c`, a
  partir de `natives/spu/job210_native.c`; o aviso MIT dele está no arquivo). Nosso: o caminho de float em código
  de região, os tipos de registro 10/13/14, o endurecimento, a checagem ao vivo e `infamous2-lle/tests/j210`.
- [ThiagoFraga761/infamous2-pc](https://github.com/ThiagoFraga761/infamous2-pc) (MIT): a descompressão de
  vértices (0x4448), a compressão no formato de saída 1 (0x99E8) e a descompressão de índices (0xC7B8) do job de
  geometria Edge em AArch64 NEON (`infamous2-lle/spu_native_edge.c`, adaptado de `work/port/edge_kernels_native.c`).
  Nosso: o port para NEON, o endurecimento dos limites, a comparação ao vivo (`PS3_SPU_NATIVE_EDGE=2`) e
  `infamous2-lle/tests/edge_native`.
- [s7oth/new-marais-recomp-android](https://github.com/s7oth/new-marais-recomp-android) (MIT) e
  [SamiEnazi/infamous2-port](https://github.com/SamiEnazi/infamous2-port) (MIT): a mistura de poses do
  job de animação (0x16320) em C nativo (`infamous2-lle/spu_native_j218.c`): a fórmula do
  `natives/spu/job218_native.c` do new-marais, translação e escala por osso como estão na memória do
  `natives/spu/native_218.c` do SamiEnazi. Nosso: a forma NEON com as primitivas das regiões, o endurecimento e a checagem ao vivo.

## Ferramentas

- [ZeroFG](https://github.com/ZeroFGLabs/ZeroFG) — geração de quadros para
  GPUs de celular, copyright 2026 hy300leosquizz e os contribuidores do
  ZeroFG. Versão 1.3.0 (commit ae5de97), copiada sem alterações em
  `third_party/zerofg` do toolkit e usada sob Apache-2.0 (o ZeroFG é
  Apache-2.0 OR GPL-2.0-or-later). Opcional em tempo de execução
  (`PS3_FRAMEGEN`).
- [RPCS3](https://github.com/RPCS3/rpcs3) — descriptografia do EBOOT e do
  firmware do próprio jogador (`rpcs3 --decrypt`), e referência de
  comportamento do toolkit. O `Loader/PUP.cpp` e o `Crypto/unself.cpp`
  (SCEDecrypter) dele foram lidos, não copiados, para o formato do PUP e dos
  pacotes do firmware em `tools/pup_extract.py`, junto com a
  [PS3 Developer Wiki](https://www.psdevwiki.com/ps3/).
- [sp00nznet/twistedmetal](https://github.com/sp00nznet/twistedmetal) —
  `tools/decrypt_self.py` (MIT), a base do `tools/decrypt_self.py` do port
  (descriptografia sem o RPCS3, NPDRM com o `.rap` do jogador).
- [SDL2](https://www.libsdl.org/), [glslang](https://github.com/KhronosGroup/glslang),
  [SPIRV-Cross](https://github.com/KhronosGroup/SPIRV-Cross),
  [SPIRV-Tools](https://github.com/KhronosGroup/SPIRV-Tools),
  [Capstone](https://www.capstone-engine.org/), CMake, Ninja.

## Jogo

inFAMOUS 2 © 2011 Sony Computer Entertainment America LLC, desenvolvido pela
Sucker Punch Productions. Este projeto não é afiliado nem endossado pela Sony
ou pela Sucker Punch, e não contém nenhum dado do jogo ou do firmware. Para
usar, é preciso ter uma cópia legítima do jogo e um PS3/firmware próprios.
