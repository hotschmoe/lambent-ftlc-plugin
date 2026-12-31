#!/usr/bin/env bash
# Reproducible out-of-tree builder for `lambent-cxx` (FTLC 0.5.10+ with the Lambent plugin).
# Stages generated artifacts and `ftlc_plugins.inc` strictly outside `$FTLC_DIR` so tracked
# files inside `$FTLC_DIR` are never modified.
#
# Usage:
#   ./build.sh [--clean]
#
# Environment overrides:
#   FTLC_DIR               Path to FTLC source tree (required if not ./ftlc or ../ftlc)
#   FTLC                   Path to installed `ftlc` binary (default: `ftlc` on PATH)
#   LAMBENT_BIN            Optional default `lambent` binary baked into plugin (still overridable at runtime via LAMBENT_BIN)
#   OUT_BIN                Output compiler path (default: ./lambent-cxx)
#   FTLC_LAMBENT_BUILD_DIR Cache directory for mkembed/mkimage/rtmemo (default: ${XDG_CACHE_HOME:-$HOME/.cache}/lambent_ftlc_build)
set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
if [ -n "${FTLC_DIR:-}" ]; then
  FTLC_SRC="$FTLC_DIR"
elif [ -d "$REPO_DIR/ftlc/src" ]; then
  FTLC_SRC="$REPO_DIR/ftlc"
elif [ -d "$REPO_DIR/../ftlc/src" ]; then
  FTLC_SRC="$REPO_DIR/../ftlc"
else
  echo "build.sh: set FTLC_DIR to an FTLC source checkout (e.g., ftlc-0.5.10)" >&2
  exit 1
fi

FTLC_BIN="$(command -v "${FTLC:-ftlc}" 2>/dev/null || true)"
if [ -z "$FTLC_BIN" ] || [ ! -x "$FTLC_BIN" ]; then
  echo "build.sh: ftlc binary not found (install ftlc or set FTLC=/path/to/ftlc)" >&2
  exit 1
