# Qlip

Gravador de tela e de clipes instantâneos para Windows 10/11, nativo (C++20, Win32), focado em ficar leve
enquanto um jogo roda. Alternativa minimalista ao OBS e ao ShadowPlay. Open source (MIT).

**Site:** https://qlipapp.pqueirozdev.com.br · **Download:** [última versão](https://github.com/PQueirozDev/Qlip/releases/latest)
(`Qlip-Setup.exe`, instalador sem pedir administrador, ou `Qlip-win64.zip`, portátil: extraia e abra o `Qlip.exe`).

## Funcionalidades

- **Gravação contínua** (F9): tela inteira (qualquer monitor, escolhido nas configurações) ou só o jogo
  (janela em primeiro plano).
  H.264 pelo encoder de hardware da placa (NVENC, AMF ou Media Foundation) ou pela CPU, saída com FPS constante (30/60/120), resolução original, 1080p ou 720p, 4 níveis de qualidade.
- **Replay instantâneo** (F10 liga/desliga, F8 salva): mantém os últimos 15/30/60/120 s em memória como pacotes
  já codificados (nunca frames brutos) e salva o clipe em MP4, começando em keyframe. Roda junto com a gravação;
  com as mesmas configurações de vídeo e áudio, os dois usam uma única captura e uma única sessão do encoder.
- **Áudio**: som do sistema (WASAPI loopback) e microfone (padrão do Windows ou um escolhido), cada um com volume
  próprio, mixados em AAC e sincronizados com o vídeo pelo mesmo relógio (QPC). Cada fonte é gravada como um fluxo
  contínuo; o relógio só corrige a deriva do dispositivo (1 amostra por vez). Se o dispositivo for desconectado
  ou o padrão do Windows mudar, a captura reconecta sozinha; o intervalo sem dispositivo vira silêncio.
- **Painel no jogo** (Alt+P): a interface do Qlip. O app não tem janela: fica na bandeja, e o painel abre por
  cima do jogo, como o Alt+Z do app da NVIDIA, com replay, salvar clipe, gravar, biblioteca e configurações.
  Escurece só o monitor do jogo, devolve o foco ao fechar (Esc ou Alt+P) e não aparece nas gravações nem nos clipes.
  Abrir o Qlip pelo atalho ou clicar no ícone da bandeja também abre o painel; iniciando com o Windows, ele abre em
  silêncio. Funciona com jogos em janela ou tela cheia sem borda.
- **Avisos** (cada um pode ser desligado nas configurações):
  - no canto da tela ("Replay ligado", "Clipe salvo" com o nome do arquivo), por cima do jogo e fora das gravações;
  - um som curto para cada ação (replay ligado/desligado, clipe salvo, gravar/parar, erro), útil em tela cheia
    exclusiva, onde o aviso do canto não aparece;
  - notificação do Windows ao salvar um clipe ou uma gravação: fica na central de notificações, e clicar nela mostra
    o arquivo na pasta.

  Falhas (gravação interrompida, replay que não liga, atalho em uso) sempre aparecem, como aviso e notificação, em vez
  de caixas de mensagem que tiravam o foco do jogo.
- **Atualizações**: ao abrir, o Qlip consulta a última versão publicada no GitHub e, se houver uma nova, mostra uma
  janela com as novidades e as opções "Atualizar agora", "Depois" e "Pular esta versão". "Atualizar agora" baixa o
  `Qlip-Setup.exe` da release, confere o SHA-256 publicado pelo GitHub, fecha o Qlip, instala em silêncio e o abre de
  novo. Com um jogo em tela cheia na frente, em vez da janela vem uma notificação (clicar nela abre a janela). A
  consulta se repete a cada 6 h e também pode ser feita em "Procurar atualizações" no menu da bandeja. Na versão
  portátil, o botão abre a página da release. Pode ser desligado em "Procurar atualizações" nas configurações; o app
  só fala com o GitHub e não envia nenhum dado seu.
- **Biblioteca**: lista gravações e clipes (duração, tamanho, data); abrir, mostrar na pasta, excluir (para a lixeira).
- **Configurações**: pastas, FPS e qualidade separados para gravação e clipe (escolhidos em listas suspensas),
  atalhos personalizáveis com Ctrl/Alt/Shift,
  inicialização com o Windows. Salvas em `%APPDATA%\Qlip\settings.json`.
- **Recuperação**: a gravação é escrita em MP4 fragmentado temporário; se o app cair, o arquivo é recuperado na
  próxima abertura (perde-se no máximo o último fragmento, ~1 s).

Gravações vão para `Vídeos\Qlip`; clipes, para `Vídeos\Qlip\Clipes`. Log em `%APPDATA%\Qlip\logs\qlip.log`.

## Requisitos

