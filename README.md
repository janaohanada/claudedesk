# ClaudeDesk 🎄

Um pequeno ecrã de secretária que mostra o que o teu Claude Code anda a fazer: agentes a trabalhar, uso da janela de 5 h e tarefas. Também mostra a hora e a meteorologia, e tem uma mascote em pixel art.

- 5 ecrãs: Geral, Weather & Relógio, Agentes, Usage e Mascote
- 6 mascotes (Cão, Gato, Pinguim, Raposa, Peixe, Pássaro) e chapéus que mudam com as épocas do ano
- Configuração do Wi-Fi pelo telemóvel (portal `ClaudeDesk`) e companion para macOS, Windows e Linux instalado a partir da própria TV
- Atualizações pela Internet (OTA) a partir das releases deste repositório

## Hardware

| | |
|---|---|
| **Placa** | **Freenove ESP32 Mini TV** (código **FNK0112**). Repositório oficial: [Freenove/Freenove_ESP32_Mini_TV](https://github.com/Freenove/Freenove_ESP32_Mini_TV) |
| Microcontrolador | ESP32-WROOM-32E (Wi-Fi 2.4 GHz, 4 MB de flash) |
| Ecrã | IPS 1.54" 240x240, controlador ST7789 (SPI: MOSI 13, SCLK 14, CS 15, DC 2, sem pino de reset) |
| Retroiluminação | GPIO19, **ativa a LOW** (com HIGH o ecrã fica preto) |
| Alimentação do ecrã | GPIO21, ativa a LOW |
| Tecla | Tecla tátil capacitiva em cima, no GPIO32 (é o único comando: não há botões físicos para o utilizador) |
| Ligação ao PC | USB com conversor CH340 (driver na pasta `CH340` do repositório da Freenove, se o sistema não o reconhecer) |

Não é preciso mais nada: só a placa e um cabo USB com dados.

## Instalar o firmware (primeira vez, por USB)

Depois da primeira instalação, as versões seguintes chegam sozinhas por Wi-Fi (OTA).

### Opção A: PlatformIO (recomendado)

1. Instala o [PlatformIO](https://platformio.org/install), como extensão do VS Code ou na linha de comandos (`pip install platformio`).
2. Clona este repositório e liga a placa ao USB:

   ```
   git clone https://github.com/janaohanada/claudedesk.git
   cd claudedesk
   pio run -t upload
   ```

   A porta série é detetada sozinha. Se tiveres várias, junta `--upload-port COM4` (Windows) ou `--upload-port /dev/cu.usbserial-XXXX` (macOS).
3. Para ver o registo: `pio device monitor`.
4. Teste mínimo do ecrã (vermelho, verde, azul): `pio run -e screentest -t upload`.

### Opção B: sem instalar nada (browser)

1. Descarrega `claudedesk-full.bin` da [última release](https://github.com/janaohanada/claudedesk/releases/latest).
2. No Chrome ou no Edge, abre o [ESP Tool da Espressif](https://espressif.github.io/esptool-js/), carrega em **Connect** e escolhe a porta da placa.
3. Grava o `claudedesk-full.bin` no endereço **0x0** e carrega em **Program**. No fim, desliga e volta a ligar o USB.

Ou na linha de comandos: `esptool.py --chip esp32 write_flash 0x0 claudedesk-full.bin`.

> A imagem completa apaga o Wi-Fi e as preferências guardadas. As atualizações OTA não apagam nada.

### Publicar uma versão nova (OTA)

Muda `FW_VERSION` em `src/main.cpp` e corre `python tools/release.py --repo janaohanada/claudedesk`.
O script compila e publica a release com `firmware.bin` e `version.txt` (para o OTA) e com `claudedesk-full.bin` (para a primeira instalação).
É preciso o [GitHub CLI](https://cli.github.com/).

---

# Manual de utilização

## 1. Primeira ligação (2 minutos)

1. Liga o ClaudeDesk a um carregador USB. Aparece o ecrã de boas-vindas (em dezembro: **"Feliz Natal!"** 🎅).
2. O ecrã passa para **CONFIGURAR WI-FI**. No telemóvel, liga-te à rede Wi-Fi **`ClaudeDesk`** (não tem password).
3. A página de configuração abre sozinha. Se não abrir, vai a **http://192.168.4.1** no browser.
4. Toca em **Configure WiFi** e escolhe a rede de casa (**tem de ser 2.4 GHz**; as redes de 5 GHz não aparecem).
   Escreve a password, a tua **cidade** (ex: `Porto`) e escolhe a **mascote**. Toca em **Save**.
5. O ClaudeDesk liga-se e mostra **Pronto!** com o endereço a abrir no computador (passo 3).

> Mudaste de casa ou de router? **Mantém o dedo na tecla tátil durante 10 s** e o ClaudeDesk volta ao passo 2.

## 2. Os 5 ecrãs

Os ecrãs vão rodando sozinhos (12 s cada). Na tecla tátil, em cima:

| Gesto | O que faz |
|---|---|
| **1 toque** | Passa para o ecrã seguinte e pausa a rotação durante 1 minuto. Em descanso, só acorda o ecrã. Com o aviso laranja, só o esconde |
| **2 toques rápidos** | **Fixa o ecrã atual** e aparece um cadeado ao lado dos pontinhos. Fica fixo mesmo depois de desligar. Outros 2 toques voltam ao ciclo automático |
| **~2 s** (no ecrã Mascote) | Troca de mascote |
| **10 s** | Esquece o Wi-Fi e volta ao modo de configuração |

Com o ecrã fixo, 1 toque continua a mudar de ecrã, e o ecrã novo passa a ser o fixo.
Os 5 pontinhos em baixo mostram em que ecrã estás.

| # | Ecrã | O que mostra |
|---|---|---|
| 1 | **Geral** | Hora, temperatura, estado rápido do agente e barra de uso |
| 2 | **Weather & Relógio** | Hora em destaque, cidade, temperatura, condição, máx/mín, humidade e vento (Open-Meteo, grátis e sem conta) |
| 3 | **Agentes** | Estado em tempo real (Working / Done / Idle / Atenção / Offline), agentes por estado, progresso dos TODOs, tarefas concluídas hoje, dias seguidos (🔥 streak) e recorde de tarefas num dia |
| 4 | **Usage** | Percentagem de uso da janela de 5 h, tokens, tempo até ao reset e modelo atual |
| 5 | **Mascote** | A tua mascote em grande: dorme em Idle, escreve no teclado em Working, celebra com confettis em Done. Em cima, 0 a 5 corações |

Quando o Claude começa a trabalhar, o ClaudeDesk salta para o ecrã **Agentes**, a não ser que tenhas um ecrã fixo.

### Aviso de atenção

Quando o Claude fica à espera de ti (uma autorização, uma pergunta, ou uma ferramenta sem resposta há mais de 10 s), o ecrã ganha uma **borda laranja a pulsar**, a mascote mostra um balão **"!"** e o estado passa a **ATENCAO**. O ClaudeDesk salta para o ecrã Agentes, a não ser que tenhas um ecrã fixo.
O aviso desaparece sozinho quando respondes. Um toque esconde-o até ao próximo pedido.
Para não confundir um comando demorado (um build, por exemplo) com um pedido de autorização, o companion vê se o Claude Code já abriu uma shell para esse comando. Se abriu, o comando está a correr e não há aviso.

### Modo descanso

Ao fim de **30 minutos sem atividade** (Claude parado, computador sem uso e sem toques na tecla), o brilho baixa para ~10% e aparece o relógio com a mascote a dormir. Acorda com um toque (esse toque não muda de ecrã), quando o Claude volta a trabalhar ou pede atenção, ou quando usas o computador.
Na página web, em **Ecrã**, escolhes o brilho normal e o tempo até ao descanso (15, 30 ou 60 min, ou nunca).

### Streak, recorde e corações

- **Streak 🔥:** dias seguidos a usar o Claude Code. Conta até ao fim do dia de hoje, por isso não se perde de manhã.
- **Recorde:** o maior número de tarefas concluídas num só dia. Quando o bates, aparece "Novo recorde!".
- **Corações (ecrã Mascote):** enchem com as tarefas de hoje (1 coração a cada 2 tarefas, mais 1 com streak de 2 dias ou mais) e perdem 1 a cada 2 horas sem o Claude trabalhar. Com 0 corações a mascote fica com saudades.
- **Mini-celebração:** sempre que uma tarefa acaba, a mascote dá um salto e aparecem estrelinhas.

O ClaudeDesk guarda o streak e o recorde, mesmo depois de desligar.

### Mascotes

Há 6 mascotes em pixel art: **Cão** (a de omissão), **Gato**, **Pinguim**, **Raposa**, **Peixe** (faz bolhas) e **Pássaro** (bate as asas).
Todas dormem em Idle, escrevem no teclado em Working, celebram com confettis em Done e, em dezembro, usam gorro de Natal. Para trocar:
- no ecrã **Mascote**, mantém o dedo na tecla tátil **~2 s** e solta (aparece "Solta para trocar de mascote");
- no portal Wi-Fi, na primeira configuração; ou
- na página web do ClaudeDesk (http://claudedesk.local), em **Mascote**.

A escolha fica guardada, mesmo depois de desligar.

### Chapéus para cada época

A mascote muda de chapéu sozinha, conforme a data:

| Quando | Chapéu |
|---|---|
| 1–30 dez | Gorro de Natal (e o arranque diz "Feliz Natal!") |
| 31 dez – 6 jan | Chapéu de festa (e o arranque diz "Feliz 2027!") |
| 10–14 fev | Corações (S. Valentim) |
| Carnaval (sábado a terça) | Bobo da corte |
| Páscoa (sexta a segunda) | Orelhas de coelho |
| junho | Chapéu de palha (Santos Populares) |
| julho e agosto | Óculos de sol |
| 20–31 out | Chapéu de bruxa (Halloween) |

Na página web, em **Chapéu da mascote**, podes escolher um chapéu fixo ou nunca usar chapéu.

## 3. Ligar ao computador (macOS, Windows ou Linux)

Não é preciso copiar ficheiros: **o próprio ClaudeDesk serve o instalador.**
No computador onde usas o Claude Code (no mesmo Wi-Fi), abre **http://claudedesk.local** e vai a **Ligar ao computador**.
O separador do teu sistema já vem escolhido.

| Sistema | Como |
|---|---|
| **macOS** | Abre o Terminal, cola o comando e carrega em Enter (o botão **Copiar comando** copia-o): `curl -fsSL http://claudedesk.local/install-mac.sh \| bash` |
| **Windows** | Carrega em **Descarregar instalador (.bat)** e abre o ficheiro. Se aparecer "O Windows protegeu o PC": **Mais informações → Executar mesmo assim** |
| **Linux** | No terminal: `curl -fsSL http://claudedesk.local/install-linux.sh \| bash` |
| **Pelo Claude Code** | Diz-lhe: *"Configura o ClaudeDesk seguindo http://claudedesk.local/setup"* |

O instalador:
- confirma que há Python 3 (no Mac oferece instalá-lo, no Windows tenta com o winget);
- põe o companion em `~/claudedesk/`;
- deixa-o a arrancar sozinho sempre que o computador liga: LaunchAgent no Mac, atalho na pasta Arranque no Windows, serviço systemd no Linux.

Uns segundos depois, o ClaudeDesk passa de OFFLINE para LIVE.
No Mac, se aparecer o pedido *"encontrar dispositivos na rede local"*, carrega em **Permitir**.

O companion só lê os ficheiros locais do Claude Code (`~/.claude/projects`) e envia um resumo para o ClaudeDesk pela rede de casa. Não envia nada para a Internet.
O registo fica em `~/claudedesk/companion.log`. As instruções para desinstalar estão em http://claudedesk.local/setup.

**Manual:** descarrega http://claudedesk.local/companion.py e corre `python3 claudedesk_companion.py`. Opções úteis:

| Opção | Para quê |
|---|---|
| `--host 192.168.1.50` | Se o ClaudeDesk não for encontrado sozinho (o IP aparece no arranque e em http://claudedesk.local) |
| `--limit 2000000` | Define o limite de tokens da janela de 5 h. Por omissão usa a tua janela anterior com mais uso |
| `--dry-run` | Só mostra os dados no ecrã do PC, sem enviar |
| `--no-update` | Não se atualiza sozinho |

O companion **atualiza-se sozinho**: de 6 em 6 horas compara a sua versão com a que a TV serve (vem com cada firmware novo). Se a da TV for mais recente, valida o ficheiro, guarda a versão anterior como `claudedesk_companion.py.bak`, troca o ficheiro e reinicia. No macOS, o LaunchAgent volta a lançá-lo. Quem tem um companion anterior à 2.4.0 tem de o reinstalar uma vez (o comando da página web).

## 4. Página web do ClaudeDesk

Abre **http://claudedesk.local** (ou o IP do ClaudeDesk) para instalar o companion, ver o estado (com o streak e o recorde), escolher a mascote, mudar o brilho e o modo descanso, mudar a cidade ou repor o Wi-Fi.

## 5. Atualizações (OTA)

O ClaudeDesk pode atualizar-se sozinho pela Internet a partir das *releases* de um repositório no GitHub.
Verifica 2 vezes por dia. Na página web, em **Atualizações**, podes ver a versão, escolher o repositório, desligar as atualizações automáticas ou carregar em **Procurar e instalar agora**.
Durante a atualização o ecrã mostra uma barra de progresso. **Não desligues o ClaudeDesk enquanto isso.**

*Para quem publica:* ver [Publicar uma versão nova](#publicar-uma-versão-nova-ota).
O script compila e cria a release `v<versão>` com `firmware.bin` e `version.txt` (precisa do GitHub CLI, `gh`).
O repositório tem de ser público e a release tem de ficar marcada como *latest*.

## Problemas?

- **Não aparece a rede `ClaudeDesk`:** desliga e volta a ligar o USB. Se já tiver Wi-Fi guardado, mantém a tecla tátil 10 s.
- **Fica OFFLINE:** confirma que o companion está a correr e que o PC e o ClaudeDesk estão na mesma rede.
- **A cidade está errada:** muda-a na página web do ClaudeDesk.

---

*Para quem quiser mexer no firmware:* é um projeto PlatformIO (`pio run -t upload`). Os ficheiros de `companion/` e `web/index.html` são embutidos no firmware ao compilar (`tools/embed_assets.py`). Placa: Freenove ESP32 Mini TV FNK0112 (ST7789 240x240: MOSI 13, SCLK 14, CS 15, DC 2, backlight no GPIO19 ativo a LOW, alimentação do ecrã no GPIO21 ativo a LOW, tecla tátil no GPIO32).