fi
case "$FTLC_BIN" in
  /*) ;;
  *) FTLC_BIN="$PWD/$FTLC_BIN" ;;
esac

if [ ! -d "$FTLC_SRC/src" ] || [ ! -f "$FTLC_SRC/src/unity.cpp" ]; then
  echo "build.sh: invalid FTLC_DIR (missing src/unity.cpp): $FTLC_SRC" >&2
  exit 1
fi

LAMBENT_BIN="${LAMBENT_BIN:-}"
OUT_BIN="${OUT_BIN:-$REPO_DIR/lambent-cxx}"
case "$OUT_BIN" in
  /*) ;;
  *) OUT_BIN="$PWD/$OUT_BIN" ;;
esac
BUILD_CACHE_ROOT="${FTLC_LAMBENT_BUILD_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}/lambent_ftlc_build}"

CLEAN=0
while [ "$#" -gt 0 ]; do
  case "$1" in
    --clean) CLEAN=1; shift ;;
    -h|--help)
      sed -n '2,14p' "$0"
      exit 0
      ;;
    *)
      echo "build.sh: unknown argument: $1" >&2
      exit 2
      ;;
  esac
done

FLAGS="-std=c++23 -O3"
STATIC="-static"
SKIP=""
case "$(uname -s)-$(uname -m)" in
  Linux-x86_64)  TARGET="x64-linux" ;;
  Linux-aarch64) TARGET="a64-linux"; SKIP="simd"; STATIC=""; FLAGS="$FLAGS -DFTL_ARCH_A64 -DFTL_OS_LINUX -fsigned-char" ;;
  Darwin-arm64)  TARGET="a64-macos"; SKIP="simd"; STATIC=""; FLAGS="$FLAGS -DFTL_ARCH_A64 -DFTL_OS_MACOS" ;;
  *)
    echo "build.sh: unsupported host $(uname -s)-$(uname -m) (supported: x86_64-linux, aarch64-linux, arm64-macos)" >&2
    exit 1
    ;;
esac

sha256_str() {
  if command -v sha256sum >/dev/null 2>&1; then
    printf '%s' "$1" | sha256sum | cut -c1-64
  else
    printf '%s' "$1" | shasum -a 256 | cut -c1-64
  fi
}

sha256_file() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$1" | cut -c1-64
  else
    shasum -a 256 "$1" | cut -c1-64
  fi
}

FTLC_REAL="$(cd "$FTLC_SRC" && pwd -P)"
FTLC_KEY="$(sha256_str "${FTLC_REAL}:${TARGET}" | cut -c1-16)"

mkdir -p "$BUILD_CACHE_ROOT"
STAGE_DIR="$(mktemp -d "$BUILD_CACHE_ROOT/stage.XXXXXX")"
TMP_OUT=""
cleanup() {
  if [ -n "${TMP_OUT:-}" ] && [ -e "$TMP_OUT" ]; then
    rm -f -- "$TMP_OUT"
  fi
  if [ -n "${STAGE_DIR:-}" ] && [ -d "$STAGE_DIR" ]; then
    rm -rf -- "$STAGE_DIR"
  fi
}
trap cleanup EXIT

# Stage ftlc_plugins.inc ahead of -Iplugins so $FTLC_DIR/plugins/ftlc_plugins.inc is never touched.
STAGE_INC="$STAGE_DIR/inc"
mkdir -p "$STAGE_INC"
cat > "$STAGE_INC/ftlc_plugins.inc" <<'EOF'
#include "data/json.cpp"
#include "data/csv.cpp"
#include "data/toml.cpp"
#include "sql/sql.cpp"
#include "regex/re.cpp"
#include "si/si.cpp"
#include "soa/soa.cpp"
#include "layout/layout.cpp"
#include "lambent_plugin.cpp"
EOF

if [ "$CLEAN" -eq 1 ]; then
  BUILD_DIR="$STAGE_DIR/clean_build"
else
  BUILD_DIR="$BUILD_CACHE_ROOT/$FTLC_KEY"
fi
GEN_DIR="$BUILD_DIR/gen"
mkdir -p "$GEN_DIR"

cd "$FTLC_REAL"

DEF_BIN_FLAG="-DFTLC_LAMBENT_DEFAULT_BIN=\"$LAMBENT_BIN\""

if [ ! -x "$BUILD_DIR/mkembed" ] || [ src/tools/mkembed.cpp -nt "$BUILD_DIR/mkembed" ]; then
  "$FTLC_BIN" $FLAGS src/tools/mkembed.cpp -o "$BUILD_DIR/mkembed"
fi
"$BUILD_DIR/mkembed" src "$GEN_DIR" "$TARGET"

if [ ! -x "$BUILD_DIR/mkimage" ] || [ src/tools/mkimage.cpp -nt "$BUILD_DIR/mkimage" ] || [ "$GEN_DIR/ftlc_src_digest.h" -nt "$BUILD_DIR/mkimage" ]; then
  "$FTLC_BIN" $FLAGS -Isrc "-I$GEN_DIR" src/tools/mkimage.cpp -o "$BUILD_DIR/mkimage"
fi
if [ ! -f "$GEN_DIR/libimage_embed.cpp" ] || [ "$BUILD_DIR/mkimage" -nt "$GEN_DIR/libimage_embed.cpp" ]; then
  "$BUILD_DIR/mkimage" "$GEN_DIR/libimage.bin" "$GEN_DIR/libimage_embed.cpp"
fi

MEMO=""
compile_bin() {
  local out_path="$1"
  "$FTLC_BIN" $FLAGS $MEMO -DFTLC_PLUGINS "$DEF_BIN_FLAG" \
    "-I$STAGE_INC" -Isrc -Iplugins "-I$REPO_DIR" "-I$GEN_DIR" \
    src/unity.cpp $STATIC -o "$out_path"
}

DIGEST="$(cut -d '"' -f 2 "$GEN_DIR/ftlc_src_digest.h")"
if ! grep -q "rtmemo_digest\[\] = \"$DIGEST\"" "$GEN_DIR/rtmemo.inc" 2>/dev/null; then
  echo "[build] cold bootstrap: building stage1 + recording rtmemo..."
  STAGE1_BIN="$STAGE_DIR/stage1"
  RTMEMO_DIR="$STAGE_DIR/rtmemo"
  mkdir -p "$RTMEMO_DIR"
  compile_bin "$STAGE1_BIN"
  n=0
  for f in src/tools/train/*.c src/tools/train/*.cpp; do
    base="${f##*/}"
    case "$base" in
      "${SKIP}.c" | "${SKIP}.cpp") continue ;;
    esac
    for o in -O0 -O3; do
      n=$((n + 1))
      mkdir -p "$RTMEMO_DIR/$n"
      (cd "$RTMEMO_DIR" && FTLC_RTMEMO_RECORD="$RTMEMO_DIR/$n" FTLC_NOCACHE=1 "$STAGE1_BIN" $o "$FTLC_REAL/$f" -o /dev/null)
    done
  done
  "$BUILD_DIR/mkembed" --rtmemo "$RTMEMO_DIR" "$GEN_DIR"
fi

MEMO="-DFTLC_RTMEMO_IMAGE=$(sha256_file "$GEN_DIR/rtmemo.inc")"
STAGE_OUT="$STAGE_DIR/lambent-cxx"
compile_bin "$STAGE_OUT"

PLUGINS_OUT="$("$STAGE_OUT" --plugins)"
case "$PLUGINS_OUT" in
  *lambent*) ;;
  *)
    echo "[build] ERROR: 'lambent' missing from --plugins output: $PLUGINS_OUT" >&2
    exit 1
    ;;
esac

OUT_DIR="$(dirname "$OUT_BIN")"
mkdir -p "$OUT_DIR"
TMP_OUT="$OUT_DIR/.lambent-cxx.tmp.$$"
cp -f -- "$STAGE_OUT" "$TMP_OUT"
chmod 0755 "$TMP_OUT"
mv -f -- "$TMP_OUT" "$OUT_BIN"
TMP_OUT=""

echo "[build] built $OUT_BIN ($("$OUT_BIN" --version))"
echo "[build] --plugins:"
printf '%s\n' "$PLUGINS_OUT"
