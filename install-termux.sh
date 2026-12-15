#!/data/data/com.termux/files/usr/bin/sh
# OpenCode mais recente, nativo no Termux (Android arm64).
#
# Como funciona (tudo nosso, sem build de terceiros):
#   1. Baixa o OpenCode CLI oficial mais novo (linux-arm64).
#   2. Descobre a versão do Bun que compilou ele e baixa o Bun
#      Android oficial da mesma versão.
#   3. Patch: transplanta o bundle do OpenCode para o Bun Android
#      (tools/patch-bun.py) — o binário vira bionic e roda no Termux.
#   4. Baixa as libs nativas Android do nosso repo (libopentui +
#      shim do seccomp), compiladas pelo nosso CI.
# Rodar de novo = atualizar para a versão mais nova.
set -eu

REPO="Ryanabcraft/opencode-for-celular"
RAW="https://raw.githubusercontent.com/$REPO/main"
DEST="$PREFIX/libexec/opencode"
die() { echo "erro: $*" >&2; exit 1; }

[ -n "${PREFIX:-}" ] && [ -d "$PREFIX/bin" ] || die "rode isto dentro do Termux"
[ "$(uname -m)" = aarch64 ] || die "só arm64; este aparelho é $(uname -m)"
export TMPDIR="${TMPDIR:-$PREFIX/tmp}"
mkdir -p "$TMPDIR" "$DEST"

# Permissão de armazenamento: deixa o OpenCode abrir projetos do /sdcard.
if [ ! -e "$HOME/storage/shared" ] && command -v termux-setup-storage >/dev/null; then
  echo "aceite a permissão de armazenamento se quiser abrir projetos do /sdcard"
  termux-setup-storage || true
fi

for p in curl unzip python ripgrep; do
  command -v "$p" >/dev/null || pkg install -y "$p" || die "falta $p — rode: pkg install $p"
done
command -v rg >/dev/null || die "ripgrep instalou mas o rg não apareceu no PATH"

tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
cd "$tmp"

# --- 1. OpenCode oficial mais novo (ignora releases process-daemon/cli-rs) ---
echo "procurando o OpenCode mais novo..."
tag=$(curl -fsSL "https://api.github.com/repos/anomalyco/opencode/releases?per_page=30" \
  | grep -o '"tag_name": *"v[0-9][^"]*"' | head -n1 | sed 's/.*"\(v[^"]*\)"/\1/')
[ -n "$tag" ] || die "não achei release do OpenCode"
echo "OpenCode $tag"
base="https://github.com/anomalyco/opencode/releases/download/$tag"
curl -fL --progress-bar -o opencode-linux-arm64.tar.gz "$base/opencode-linux-arm64.tar.gz"
curl -fsSL -o SHA256SUMS "$base/SHA256SUMS"
grep "  opencode-linux-arm64.tar.gz$" SHA256SUMS | sha256sum -c - >/dev/null \
  || die "hash do OpenCode não confere — download corrompido"
tar -xzf opencode-linux-arm64.tar.gz opencode

# --- 2. Bun Android da mesma versão que compilou o OpenCode ---
bun_ver=$(grep -a -o 'Bun v[0-9][0-9.]*' opencode | head -n1 | sed 's/Bun v//')
[ -n "$bun_ver" ] || die "não descobri a versão do Bun dentro do OpenCode"
echo "Bun Android $bun_ver (mesma versão do binário oficial)"
bun_base="https://github.com/oven-sh/bun/releases/download/bun-v$bun_ver"
curl -fL --progress-bar -o bun-linux-aarch64-android.zip "$bun_base/bun-linux-aarch64-android.zip"
curl -fsSL -o SHASUMS256.txt "$bun_base/SHASUMS256.txt"
grep "  bun-linux-aarch64-android.zip$" SHASUMS256.txt | sha256sum -c - >/dev/null \
  || die "hash do Bun não confere — download corrompido"
unzip -q -o bun-linux-aarch64-android.zip

# --- 3. Libs nativas Android do nosso repo (CI compila e publica) ---
opentui_ver=$(curl -fsSL "https://raw.githubusercontent.com/anomalyco/opencode/$tag/package.json" \
  | grep -o '"@opentui/core": *"[0-9][^"]*"' | head -n1 | sed 's/.*"\([0-9][^"]*\)"/\1/')
[ -n "$opentui_ver" ] || die "não descobri a versão do opentui do OpenCode $tag"
echo "libs nativas Android (opentui $opentui_ver)..."
native="https://github.com/$REPO/releases/download/native-opentui-$opentui_ver"
curl -fL --progress-bar -o libopentui.so "$native/libopentui.so" \
  || die "release native-opentui-$opentui_ver ainda não existe no nosso repo (CI compila)"
curl -fsSL -o opencode-shim.so "$native/opencode-shim.so"
curl -fsSL -o native-SHA256SUMS "$native/SHA256SUMS"
sha256sum -c native-SHA256SUMS >/dev/null || die "hash das libs nativas não confere"

# --- 4. Patch: bundle oficial dentro do Bun Android ---
curl -fsSL -o patch-bun.py "$RAW/tools/patch-bun.py"
python patch-bun.py opencode bun-linux-aarch64-android/bun opencode.bin

# Instala via rename: copiar por cima dá "Text file busy" com o app aberto.
put() { cp "$1" "$2.new" && mv -f "$2.new" "$2"; }
put opencode.bin "$DEST/opencode.bin"
put libopentui.so "$DEST/libopentui.so"
put opencode-shim.so "$DEST/opencode-shim.so"
chmod 755 "$DEST/opencode.bin"; chmod 644 "$DEST/libopentui.so" "$DEST/opencode-shim.so"
echo "$tag bun-$bun_ver opentui-$opentui_ver" > "$DEST/VERSION"

# --- 5. Wrapper: shim do seccomp + libs Android + desligar o que é glibc ---
cat > "$PREFIX/bin/opencode.new" <<EOF
#!/data/data/com.termux/files/usr/bin/sh
# OpenCode nativo no Termux — gerado por install-termux.sh ($REPO)
export PREFIX="\${PREFIX:-/data/data/com.termux/files/usr}"
export TMPDIR="\${TMPDIR:-\$PREFIX/tmp}"
export LD_PRELOAD="$DEST/opencode-shim.so\${LD_PRELOAD:+:\$LD_PRELOAD}"
export OPENTUI_LIB_PATH="$DEST/libopentui.so"
export OPENCODE_RIPGREP_PATH="\$PREFIX/bin/rg"
export OPENCODE_DISABLE_FILEWATCHER=1
export OPENCODE_DISABLE_FFF=1
export OPENCODE_DISABLE_AUTOUPDATE=1
exec "$DEST/opencode.bin" "\$@"
EOF
chmod 755 "$PREFIX/bin/opencode.new"
mv -f "$PREFIX/bin/opencode.new" "$PREFIX/bin/opencode"

# --- 6. Confere que roda de verdade neste aparelho ---
echo "testando..."
"$PREFIX/bin/opencode" --version || die "instalou mas não executou — abra issue em github.com/$REPO"
echo
echo "pronto: OpenCode $tag rodando nativo. Rode:  opencode"
echo "atualizar depois: rode o mesmo comando de instalação de novo"
