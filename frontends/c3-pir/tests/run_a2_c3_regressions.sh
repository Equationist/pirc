#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause
#
# Regression test runner for Track Fix_A2_zig_c3 (c3-pir).

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
PIRC="${PIRC:-$ROOT/build/pirc-san}"
C3_PIR="${C3_PIR:-$ROOT/frontends/c3-pir/bin/c3-pir}"
SRC="$ROOT/frontends/c3-pir/tests/regression_a2_c3.c3"
TMP="$ROOT/frontends/c3-pir/build/test_out_a2"
mkdir -p "$TMP"

echo "[c3-pir A2] 1. Emit PIR & verify HIR (aarch64-apple-darwin)..."
"$C3_PIR" --no-stdlib --target=aarch64-apple-darwin --emit-pir "$SRC" -o "$TMP/reg_arm64.pir"
"$PIRC" --verify-hir "$TMP/reg_arm64.pir"

echo "[c3-pir A2] 2. LIR interpreter (-O0 and -O2)..."
"$PIRC" --interp -O0 "$TMP/reg_arm64.pir"
"$PIRC" --interp -O2 "$TMP/reg_arm64.pir"

echo "[c3-pir A2] 3. Native ARM64 execution (-O0 and -O2)..."
"$C3_PIR" --no-stdlib --pirc="$PIRC" --target=aarch64-apple-darwin -O0 "$SRC" -o "$TMP/reg_arm64_o0"
"$TMP/reg_arm64_o0"
"$C3_PIR" --no-stdlib --pirc="$PIRC" --target=aarch64-apple-darwin -O2 "$SRC" -o "$TMP/reg_arm64_o2"
"$TMP/reg_arm64_o2"

if arch -x86_64 /usr/bin/true 2>/dev/null; then
    echo "[c3-pir A2] 4. Native x86_64 execution (-O2 via Rosetta)..."
    "$C3_PIR" --no-stdlib --pirc="$PIRC" --target=x86_64-apple-darwin -O2 "$SRC" -o "$TMP/reg_x64_o2"
    arch -x86_64 "$TMP/reg_x64_o2"
fi

echo "[c3-pir A2] 5. Big-endian static data & bitstruct check (s390x-unknown-linux-gnu)..."
cat > "$TMP/be_test.c3" <<'EOF'
module be_test;
int g_be = 1;
fn int main() { return g_be; }
EOF
"$C3_PIR" --no-stdlib --target=s390x-unknown-linux-gnu --emit-pir "$TMP/be_test.c3" -o "$TMP/be_s390x.pir"
"$PIRC" --verify-hir "$TMP/be_s390x.pir"
# Big-endian 1 (i32) must be bytes 0, 0, 0, 1 (NOT 1, 0, 0, 0)!
grep -q 'g_be = global align 4 { i8 0, i8 0, i8 0, i8 1 }' "$TMP/be_s390x.pir"

echo "[c3-pir A2] 6. 16-bit pointer target checks (avr-unknown-elf & msp430-unknown-elf)..."
cat > "$TMP/p16_test.c3" <<'EOF'
module p16_test;
String g_str = "hi";
fn short main() { return (short)g_str.len; }
EOF
"$C3_PIR" --no-stdlib --target=avr-unknown-elf --emit-pir "$TMP/p16_test.c3" -o "$TMP/p16_avr.pir"
"$PIRC" --verify-hir "$TMP/p16_avr.pir"
grep -q 'type @__c3_slice = layout(size 4, align 1) { @0: ptr, @2: i16 }' "$TMP/p16_avr.pir"
grep -q 'g_str = global align [12] { ptr @__c3_str_[0-9]*, i8 2, i8 0 }' "$TMP/p16_avr.pir"

"$C3_PIR" --no-stdlib --target=msp430-unknown-elf --emit-pir "$TMP/p16_test.c3" -o "$TMP/p16_msp430.pir"
"$PIRC" --verify-hir "$TMP/p16_msp430.pir"
grep -q 'type @__c3_slice = layout(size 4, align 2) { @0: ptr, @2: i16 }' "$TMP/p16_msp430.pir"
grep -q 'g_str = global align 2 { ptr @__c3_str_[0-9]*, i8 2, i8 0 }' "$TMP/p16_msp430.pir"

echo "[c3-pir A2] ALL REGRESSION CHECKS PASSED!"
