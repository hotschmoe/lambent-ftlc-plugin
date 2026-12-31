#!/usr/bin/env bash
# End-to-end smoke test for `lambent-cxx` (FTLC + Lambent plugin).
# Uses `LAMBENT_BIN` if set and executable; otherwise falls back to `tests/mock_lambent.py`
# so anyone can verify the full FTLC plugin pipeline with zero external dependencies.
#
# Usage:
#   ./tests/smoke_test.sh [path/to/lambent-cxx]
set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
COMPILER="${1:-$REPO_DIR/lambent-cxx}"

if [ ! -x "$COMPILER" ]; then
  echo "smoke_test.sh: compiler not found at $COMPILER (run ./build.sh first)" >&2
  exit 1
fi

if [ -z "${LAMBENT_BIN:-}" ]; then
  export LAMBENT_BIN="$REPO_DIR/tests/mock_lambent.py"
  MODE="mock"
else
  MODE="real ($LAMBENT_BIN)"
fi

WORK_DIR="$(mktemp -d)"
TMP_ISOLATED="$WORK_DIR/plugin_tmp"
mkdir -p "$TMP_ISOLATED"
trap 'rm -rf -- "$WORK_DIR"' EXIT

echo "[smoke] compiler : $COMPILER ($("$COMPILER" --version))"
echo "[smoke] backend  : $MODE"

# 1. Verify plugin registration
PLUGINS="$("$COMPILER" --plugins)"
case "$PLUGINS" in
  *"lambent"*) echo "[1/5] --plugins registration PASS" ;;
  *) echo "[1/5] FAIL: lambent missing from --plugins" >&2; exit 1 ;;
esac

# 2. Positive showcase: __import("math_kernels.lmb") + inline lambent`...`
TMPDIR="$TMP_ISOLATED" FTLC_NOCACHE=1 "$COMPILER" -std=c++23 -O3 -ffp-contract=off -Wall -Werror \
  "$REPO_DIR/examples/inline_and_import.cpp" -o "$WORK_DIR/inline_and_import"
OUT_JSON="$("$WORK_DIR/inline_and_import")"
case "$OUT_JSON" in
  *'"ok":true'*) echo "[2/5] inline + __import build & run PASS: $OUT_JSON" ;;
  *) echo "[2/5] FAIL: unexpected output: $OUT_JSON" >&2; exit 1 ;;
esac

# 3. Multi-module __import isolation (two .lmb modules in one TU, zero _lb_detail symbol collision)
cat > "$WORK_DIR/mod_b.lmb" <<'EOF'
fn scale2(x: i64) -> i64 { x * 2 }
EOF
cat > "$WORK_DIR/multi_mod.cpp" <<EOF
#include <cstdio>
__import("$REPO_DIR/examples/math_kernels.lmb");
__import("$WORK_DIR/mod_b.lmb");
int main() {
    const long long a = lambent::math_kernels::horner_cubic(3);
    const long long b = lambent::mod_b::scale2(21);
    std::printf("a=%lld b=%lld\n", a, b);
    return (a == 98 && b == 42) ? 0 : 1;
}
EOF
TMPDIR="$TMP_ISOLATED" FTLC_NOCACHE=1 "$COMPILER" -std=c++23 -O3 -Wall -Werror \
  "$WORK_DIR/multi_mod.cpp" -o "$WORK_DIR/multi_mod"
MULTI_OUT="$("$WORK_DIR/multi_mod")"
echo "[3/5] multi-module __import isolation PASS: $MULTI_OUT"

# 4. Negative FTLC line:col diagnostics (both __import and inline literal)
set +e
DIAG_IMP="$(TMPDIR="$TMP_ISOLATED" FTLC_NOCACHE=1 "$COMPILER" -std=c++23 "$REPO_DIR/examples/bad_import_diag.cpp" -o "$WORK_DIR/bad1" 2>&1)"
RC_IMP=$?
DIAG_INL="$(TMPDIR="$TMP_ISOLATED" FTLC_NOCACHE=1 "$COMPILER" -std=c++23 "$REPO_DIR/examples/bad_inline_diag.cpp" -o "$WORK_DIR/bad2" 2>&1)"
RC_INL=$?
set -e

if [ "$RC_IMP" -eq 0 ] || ! printf '%s' "$DIAG_IMP" | grep -q "bad_import.lmb:3:17"; then
  echo "[4/5] FAIL: provider diagnostic did not map to bad_import.lmb:3:17 (rc=$RC_IMP):" >&2
  printf '%s\n' "$DIAG_IMP" >&2
  exit 1
fi
if [ "$RC_INL" -eq 0 ] || ! printf '%s' "$DIAG_INL" | grep -q "bad_inline_diag.cpp:6:17"; then
  echo "[4/5] FAIL: inline diagnostic did not map to bad_inline_diag.cpp:6:17 (rc=$RC_INL):" >&2
  printf '%s\n' "$DIAG_INL" >&2
  exit 1
fi
echo "[4/5] native FTLC line:col diagnostics PASS (bad_import.lmb:3:17, bad_inline_diag.cpp:6:17)"

# 5. Zero temp directory leaks
LEAKS="$(find "$TMP_ISOLATED" -maxdepth 1 -name 'ftlc_lmb_*' | wc -l | tr -d ' ')"
if [ "$LEAKS" -ne 0 ]; then
  echo "[5/5] FAIL: leaked $LEAKS temp dirs under $TMP_ISOLATED" >&2
  exit 1
fi
echo "[5/5] zero temp directory leaks PASS (0 leaked)"
echo "[smoke] ALL CHECKS PASSED!"
