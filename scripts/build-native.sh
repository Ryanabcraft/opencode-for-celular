#!/usr/bin/env bash
# Compila as libs nativas Android deste repo:
#   libopentui.so    — renderizador da TUI (opentui, versão do OpenCode atual)
#   opencode-shim.so — nosso patch de runtime (shim/opencode-shim.c)
#
# Uso (CI ou local):
#   OPENTUI_VERSION=0.9.13 ZIG_BIN=/caminho/zig ANDROID_NDK_HOME=/caminho/ndk \
#     bash scripts/build-native.sh
# Saída: dist-native/{libopentui.so,opencode-shim.so,SHA256SUMS}
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OPENTUI_VERSION="${OPENTUI_VERSION:?defina OPENTUI_VERSION (ex. 0.9.13)}"
ZIG="${ZIG_BIN:-zig}"
NDK="${ANDROID_NDK_HOME:?defina ANDROID_NDK_HOME}"
API="${ANDROID_API:-29}"
WORK="${WORK_DIR:-$ROOT/.native-build}"
OUT="${OUT_DIR:-$ROOT/dist-native}"
SYS="$NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot"
INC="$WORK/bionic-include"

mkdir -p "$WORK" "$OUT"

# --- opentui na versão exata ---
SRC="$WORK/opentui-$OPENTUI_VERSION"
if [ ! -d "$SRC/.git" ]; then
  git clone --depth 1 --branch "v$OPENTUI_VERSION" \
    https://github.com/anomalyco/opentui.git "$SRC"
fi
cd "$SRC"
git checkout -f "v$OPENTUI_VERSION" >/dev/null 2>&1 || true
git checkout -- packages/native 2>/dev/null || true
if [ ! -d packages/native/zig-deps/yoga ]; then
  mkdir -p packages/native/zig-deps
  tar --no-same-owner -xzf packages/native/src/vendor/zig-deps.tar.gz \
    -C packages/native/zig-deps
fi
git apply "$ROOT/patches/opentui-android.patch"

# --- sysroot bionic mesclado (o zig não traz headers do bionic) ---
rm -rf "$INC" && mkdir -p "$INC/__opentui" "$INC/yoga"
cp -a "$SYS/usr/include/." "$INC/"
cp -a "$SYS/usr/include/aarch64-linux-android/." "$INC/"
cp -a packages/native/src/vendor/miniaudio/miniaudio.h "$INC/miniaudio.h"
cp -a packages/native/zig-deps/yoga/yoga "$INC/yoga/yoga"
cp -a packages/native/src/yoga-bridge.h "$INC/__opentui/yoga-bridge.h"
printf '#define _Nullable\n#define _Nonnull\n#include "../miniaudio.h"\n' \
  > "$INC/__opentui/miniaudio_shimmed.h"
printf '#define _Nullable\n#define _Nonnull\n#include <stdarg.h>\n#include "yoga-bridge.h"\n' \
  > "$INC/__opentui/yoga_bridge_shimmed.h"

# limits.h do bionic faz #include_next e o translate-c cai nos headers
# glibc do host; troca esse bloco pelos limites padrão do compilador.
python3 - "$INC/limits.h" <<'PY'
import pathlib, sys
p = pathlib.Path(sys.argv[1]); s = p.read_text()
old = "#if __has_include_next(<limits.h>)\n#include_next <limits.h>\n#endif\n"
new = """#define CHAR_BIT __CHAR_BIT__
#define SCHAR_MAX __SCHAR_MAX__
#define SCHAR_MIN (-__SCHAR_MAX__ - 1)
#define UCHAR_MAX (__SCHAR_MAX__ * 2 + 1)
#ifdef __CHAR_UNSIGNED__
#define CHAR_MIN 0
#define CHAR_MAX UCHAR_MAX
#else
#define CHAR_MIN SCHAR_MIN
#define CHAR_MAX SCHAR_MAX
#endif
#define SHRT_MAX __SHRT_MAX__
#define SHRT_MIN (-__SHRT_MAX__ - 1)
#define USHRT_MAX (__SHRT_MAX__ * 2 + 1)
#define INT_MAX __INT_MAX__
#define INT_MIN (-__INT_MAX__ - 1)
#define UINT_MAX (__INT_MAX__ * 2U + 1U)
#define LONG_MAX __LONG_MAX__
#define LONG_MIN (-__LONG_MAX__ - 1L)
#define ULONG_MAX (__LONG_MAX__ * 2UL + 1UL)
#define LLONG_MAX __LONG_LONG_MAX__
#define LLONG_MIN (-__LONG_LONG_MAX__ - 1LL)
#define ULLONG_MAX (__LONG_LONG_MAX__ * 2ULL + 1ULL)
"""
if old in s:
    p.write_text(s.replace(old, new))
PY

CRT="$SYS/usr/lib/aarch64-linux-android/$API"
cat > "$WORK/zig-libc.txt" <<EOF
include_dir=$INC
sys_include_dir=$INC
crt_dir=$CRT
msvc_lib_dir=
kernel32_lib_dir=
cc_dir=$CRT
darwin_sdk_dir=
EOF

# --- build da libopentui ---
export ANDROID_NDK_HOME="$NDK" BIONIC_SYSROOT_INC="$INC" ZIG_LIBC="$WORK/zig-libc.txt"
cd packages/native
"$ZIG" build -Dlibrary-target=aarch64-linux-android \
  -Doptimize=ReleaseFast -Dvideo=false --summary all
cp lib/aarch64-linux-android/libopentui.so "$OUT/libopentui.so"
"$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip" "$OUT/libopentui.so"

# --- nosso shim ---
"$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android${API}-clang" \
  -shared -fPIC -O2 -Wall -o "$OUT/opencode-shim.so" \
  "$ROOT/shim/opencode-shim.c" -ldl
"$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip" "$OUT/opencode-shim.so"

cd "$OUT"
sha256sum libopentui.so opencode-shim.so > SHA256SUMS
ls -lh
cat SHA256SUMS
# Prova mínima: só libs bionic, nada de glibc.
if readelf -d libopentui.so | grep -q 'libc\.so\.6\|libpthread\.so\.0'; then
  echo "erro: libopentui linkou glibc" >&2; exit 1
fi
echo "ok: libs nativas Android (opentui $OPENTUI_VERSION) em $OUT"