- Windows 10 2004+ ou Windows 11 (Windows Graphics Capture).
- Qualquer PC: o Qlip testa os encoders H.264 nesta ordem e usa o primeiro que funciona:
  1. NVENC (placas NVIDIA, driver 531+). Testado na RTX 2060.
  2. AMF (placas AMD).
  3. Media Foundation por hardware (Intel e outras placas com encoder de vídeo).
  4. Media Foundation por software (encoder H.264 do Windows, na CPU): PC sem placa de vídeo.
     Sem processador de vídeo do D3D11, a conversão de cor e a escala também vão para a CPU.
  O encoder escolhido fica no log. `QLIP_ENCODER=nvenc|amf|mf|mfsw` força um deles (para testes).

## Compilar

Requer Visual Studio 2022 Build Tools (C++ desktop), CMake 3.24+ e PowerShell 7. Para compilar o FFmpeg mínimo:
Git Bash, MinGW-w64 (ex.: `winget install BrechtSanders.WinLibs.POSIX.UCRT`, que já traz `nasm` e `mingw32-make`).

```
bash scripts/build-ffmpeg.sh
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

O primeiro comando baixa o código do FFmpeg e compila uma build **LGPL shared mínima** em `third_party/ffmpeg`
(que não fica no repositório): só os encoders `h264_nvenc`, `h264_amf` e `h264_mf` (com entrada D3D11), o AAC, o muxer MP4 e os demuxers
MP4/Matroska. São 3 DLLs com ~3 MB no total, contra ~120 MB da build completa. Leva alguns minutos.
Alternativa sem MinGW: `pwsh scripts/fetch-ffmpeg.ps1` baixa a build completa pronta (funciona igual, só pesa mais;
o script de distribuição recusa essa build).

O executável fica em `build\Release\Qlip.exe`, com as DLLs do FFmpeg copiadas ao lado (ver `THIRD_PARTY.md`).

**Publicar uma versão**: suba o número em `project(Qlip VERSION ...)` no `CMakeLists.txt`, gere a distribuição e crie
a release `vX.Y.Z` no GitHub com `Qlip-Setup.exe` e `Qlip-win64.zip` (o texto da release aparece como "Novidades"
na janela de atualização). O app só oferece a atualização quando a release existe com o `Qlip-Setup.exe`.

**Distribuição**: `pwsh scripts/build-release.ps1` gera `dist\Qlip-portable` (exe + 3 DLLs do FFmpeg + licenças),
`dist\Qlip-win64.zip` e o instalador `dist\Qlip-Setup.exe` (requer Inno Setup 6; script em `installer\Qlip.iss`).
O instalador põe o app em `%LOCALAPPDATA%\Programs\Qlip`; desinstalar mantém as configurações (`%APPDATA%\Qlip`)
e os vídeos.

## Resultados medidos

### Pipeline na GPU e sessão compartilhada (versão atual, comparada com a 0.3.0)

Mesma máquina (abaixo), configurações de uso real: 1080p, 120 fps, qualidade alta (25 Mbps), áudio do sistema,
replay de 15 s. Movimento na tela: `testsrc2` numa janela de 1280×720 (não em tela cheia). Medidas curtas (10 s)
com o mesmo roteiro nas duas versões. CPU é do processo do Qlip, normalizada para todas as threads.
**Não foi medido com jogo real nem o uso do NVENC.**

| Situação | 0.3.0 | Atual |
|---|---|---|
| Ao abrir (memória privada) | 18,9 MB | 4,0 MB |
| Replay ligado | 445,6 MB · CPU 4,67% | 237,1 MB · CPU 0,55% |
| Replay + gravação | 829,1 MB · CPU 8,59% | 260,0 MB · CPU 0,60% |
| Depois de desligar tudo | 210,2 MB | 12,4 MB |
| DLLs do FFmpeg | 5, 120 MB | 3, 3,2 MB |

- A CPU caiu porque a imagem não passa mais pela RAM: antes cada frame era copiado da GPU para a CPU, convertido
  de BGRA para NV12 com `swscale` e enviado de volta ao NVENC. Agora a conversão e a escala rodam no processador de
  vídeo do D3D11, e o NVENC lê a textura direto.
- Replay + gravação com as mesmas configurações usam um pipeline só (uma captura, uma sessão NVENC). Com
  configurações diferentes, continuam sendo dois.
- Arquivos do teste: 3 gravações (13 s, 13 s e 5 s, uma delas encerrada pelo pedido de saída do app com gravação e
  replay ativos) e 2 clipes de 15 s, todos com 0 erros de decodificação, 0 frames perdidos, começando em keyframe e
  com o áudio do tamanho do vídeo.

### Medições da 0.3.0

Máquina: Windows 11, i7-10700F (16 threads), RTX 2060 6 GB (driver 610.88), SSD NVMe. Build Release x64.
Carga de captura: padrão de teste em movimento (`testsrc2`, 1920×1080 a 60 fps, tela cheia) — **não foi medido
com jogo real**. CPU é do processo do Qlip normalizada para todas as threads; a utilização da GPU inclui o
programa que exibia o padrão de teste. Qualidade média (12 Mbps), 1080p60, áudio do sistema ligado.

| # | Teste | Resultado |
|---|---|---|
| 1 | Gravação de 10 min em 1080p60 | 603,5 s, 36.187 frames (60 fps), 682 MB, 19 frames perdidos (0,05%), arquivo reproduzível. Timestamps tinham jitter de 1 ms (intermediário Matroska), corrigido depois; a correção foi verificada em gravações de 2 min (CFR exato, 0 erros), **o teste de 10 min não foi refeito** |
| 2 | Replay de 30 s e 120 s | 120 s → clipe de 120,4 s; 30 s → clipes de 30,5–31,1 s; 0 erros de decodificação |
| 3 | Replay durante gravação | Clipe de 30,8 s + gravação de 120 s, ambos com 0 erros |
| 4 | Clipes consecutivos | 3 clipes com F8 seguidos (15,1–16,0 s), 0 erros |
| 5 | Microfone + áudio do sistema | Áudio do sistema verificado (sinal médio −22,7 dB). **Microfone não testado** |
| 6 | Alt+Tab durante jogos | **Não testado** (sem jogo no ambiente de teste) |
| 7 | Encerramento com replay ativo | Saída em 0,3 s com código 0, gravação finalizada (0 erros), nenhum processo restante |
| 8 | Inicialização sem GPU compatível | **Não testado** (a máquina tem GPU compatível) |
| 9 | Repouso | RAM 21,9 MB (privada 18,8 MB), CPU 0,00%, NVENC 0% |
| 10 | Durante a captura | Gravação: RAM 247 MB (privada 371 MB), CPU 2,7%, NVENC 11%. Replay 120 s: RAM até 411 MB (buffer cheio). Gravação + replay: RAM 458 MB (privada 712 MB), CPU 5,5%, NVENC 23% |

Outros pontos medidos:

- **Crescimento de memória** em 10 min de gravação: 243,8 → 249,2 MB (0,56 MB/min), sem sinal de vazamento.
- **Origem da memória durante a captura**: ~220 MB são da sessão NVENC/driver NVIDIA. Medido com o `ffmpeg.exe`
  das mesmas DLLs: 346 MB de memória privada com `h264_nvenc` contra 124 MB com encoder de software. Reduzir
  superfícies do NVENC não mudou esse valor.
- **Recuperação após queda**: 3 quedas em momentos diferentes, os 3 arquivos recuperados com 0 erros.
- **Impacto em FPS de jogos**: não medido.

## Limitações conhecidas

- O primeiro ~0,2–0,5 s de cada gravação mostra o primeiro frame parado: é o tempo que o Windows Graphics Capture
  leva para entregar a primeira imagem. A sincronia com o áudio não é afetada.
- Gravação e replay só compartilham a sessão NVENC quando FPS, qualidade, resolução, alvo e áudio são iguais nas
  configurações; com valores diferentes, são duas sessões (~2× a memória).
- Captura de conteúdo protegido (DRM) não é possível e não é contornada.
- O áudio do sistema sempre vem do dispositivo de reprodução padrão (o microfone pode ser escolhido).
- "Só o jogo" grava a janela em primeiro plano no momento do F9; não há lista para escolher.
- A reconexão de áudio após desconectar o dispositivo ou trocar o padrão do Windows não foi testada com troca real
  de dispositivo.
- Na biblioteca, com muitos arquivos, a barra de rolagem vertical usa o estilo clássico do Windows (cinza).
- Configurações de versões anteriores (pasta `%APPDATA%\QClip`) são movidas para `%APPDATA%\Qlip` na primeira execução.
- O painel no jogo não abre por cima de jogos em tela cheia **exclusiva**: o Windows minimiza o jogo ao trocar o
  foco. Use tela cheia sem borda (padrão na maioria dos jogos atuais). Não foi testado com um jogo real.
- O som dos avisos sai pelo dispositivo de reprodução padrão: com "Som do jogo (sistema)" ligado, ele entra na
  gravação e no buffer do replay (o som do clipe salvo toca depois que o arquivo fica pronto, então não entra nele,
  só no próximo). Desligue "Tocar um som" se isso incomodar.
- A notificação do Windows não pode ser excluída da captura: gravando a tela inteira fora de um jogo, ela aparece
  no vídeo. Durante jogos, o "Não perturbe" automático do Windows costuma guardá-la direto na central.
- O instalador e o executável não são assinados; o SmartScreen pode avisar na primeira execução. A atualização
  automática confere o hash do instalador com o publicado na release, mas não uma assinatura digital.
- A atualização automática vale a partir da 0.5.0: quem usa uma versão anterior precisa instalar a 0.5.0 uma vez
  pelo site.

## Licença

MIT (ver `LICENSE`). O FFmpeg é distribuído como DLLs separadas sob LGPL; detalhes em `THIRD_PARTY.md`.
