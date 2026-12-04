#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause
#
# Regression test runner for Track A5a fixes in hare-pir.

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
PIRC="${PIRC:-$ROOT/build/pirc}"
HARE_PIR="${HARE_PIR:-$ROOT/frontends/hare-pir/bin/hare-pir}"
TMP_DIR="$ROOT/frontends/hare-pir/build/test_out/reg_a5a"
mkdir -p "$TMP_DIR"

echo "[hare-pir A5a] Running Track A5a regression tests..."

# 1. Tagged union align > 16, valist return (retbuf(@__hare_valist_ret)), @test macOS section
"$HARE_PIR" --target=aarch64-apple-darwin --emit-pir -T "$ROOT/frontends/hare-pir/tests/reg_a5a_hare_fixes.ha" -o "$TMP_DIR/reg_a5a_mac.pir"
"$PIRC" --verify-hir "$TMP_DIR/reg_a5a_mac.pir"
grep -q 'type @__hare_valist_ret = { va_list }' "$TMP_DIR/reg_a5a_mac.pir"
grep -q 'retbuf(@__hare_valist_ret)' "$TMP_DIR/reg_a5a_mac.pir"
grep -q 'section "__DATA,__hare_tests"' "$TMP_DIR/reg_a5a_mac.pir"

# Native Mach-O object + executable with @test + over-aligned tagged union + valist return
"$HARE_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin -T -c -O2 "$ROOT/frontends/hare-pir/tests/reg_a5a_hare_fixes.ha" -o "$TMP_DIR/reg_a5a_mac.o"
"$HARE_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin -O0 "$ROOT/frontends/hare-pir/tests/reg_a5a_hare_fixes.ha" -o "$TMP_DIR/reg_a5a_o0"
"$TMP_DIR/reg_a5a_o0"
"$HARE_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin -O2 "$ROOT/frontends/hare-pir/tests/reg_a5a_hare_fixes.ha" -o "$TMP_DIR/reg_a5a_o2"
"$TMP_DIR/reg_a5a_o2"
echo "  PASS [over-aligned tagged union + valist retbuf + macOS @test section]"

# 2. Linux ELF @test section preserved
"$HARE_PIR" --target=x86_64-unknown-linux-gnu --emit-pir -T "$ROOT/frontends/hare-pir/tests/reg_a5a_hare_fixes.ha" -o "$TMP_DIR/reg_a5a_linux.pir"
"$PIRC" --verify-hir "$TMP_DIR/reg_a5a_linux.pir"
grep -q 'section "\.data\.hare_test_array"' "$TMP_DIR/reg_a5a_linux.pir"
echo "  PASS [Linux ELF @test section]"

# 3. powerpc64le i32/u32/int/uint/rune signext/zeroext
cat > "$TMP_DIR/i32_ext.ha" <<'EOF'
@symbol("c_ext") fn c_ext(a: i32, b: u32, c: int, d: uint, e: rune) i32;
export fn call_ext(a: i32, b: u32, c: int, d: uint, e: rune) u32 = {
	return c_ext(a, b, c, d, e): u32;
};
EOF
"$HARE_PIR" --target=powerpc64le-unknown-linux-gnu --emit-pir "$TMP_DIR/i32_ext.ha" -o "$TMP_DIR/i32_ext_ppc64le.pir"
"$PIRC" --verify-hir "$TMP_DIR/i32_ext_ppc64le.pir"
grep -q 'extern func @c_ext(i32 signext, i32 zeroext, i32 signext, i32 zeroext, i32 zeroext) -> i32 cc "c" signext' "$TMP_DIR/i32_ext_ppc64le.pir"
grep -q 'i32 signext, %p1: i32 zeroext, %p2: i32 signext, %p3: i32 zeroext, %p4: i32 zeroext) -> i32 cc "c" zeroext' "$TMP_DIR/i32_ext_ppc64le.pir"

"$HARE_PIR" --target=aarch64-apple-darwin --emit-pir "$TMP_DIR/i32_ext.ha" -o "$TMP_DIR/i32_ext_a64.pir"
"$PIRC" --verify-hir "$TMP_DIR/i32_ext_a64.pir"
grep -q 'extern func @c_ext(i32, i32, i32, i32, i32) -> i32 cc "c"$' "$TMP_DIR/i32_ext_a64.pir"
echo "  PASS [powerpc64le i32/u32 signext/zeroext]"

echo "[hare-pir A5a] All Track A5a regressions PASSED."
