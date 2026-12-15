#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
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
grep -q '^\.type @__hare_valist_ret, struct$' "$TMP_DIR/reg_a5a_mac.pir"
grep -q '^    \.field va_list$' "$TMP_DIR/reg_a5a_mac.pir"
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

# 3. Unconditional target-agnostic i8/i16/i32 signext/zeroext in HIR (stripped per-target by lower/cabi)
cat > "$TMP_DIR/i32_ext.ha" <<'EOF'
@symbol("c_ext") fn c_ext(a: i32, b: u32, c: int, d: uint, e: rune) i32;
export fn call_ext(a: i32, b: u32, c: int, d: uint, e: rune) u32 = {
	return c_ext(a, b, c, d, e): u32;
};
EOF
"$HARE_PIR" --target=powerpc64le-unknown-linux-gnu --emit-pir "$TMP_DIR/i32_ext.ha" -o "$TMP_DIR/i32_ext_ppc64le.pir"
"$PIRC" --verify-hir "$TMP_DIR/i32_ext_ppc64le.pir"
grep -q '^\.proc extern @c_ext (i32 signext, i32 zeroext, i32 signext, i32 zeroext, i32 zeroext) : i32, cc "c", signext$' "$TMP_DIR/i32_ext_ppc64le.pir"
grep -q 'i32 signext, %p1: i32 zeroext, %p2: i32 signext, %p3: i32 zeroext, %p4: i32 zeroext) : i32, cc "c", zeroext$' "$TMP_DIR/i32_ext_ppc64le.pir"

"$HARE_PIR" --target=aarch64-apple-darwin --emit-pir "$TMP_DIR/i32_ext.ha" -o "$TMP_DIR/i32_ext_a64.pir"
"$PIRC" --verify-hir "$TMP_DIR/i32_ext_a64.pir"
grep -q '^\.proc extern @c_ext (i32 signext, i32 zeroext, i32 signext, i32 zeroext, i32 zeroext) : i32, cc "c", signext$' "$TMP_DIR/i32_ext_a64.pir"
grep -q 'i32 signext, %p1: i32 zeroext, %p2: i32 signext, %p3: i32 zeroext, %p4: i32 zeroext) : i32, cc "c", zeroext$' "$TMP_DIR/i32_ext_a64.pir"
echo "  PASS [target-agnostic i32/u32 signext/zeroext]"

# 4. PIR v1.0.0 feature upgrades: switch .range_s/.range_u, icvt_s/icvt_u, copy.<T>, and structured -g debug info
cat > "$TMP_DIR/pir_v1_upgrades.ha" <<'EOF'
fn classify_i32(x: i32) i32 = {
	let y: i64 = x: i64;
	let z: u32 = x: u32;
	let _ = (y, z);
	return switch (x) {
	case -3, -2, -1 => yield 10;
	case 1, 2, 3, 4 => yield 20;
	case 99 => yield 30;
	case => yield 0;
	};
};

fn classify_rune(r: rune) i32 = {
	return switch (r) {
	case 'a', 'b', 'c', 'd' => yield 1;
	case 'z' => yield 2;
	case => yield 0;
	};
};

export fn main() void = {
	assert(classify_i32(-2) == 10);
	assert(classify_i32(3) == 20);
	assert(classify_i32(99) == 30);
	assert(classify_i32(50) == 0);
	assert(classify_rune('c') == 1);
	assert(classify_rune('z') == 2);
	assert(classify_rune('q') == 0);
};
EOF
"$HARE_PIR" -g --target=aarch64-apple-darwin --emit-pir "$TMP_DIR/pir_v1_upgrades.ha" -o "$TMP_DIR/pir_v1_upgrades.pir"
"$PIRC" --verify-hir "$TMP_DIR/pir_v1_upgrades.pir"
grep -q '^\.dbg_cu !cu0,' "$TMP_DIR/pir_v1_upgrades.pir"
grep -q '^\.dbg_base !dt_i32,' "$TMP_DIR/pir_v1_upgrades.pir"
grep -q '^\.dbg_proc_type !ft_' "$TMP_DIR/pir_v1_upgrades.pir"
grep -q '^\.dbg_proc !sp_' "$TMP_DIR/pir_v1_upgrades.pir"
grep -q ', !dbg !sp_' "$TMP_DIR/pir_v1_upgrades.pir"
grep -q '^\.dbg_var !dv_' "$TMP_DIR/pir_v1_upgrades.pir"
grep -q '^    \.dbg_declare !dv_' "$TMP_DIR/pir_v1_upgrades.pir"
grep -q '^    \.loc 1, .*, scope !sp_' "$TMP_DIR/pir_v1_upgrades.pir"
grep -q '^[[:space:]]*\.range_s -3, -1,' "$TMP_DIR/pir_v1_upgrades.pir"
grep -q '^[[:space:]]*\.range_s 1, 4,' "$TMP_DIR/pir_v1_upgrades.pir"
grep -q '^[[:space:]]*\.range_u 97, 100,' "$TMP_DIR/pir_v1_upgrades.pir"
grep -q 'icvt_s\.i64' "$TMP_DIR/pir_v1_upgrades.pir"
grep -q 'copy\.i32' "$TMP_DIR/pir_v1_upgrades.pir"
"$HARE_PIR" --pirc="$PIRC" --interp -O0 "$TMP_DIR/pir_v1_upgrades.ha"
"$HARE_PIR" --pirc="$PIRC" --interp -O2 "$TMP_DIR/pir_v1_upgrades.ha"
"$HARE_PIR" --pirc="$PIRC" -g --target=aarch64-apple-darwin -O0 "$TMP_DIR/pir_v1_upgrades.ha" -o "$TMP_DIR/pir_v1_upgrades_o0"
"$TMP_DIR/pir_v1_upgrades_o0"
"$HARE_PIR" --pirc="$PIRC" -g --target=aarch64-apple-darwin -O2 "$TMP_DIR/pir_v1_upgrades.ha" -o "$TMP_DIR/pir_v1_upgrades_o2"
"$TMP_DIR/pir_v1_upgrades_o2"
echo "  PASS [PIR v1.0.0 switch ranges + icvt + copy + structured -g debug info]"

echo "[hare-pir A5a] All Track A5a regressions PASSED."
