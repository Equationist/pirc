#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Regression test runner for Track Fix_A5b (zig-pir).

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
PIRC="${PIRC:-$ROOT/build/pirc}"
ZIG_PIR="${ZIG_PIR:-$ROOT/frontends/zig-pir/bin/zig-pir}"
SRC="$ROOT/frontends/zig-pir/tests/regression_a5b_zig.zig"
VA16_SRC="$ROOT/frontends/zig-pir/tests/regression_a5b_vararg16.zig"
TMP="$ROOT/frontends/zig-pir/build/test_out_a5b"
mkdir -p "$TMP"

echo "[zig-pir A5b] 1. Emit PIR & verify HIR (aarch64-apple-darwin)..."
"$ZIG_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin --emit-pir "$SRC" -o "$TMP/a5b_arm64.pir"
"$PIRC" --verify-hir "$TMP/a5b_arm64.pir"

echo "[zig-pir A5b] 2. Check .type layout for under-aligned struct, deduplicated externs, unconditional i32 ext, and f16..."
grep -A3 '^\.type @T_[0-9]*, layout, size 9, align 1$' "$TMP/a5b_arm64.pir" | grep -q '^\s*\.at 0, i8$'
grep -A3 '^\.type @T_[0-9]*, layout, size 9, align 1$' "$TMP/a5b_arm64.pir" | grep -q '^\s*\.at 1, i64$'
grep -A3 '^\.type @T_[0-9]*, layout, size 10, align 2$' "$TMP/a5b_arm64.pir" | grep -q '^\s*\.at 0, i16$'
grep -A3 '^\.type @T_[0-9]*, layout, size 10, align 2$' "$TMP/a5b_arm64.pir" | grep -q '^\s*\.at 2, i64$'
grep -q '^\.proc export @a5b_c_abi_i32 (%p0: i32 signext, %p1: i32 zeroext) : i32, cc "c", signext' "$TMP/a5b_arm64.pir"
test "$(grep -c '^\.proc extern @a5b_dup_ext_fn (' "$TMP/a5b_arm64.pir")" -eq 1
test "$(grep -c '^\.data extern @a5b_dup_ext_var,' "$TMP/a5b_arm64.pir")" -eq 1
if grep -q '^\.proc extern @a5b_defined_in_mod (' "$TMP/a5b_arm64.pir"; then
    echo "FAIL: extern emitted for already-defined symbol a5b_defined_in_mod"
    exit 1
fi
grep -q 'const\.f16 ' "$TMP/a5b_arm64.pir"
grep -q 'fadd\.f16 ' "$TMP/a5b_arm64.pir"

echo "[zig-pir A5b] 3. LIR interpreter (-O0 and -O2)..."
"$PIRC" --interp -O0 "$TMP/a5b_arm64.pir"
"$PIRC" --interp -O2 "$TMP/a5b_arm64.pir"

echo "[zig-pir A5b] 4. Native ARM64 execution (-O0 and -O2)..."
cat >"$TMP/stubs.c" <<'EOF'
#include <stdint.h>
typedef struct __attribute__((packed)) { uint16_t a; uint64_t b; } ExternOnlyStruct;
int32_t a5b_dup_ext_var = 123;
int32_t a5b_dup_ext_fn(int32_t x) { return x + 1; }
ExternOnlyStruct a5b_extern_only_fn(ExternOnlyStruct s) { s.a += 1; s.b += 1; return s; }
EOF
cc -arch arm64 -c "$TMP/stubs.c" -o "$TMP/stubs_arm64.o"
"$ZIG_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin -O0 -c "$SRC" -o "$TMP/a5b_arm64_o0.o"
cc -arch arm64 "$TMP/a5b_arm64_o0.o" "$TMP/stubs_arm64.o" -o "$TMP/a5b_arm64_o0"
"$TMP/a5b_arm64_o0"
"$ZIG_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin -O2 -c "$SRC" -o "$TMP/a5b_arm64_o2.o"
cc -arch arm64 "$TMP/a5b_arm64_o2.o" "$TMP/stubs_arm64.o" -o "$TMP/a5b_arm64_o2"
"$TMP/a5b_arm64_o2"

if arch -x86_64 /usr/bin/true 2>/dev/null; then
    echo "[zig-pir A5b] 5. Native x86_64 execution (-O2 via Rosetta)..."
    cc -arch x86_64 -c "$TMP/stubs.c" -o "$TMP/stubs_x64.o"
    "$ZIG_PIR" --pirc="$PIRC" --target=x86_64-apple-darwin -O2 -c "$SRC" -o "$TMP/a5b_x64_o2.o"
    cc -arch x86_64 "$TMP/a5b_x64_o2.o" "$TMP/stubs_x64.o" -o "$TMP/a5b_x64_o2"
    arch -x86_64 "$TMP/a5b_x64_o2"
fi

echo "[zig-pir A5b] 6. Cross-target i32 signext/zeroext check (powerpc64le, s390x, sparc64)..."
for tgt in powerpc64le-unknown-linux-gnu s390x-unknown-linux-gnu sparc64-unknown-linux-gnu; do
    "$ZIG_PIR" --pirc="$PIRC" --target="$tgt" --emit-pir "$SRC" -o "$TMP/a5b_${tgt}.pir"
    "$PIRC" --verify-hir "$TMP/a5b_${tgt}.pir"
    grep -q '^\.proc export @a5b_c_abi_i32 (%p0: i32 signext, %p1: i32 zeroext) : i32, cc "c", signext' "$TMP/a5b_${tgt}.pir"
done

echo "[zig-pir A5b] 7. Cross-target 16-bit C variadic promotion (msp430-unknown-none)..."
"$ZIG_PIR" --pirc="$PIRC" --target=msp430-unknown-none --emit-pir "$VA16_SRC" -o "$TMP/va16_msp430.pir"
"$PIRC" --verify-hir "$TMP/va16_msp430.pir"
grep -q 'sext\.i16 ' "$TMP/va16_msp430.pir"
grep -q 'zext\.i16 ' "$TMP/va16_msp430.pir"
if grep -q 'ext\.i32 ' "$TMP/va16_msp430.pir"; then
    echo "FAIL: 16-bit target erroneously promoted variadic small int to i32"
    exit 1
fi

echo "[zig-pir A5b] ALL REGRESSION CHECKS PASSED!"
