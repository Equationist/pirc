#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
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
grep -A1 '^\.data .*g_be, align 4$' "$TMP/be_s390x.pir" | grep -q '^    \.i8 0, 0, 0, 1$'

echo "[c3-pir A2] 6. 16-bit pointer target checks (avr-unknown-elf & msp430-unknown-elf)..."
cat > "$TMP/p16_test.c3" <<'EOF'
module p16_test;
String g_str = "hi";
fn short main() { return (short)g_str.len; }
EOF
"$C3_PIR" --no-stdlib --target=avr-unknown-elf --emit-pir "$TMP/p16_test.c3" -o "$TMP/p16_avr.pir"
"$PIRC" --verify-hir "$TMP/p16_avr.pir"
grep -A3 '^\.type @__c3_slice, layout, size 4, align 1$' "$TMP/p16_avr.pir" | grep -q '^    \.at 2, i16$'
grep -A2 '^\.data .*g_str, align [12]$' "$TMP/p16_avr.pir" | grep -q '^    \.ptr @__c3_str_[0-9]*$'
grep -A2 '^\.data .*g_str, align [12]$' "$TMP/p16_avr.pir" | grep -q '^    \.i8 2, 0$'

"$C3_PIR" --no-stdlib --target=msp430-unknown-elf --emit-pir "$TMP/p16_test.c3" -o "$TMP/p16_msp430.pir"
"$PIRC" --verify-hir "$TMP/p16_msp430.pir"
grep -A3 '^\.type @__c3_slice, layout, size 4, align 2$' "$TMP/p16_msp430.pir" | grep -q '^    \.at 2, i16$'
grep -A2 '^\.data .*g_str, align 2$' "$TMP/p16_msp430.pir" | grep -q '^    \.ptr @__c3_str_[0-9]*$'
grep -A2 '^\.data .*g_str, align 2$' "$TMP/p16_msp430.pir" | grep -q '^    \.i8 2, 0$'

echo "[c3-pir A2] ALL REGRESSION CHECKS PASSED!"
