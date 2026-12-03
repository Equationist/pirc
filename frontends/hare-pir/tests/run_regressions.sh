#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
PIRC="${PIRC:-$ROOT/build/pirc}"
HARE_PIR="${HARE_PIR:-$ROOT/frontends/hare-pir/bin/hare-pir}"
TMP_DIR="$ROOT/frontends/hare-pir/build/test_out/reg_a3"
mkdir -p "$TMP_DIR"

echo "[hare-pir] Running Track A3 regression tests..."

# 1. Core regression suite: verify-hir + interp (-O0, -O2) + native arm64 (-O0, -O2)
"$HARE_PIR" --target=aarch64-apple-darwin --emit-pir "$ROOT/frontends/hare-pir/tests/reg_a3_hare_fixes.ha" -o "$TMP_DIR/reg_a3_hare_fixes.pir"
"$PIRC" --verify-hir "$TMP_DIR/reg_a3_hare_fixes.pir"
"$HARE_PIR" --pirc="$PIRC" --interp -O0 "$ROOT/frontends/hare-pir/tests/reg_a3_hare_fixes.ha"
"$HARE_PIR" --pirc="$PIRC" --interp -O2 "$ROOT/frontends/hare-pir/tests/reg_a3_hare_fixes.ha"
"$HARE_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin -O0 "$ROOT/frontends/hare-pir/tests/reg_a3_hare_fixes.ha" -o "$TMP_DIR/reg_a3_hare_fixes_o0"
"$TMP_DIR/reg_a3_hare_fixes_o0"
"$HARE_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin -O2 "$ROOT/frontends/hare-pir/tests/reg_a3_hare_fixes.ha" -o "$TMP_DIR/reg_a3_hare_fixes_o2"
"$TMP_DIR/reg_a3_hare_fixes_o2"
echo "  PASS [reg_a3_hare_fixes]"

# 2. C variadic typed immediate + promotion test: verify-hir + native arm64 (-O0, -O2)
"$HARE_PIR" --target=aarch64-apple-darwin --emit-pir "$ROOT/frontends/hare-pir/tests/reg_a3_cvar.ha" -o "$TMP_DIR/reg_a3_cvar.pir"
"$PIRC" --verify-hir "$TMP_DIR/reg_a3_cvar.pir"
"$HARE_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin -O0 "$ROOT/frontends/hare-pir/tests/reg_a3_cvar.ha" -o "$TMP_DIR/reg_a3_cvar_o0"
"$TMP_DIR/reg_a3_cvar_o0"
"$HARE_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin -O2 "$ROOT/frontends/hare-pir/tests/reg_a3_cvar.ha" -o "$TMP_DIR/reg_a3_cvar_o2"
"$TMP_DIR/reg_a3_cvar_o2"
echo "  PASS [reg_a3_cvar]"

# 3. append(s, [1, 2, 3...], 1)! must abort cleanly (non-zero exit)
"$HARE_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin -O0 "$ROOT/frontends/hare-pir/tests/reg_a3_append_oob.ha" -o "$TMP_DIR/reg_a3_append_oob"
if "$TMP_DIR/reg_a3_append_oob" 2>/dev/null; then
    echo "  FAIL [reg_a3_append_oob]: expected abort but exited 0"
    exit 1
fi
echo "  PASS [reg_a3_append_oob]"

echo "[hare-pir] All Track A3 regressions PASSED."
