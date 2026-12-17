#!/data/data/com.termux/files/usr/bin/sh
# OpenCode mais recente, nativo no Termux (Android arm64 e x86_64).
#
# Como funciona (tudo nosso, sem build de terceiros):
#   1. Baixa o OpenCode CLI oficial mais novo (linux-arm64 ou linux-x64).
#   2. Descobre a versão do Bun que compilou ele e baixa o Bun
#      Android oficial da mesma versão.
#   3. Patch: transplanta o bundle do OpenCode para o Bun Android
#      (tools/patch-bun.py) — o binário vira bionic e roda no Termux.
#   4. Baixa as libs nativas Android do nosso repo (libopentui +
#      shim do seccomp), compiladas pelo nosso CI.
# Rodar de novo = atualizar para a versão mais nova.
#
# Uso: curl -fsSL <url>/install-termux.sh -o install.sh && sh install.sh
# (não use "curl | sh": o pkg come o script pelo stdin e quebra a instalação)
set -eu

REPO="Ryanabcraft/opencode-for-celular"
RAW="https://raw.githubusercontent.com/$REPO/main"
DEST="$PREFIX/libexec/opencode"
die() { echo "erro: $*" >&2; exit 1; }

[ -n "${PREFIX:-}" ] && [ -d "$PREFIX/bin" ] || die "rode isto dentro do Termux"
case "$(uname -m)" in
  aarch64) ARCH=aarch64; OC_ASSET=opencode-linux-arm64.tar.gz; BUN_ASSET=bun-linux-aarch64-android.zip; BUN_DIR=bun-linux-aarch64-android ;;
  x86_64)  ARCH=x86_64;  OC_ASSET=opencode-linux-x64.tar.gz;   BUN_ASSET=bun-linux-x64-android.zip;     BUN_DIR=bun-linux-x64-android ;;
  *) die "arch não suportada: $(uname -m) (só aarch64 e x86_64)" ;;
esac
export TMPDIR="${TMPDIR:-$PREFIX/tmp}"
mkdir -p "$TMPDIR" "$DEST"

# Permissão de armazenamento: deixa o OpenCode abrir projetos do /sdcard.
if [ ! -e "$HOME/storage/shared" ] && command -v termux-setup-storage >/dev/null; then
  echo "aceite a permissão de armazenamento se quiser abrir projetos do /sdcard"
  termux-setup-storage </dev/null || true
fi

for p in curl unzip python ripgrep; do
  command -v "$p" >/dev/null || pkg install -y "$p" </dev/null || die "falta $p — rode: pkg install $p"
done
command -v rg >/dev/null || die "ripgrep instalou mas o rg não apareceu no PATH"

tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
cd "$tmp"

# --- 1. OpenCode oficial mais novo (ignora releases process-daemon/cli-rs) ---
echo "procurando o OpenCode mais novo..."
tag=$(curl -fsSL "https://api.github.com/repos/anomalyco/opencode/releases?per_page=30" </dev/null \
  | grep -o '"tag_name": *"v[0-9][^"]*"' | head -n1 | sed 's/.*"\(v[^"]*\)"/\1/')
[ -n "$tag" ] || die "não achei release do OpenCode"
echo "OpenCode $tag ($ARCH)"
base="https://github.com/anomalyco/opencode/releases/download/$tag"
curl -fL -o "$OC_ASSET" "$base/$OC_ASSET" </dev/null
curl -fsSL -o SHA256SUMS "$base/SHA256SUMS" </dev/null
grep "  $OC_ASSET\$" SHA256SUMS | sha256sum -c - >/dev/null \
  || die "hash do OpenCode não confere — download corrompido"
tar -xzf "$OC_ASSET" opencode

# --- 2. Bun Android da mesma versão que compilou o OpenCode ---
bun_ver=$(grep -a -o 'Bun v[0-9][0-9.]*' opencode | head -n1 | sed 's/Bun v//')
[ -n "$bun_ver" ] || die "não descobri a versão do Bun dentro do OpenCode"
echo "Bun Android $bun_ver (mesma versão do binário oficial)"
bun_base="https://github.com/oven-sh/bun/releases/download/bun-v$bun_ver"
curl -fL -o "$BUN_ASSET" "$bun_base/$BUN_ASSET" </dev/null
curl -fsSL -o SHASUMS256.txt "$bun_base/SHASUMS256.txt" </dev/null
grep "  $BUN_ASSET\$" SHASUMS256.txt | sha256sum -c - >/dev/null \
  || die "hash do Bun não confere — download corrompido"
