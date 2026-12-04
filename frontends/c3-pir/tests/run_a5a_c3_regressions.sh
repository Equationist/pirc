#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause
#
# Regression test runner for Track A5a fixes in c3-pir.

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
PIRC="${PIRC:-$ROOT/build/pirc}"
C3_PIR="${C3_PIR:-$ROOT/frontends/c3-pir/bin/c3-pir}"
SRC="$ROOT/frontends/c3-pir/tests/regression_a5a_c3.c3"
TMP="$ROOT/frontends/c3-pir/build/test_out_a5a"
mkdir -p "$TMP"

echo "[c3-pir A5a] 1. Core runtime regressions (ptr<->int, int_to_bool, >64b char[] bitstruct, ptr atomic_rmw)..."
"$C3_PIR" --no-stdlib --target=aarch64-apple-darwin --emit-pir "$SRC" -o "$TMP/reg_a5a.pir"
"$PIRC" --verify-hir "$TMP/reg_a5a.pir"
grep -q 'g_bool_42 = global align 1 { i8 1 }' "$TMP/reg_a5a.pir"
grep -q 'g_bool_neg = global align 1 { i8 1 }' "$TMP/reg_a5a.pir"
grep -q 'atomic_rmw\.add\.i64' "$TMP/reg_a5a.pir"
grep -q 'atomic_rmw\.sub\.i64' "$TMP/reg_a5a.pir"
"$PIRC" --interp -O0 "$TMP/reg_a5a.pir"
"$PIRC" --interp -O2 "$TMP/reg_a5a.pir"

if [ "$(uname -s)" = "Darwin" ] && [ "$(uname -m)" = "arm64" ]; then
    "$C3_PIR" --no-stdlib --pirc="$PIRC" --target=aarch64-apple-darwin -O2 "$SRC" -o "$TMP/reg_a5a_arm64"
    "$TMP/reg_a5a_arm64"
fi

echo "[c3-pir A5a] 2. Extern global @align(64) emits ', align 64'..."
cat > "$TMP/ext_align.c3" <<'EOF'
module ext_align;
extern int ext_aligned_var @align(64);
fn int read_ext() { return ext_aligned_var; }
EOF
"$C3_PIR" --no-stdlib --no-entry --no-strip-unused --target=aarch64-apple-darwin --emit-pir "$TMP/ext_align.c3" -o "$TMP/ext_align.pir"
"$PIRC" --verify-hir "$TMP/ext_align.pir"
grep -q 'extern @ext_aligned_var = global i32, align 64' "$TMP/ext_align.pir"

echo "[c3-pir A5a] 3. i32/u32 signext/zeroext on powerpc64le, s390x, sparc64..."
cat > "$TMP/i32_ext.c3" <<'EOF'
module i32_ext;
extern fn int ext_fn(int a, uint b);
fn uint caller(int x, uint y) { return (uint)ext_fn(x, y); }
EOF
for tgt in powerpc64le-unknown-linux-gnu s390x-unknown-linux-gnu sparc64-unknown-linux-gnu; do
    "$C3_PIR" --no-stdlib --no-entry --no-strip-unused --target="$tgt" --emit-pir "$TMP/i32_ext.c3" -o "$TMP/i32_ext_${tgt}.pir"
    "$PIRC" --verify-hir "$TMP/i32_ext_${tgt}.pir"
    grep -q 'extern func @ext_fn(%p0: i32 signext, %p1: i32 zeroext) -> i32 cc "c" signext' "$TMP/i32_ext_${tgt}.pir"
    grep -q 'i32 signext,.*i32 zeroext) -> i32 cc "c" zeroext' "$TMP/i32_ext_${tgt}.pir"
done
"$C3_PIR" --no-stdlib --no-entry --no-strip-unused --target=aarch64-apple-darwin --emit-pir "$TMP/i32_ext.c3" -o "$TMP/i32_ext_a64.pir"
"$PIRC" --verify-hir "$TMP/i32_ext_a64.pir"
grep -q 'extern func @ext_fn(%p0: i32, %p1: i32) -> i32 cc "c"$' "$TMP/i32_ext_a64.pir"

echo "[c3-pir A5a] 4. 16-bit target variadic promotion (i8->i16, i16 stays i16)..."
cat > "$TMP/va16.c3" <<'EOF'
module va16;
extern fn short c_var(short n, ...);
fn short call_va(ichar a, short b) { return c_var(2, a, b); }
EOF
for tgt in avr-unknown-elf msp430-unknown-elf; do
    "$C3_PIR" --no-stdlib --no-entry --no-strip-unused --target="$tgt" --emit-pir "$TMP/va16.c3" -o "$TMP/va16_${tgt}.pir"
    "$PIRC" --verify-hir "$TMP/va16_${tgt}.pir"
    grep -q 'sext\.i16' "$TMP/va16_${tgt}.pir"
    ! grep -q 'sext\.i32' "$TMP/va16_${tgt}.pir"
done

echo "[c3-pir A5a] 5. Big-endian Linux \$feat(BIG_ENDIAN) & compile-time endianness..."
cat > "$TMP/be_feat.c3" <<'EOF'
module be_feat;
fn int check_be() {
    $if $feat(BIG_ENDIAN):
        $if $feat(LITTLE_ENDIAN):
            return 2;
        $else
            return 1;
        $endif
    $else
        return 0;
    $endif
}
fn int main() { return check_be() == 1 ? 0 : 1; }
EOF
for tgt in s390x-unknown-linux-gnu sparc64-unknown-linux-gnu; do
    "$C3_PIR" --no-stdlib --target="$tgt" --emit-pir "$TMP/be_feat.c3" -o "$TMP/be_feat_${tgt}.pir"
    "$PIRC" --verify-hir "$TMP/be_feat_${tgt}.pir"
    "$PIRC" --target="$tgt" --interp "$TMP/be_feat_${tgt}.pir"
done

echo "[c3-pir A5a] ALL REGRESSION CHECKS PASSED!"
