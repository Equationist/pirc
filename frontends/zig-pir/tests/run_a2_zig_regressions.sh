#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Regression test runner for Track Fix_A2_zig_c3 (zig-pir).

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
PIRC="${PIRC:-$ROOT/build/pirc-san}"
ZIG_PIR="${ZIG_PIR:-$ROOT/frontends/zig-pir/bin/zig-pir}"
SRC="$ROOT/frontends/zig-pir/tests/regression_a2_zig.zig"
TMP="$ROOT/frontends/zig-pir/build/test_out_a2"
mkdir -p "$TMP"

echo "[zig-pir A2] 1. Emit PIR & verify HIR (aarch64-apple-darwin)..."
"$ZIG_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin --emit-pir "$SRC" -o "$TMP/reg_arm64.pir"
"$PIRC" --verify-hir "$TMP/reg_arm64.pir"

echo "[zig-pir A2] 2. Check exported UAV symbol and C ABI signext/zeroext in PIR..."
grep -q '^\.rodata export @a2_exported_uav, align 4$' "$TMP/reg_arm64.pir"
grep -q '^\.proc export @a2_c_abi_ext (%p0: i8 signext, %p1: i8 zeroext, %p2: i16 signext, %p3: i16 zeroext, %p4: i8 zeroext) : i8, cc "c", signext' "$TMP/reg_arm64.pir"

echo "[zig-pir A2] 3. Check fmin/fmax emitted for float @min/@max..."
grep -q 'fmin\.f64' "$TMP/reg_arm64.pir"
grep -q 'fmax\.f64' "$TMP/reg_arm64.pir"

echo "[zig-pir A2] 4. LIR interpreter (-O0 and -O2)..."
"$PIRC" --interp -O0 "$TMP/reg_arm64.pir"
"$PIRC" --interp -O2 "$TMP/reg_arm64.pir"

echo "[zig-pir A2] 5. Native ARM64 execution (-O0 and -O2)..."
"$ZIG_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin -O0 "$SRC" -o "$TMP/reg_arm64_o0"
"$TMP/reg_arm64_o0"
"$ZIG_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin -O2 "$SRC" -o "$TMP/reg_arm64_o2"
"$TMP/reg_arm64_o2"

if arch -x86_64 /usr/bin/true 2>/dev/null; then
    echo "[zig-pir A2] 6. Native x86_64 execution (-O2 via Rosetta)..."
    "$ZIG_PIR" --pirc="$PIRC" --target=x86_64-apple-darwin -O2 "$SRC" -o "$TMP/reg_x64_o2"
    arch -x86_64 "$TMP/reg_x64_o2"
fi

echo "[zig-pir A2] 7. Cross-target big-endian HIR verification (s390x-unknown-linux-gnu)..."
"$ZIG_PIR" --pirc="$PIRC" --target=s390x-unknown-linux-gnu --emit-pir "$SRC" -o "$TMP/reg_s390x.pir"
"$PIRC" --verify-hir "$TMP/reg_s390x.pir"
grep -q '^\.proc export @a2_c_abi_ext (%p0: i8 signext, %p1: i8 zeroext, %p2: i16 signext, %p3: i16 zeroext, %p4: i8 zeroext) : i8, cc "c", signext' "$TMP/reg_s390x.pir"
grep -q '^\.rodata export @a2_exported_uav, align 4$' "$TMP/reg_s390x.pir"

echo "[zig-pir A2] ALL REGRESSION CHECKS PASSED!"