unzip -q -o "$BUN_ASSET"

# --- 3. Libs nativas Android do nosso repo (CI compila e publica) ---
opentui_ver=$(curl -fsSL "https://raw.githubusercontent.com/anomalyco/opencode/$tag/package.json" </dev/null \
  | grep -o '"@opentui/core": *"[0-9][^"]*"' | head -n1 | sed 's/.*"\([0-9][^"]*\)"/\1/')
[ -n "$opentui_ver" ] || die "não descobri a versão do opentui do OpenCode $tag"
echo "libs nativas Android (opentui $opentui_ver, $ARCH)..."
native="https://github.com/$REPO/releases/download/native-opentui-$opentui_ver"
# Release nova tem nome com arch; a antiga (só aarch64) não tinha.
if curl -fL -o "libopentui-$ARCH.so" "$native/libopentui-$ARCH.so" </dev/null; then
  curl -fsSL -o "opencode-shim-$ARCH.so" "$native/opencode-shim-$ARCH.so" </dev/null
elif [ "$ARCH" = aarch64 ]; then
  curl -fL -o "libopentui-$ARCH.so" "$native/libopentui.so" </dev/null \
    || die "release native-opentui-$opentui_ver sem lib $ARCH ainda (CI compila; tente de novo em alguns minutos)"
  curl -fsSL -o "opencode-shim-$ARCH.so" "$native/opencode-shim.so" </dev/null
else
  die "release native-opentui-$opentui_ver sem lib $ARCH ainda (CI compila; tente de novo em alguns minutos)"
fi
curl -fsSL -o native-SHA256SUMS "$native/SHA256SUMS" </dev/null
# Confere o hash pelo nome que a release usa (com ou sem arch).
for f in libopentui opencode-shim; do
  h=$(grep -E "  $f(-$ARCH)?\.so\$" native-SHA256SUMS | head -n1 | cut -d' ' -f1)
  [ -n "$h" ] && [ "$h" = "$(sha256sum "$f-$ARCH.so" | cut -d' ' -f1)" ] \
    || die "hash de $f não confere"
done

# --- 4. Patch: bundle oficial dentro do Bun Android ---
curl -fsSL -o patch-bun.py "$RAW/tools/patch-bun.py" </dev/null
python patch-bun.py opencode "$BUN_DIR/bun" opencode.bin </dev/null

# Instala via rename: copiar por cima dá "Text file busy" com o app aberto.
put() { cp "$1" "$2.new" && mv -f "$2.new" "$2"; }
put opencode.bin "$DEST/opencode.bin"
put "libopentui-$ARCH.so" "$DEST/libopentui.so"
put "opencode-shim-$ARCH.so" "$DEST/opencode-shim.so"
chmod 755 "$DEST/opencode.bin"; chmod 644 "$DEST/libopentui.so" "$DEST/opencode-shim.so"
echo "$tag bun-$bun_ver opentui-$opentui_ver $ARCH" > "$DEST/VERSION"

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
# "opencode upgrade" atualiza pelo nosso repo (o update interno não
# reconhece esta instalação e o instalador oficial é glibc).
case "\${1:-}" in
  upgrade|update)
    echo "atualizando pelo opencode-for-celular..."
    curl -fsSL "https://raw.githubusercontent.com/$REPO/main/install-termux.sh" -o "\$TMPDIR/opencode-install.sh" </dev/null && exec sh "\$TMPDIR/opencode-install.sh" ;;
esac
exec "$DEST/opencode.bin" "\$@"
EOF
chmod 755 "$PREFIX/bin/opencode.new"
mv -f "$PREFIX/bin/opencode.new" "$PREFIX/bin/opencode"

# --- 6. Confere que roda de verdade neste aparelho ---
echo "testando..."
"$PREFIX/bin/opencode" --version </dev/null || die "instalou mas não executou — abra issue em github.com/$REPO"
echo
echo "pronto: OpenCode $tag rodando nativo. Rode:  opencode"
echo "atualizar depois: rode o mesmo comando de instalação de novo"
