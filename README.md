# OpenCode no celular (Termux)

O [OpenCode](https://opencode.ai) **mais recente**, rodando **nativamente no Android**
dentro do Termux — sem PC, sem SSH, sem container, sem build velho de terceiros.

## Cole isto no Termux

```bash
curl -fsSL https://raw.githubusercontent.com/Ryanabcraft/opencode-for-celular/main/install-termux.sh -o install.sh && sh install.sh
```

Depois:

```bash
opencode
```

Rodar o mesmo comando de novo **atualiza** para a release mais nova do OpenCode.

## Como funciona

O OpenCode oficial é um executável standalone do [Bun](https://bun.sh): runtime +
o app inteiro embutido numa seção ELF chamada `.bun`. O binário Linux usa glibc e
não roda no Android — mas o Bun tem build oficial para Android (bionic). Então o
instalador faz o patch na hora, no seu celular:

1. Baixa o **OpenCode CLI oficial mais novo** (`opencode-linux-arm64`) e confere o SHA256.
2. Lê dentro do binário qual versão do Bun compilou ele e baixa o **Bun Android
   oficial da mesma versão** (bytecode exige versão igual), conferindo o SHA256.
3. **Patch** ([`tools/patch-bun.py`](tools/patch-bun.py)): transplanta o bundle do
   OpenCode para dentro do Bun Android. O resultado é um binário bionic
   (`/system/bin/linker64`) com o app oficial intacto — payload conferido byte a byte.
4. Baixa as libs nativas Android **deste repo** (release `native-opentui-*`,
   compiladas pelo nosso CI, com SHA256):
   - `libopentui.so` — o renderizador da TUI, compilado para Android na versão
     exata que o OpenCode baixado usa;
   - `opencode-shim.so` — nosso patch de runtime ([`shim/opencode-shim.c`](shim/opencode-shim.c)).
5. Instala o wrapper `opencode` e roda `opencode --version` para provar que executa.

### O shim (por que o Bun puro morre no Termux)

O Android bloqueia syscalls fora da allowlist do seccomp (`close_range`,
`openat2`, `fchmodat2`...) matando o processo com `SIGSYS` — o famoso
"Bad system call", exit 159. O Bun espera `ENOSYS` para usar o fallback dele.
O shim instala um handler de `SIGSYS` que reconhece a trap do seccomp, pula a
instrução e devolve `-ENOSYS`: o fallback roda e o app segue. É a mesma ideia
do PR [oven-sh/bun#39775](https://github.com/oven-sh/bun/pull/39775), que não
foi mergeado upstream. O shim também redireciona `/bin/sh`, `/bin/bash`,
`/usr/bin/env`, `/tmp` e `/etc/resolv.conf` para os caminhos do Termux.

## Requisitos

- **Termux do [F-Droid](https://f-droid.org/packages/com.termux/)** (o da Play Store está abandonado)
- Android arm64 ou x86_64 (`uname -m` precisa dar `aarch64` ou `x86_64`)
- ~700 MB livres durante a instalação (downloads + binário final de ~260 MB)

O instalador pede a permissão de armazenamento (para abrir projetos do
`/sdcard` via `~/storage/shared/...`) e instala `curl`, `unzip`, `python` e
`ripgrep` se faltarem.

## Primeiro uso

```bash
cd meu-projeto
opencode
```

Para conectar um provedor (Anthropic, OpenAI, OpenRouter...):

```bash
opencode auth login
```

Dica: `termux-wake-lock` antes de tarefa longa, senão o Android mata a sessão
com a tela apagada. Para ver um site que você pediu para ele montar:
`python -m http.server 8080` e abra `http://localhost:8080` no navegador do celular.

## Atualizar / desinstalar

```bash
# atualizar: rode o comando do topo de novo

# desinstalar
rm -f "$PREFIX/bin/opencode" && rm -rf "$PREFIX/libexec/opencode"
```

## Limites conhecidos

- **File watcher desligado** (`OPENCODE_DISABLE_FILEWATCHER=1`): o binding
  embutido é glibc. Live-reload de config não funciona; o resto sim.
- **Busca FFF desligada** (`OPENCODE_DISABLE_FFF=1`): idem. A busca usa o
  `rg` do Termux (`OPENCODE_RIPGREP_PATH`), que é o caminho normal.
- **Terminal embutido (pty)** pode não abrir: o helper `opencode-pty`
  embutido é glibc. A ferramenta de shell do agente não depende dele.
- **Iroh (machine link)** indisponível: binding embutido é glibc.
- Auto-update do app desligado de propósito: atualizar é rodar o instalador,
  que refaz o patch na versão nova.

## Estrutura do repo

| Arquivo | O que é |
|---|---|
| `install-termux.sh` | Instalador/atualizador (o comando do topo) |
| `tools/patch-bun.py` | Transplante do bundle OpenCode → Bun Android |
| `shim/opencode-shim.c` | Patch de runtime: seccomp SIGSYS → ENOSYS + caminhos |
| `patches/opentui-android.patch` | Patch para compilar a libopentui para Android |
| `scripts/build-native.sh` | Compila libopentui + shim (usado pelo CI) |
| `.github/workflows/native.yml` | CI: detecta a versão do opentui do OpenCode mais novo, compila e publica a release `native-opentui-*` |

## Créditos

- OpenCode: [anomalyco/opencode](https://github.com/anomalyco/opencode) (MIT)
- Bun: [oven-sh/bun](https://github.com/oven-sh/bun) (MIT)
- OpenTUI: [anomalyco/opentui](https://github.com/anomalyco/opentui) (MIT)
