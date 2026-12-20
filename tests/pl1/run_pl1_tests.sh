#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# End-to-end test suite for pl1-pir (100% self-hosted Multics PL/I -> PIR v1.0.0 compiler).

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PIRC="${PIRC:-$ROOT/build/pirc}"
PL1_DIR="$ROOT/frontends/pl1-pir"
PL1_PIR="$PL1_DIR/bin/pl1-pir"
TEST_DIR="$ROOT/tests/pl1"
TMP_DIR="$PL1_DIR/build/test_out"
mkdir -p "$TMP_DIR"

TARGET="${TARGET:-$("$PIRC" --print-target-info 2>/dev/null | sed -n 's/^triple=//p')}"
if [ -z "$TARGET" ]; then
    HOST_ARCH="$(uname -m)"
    HOST_OS="$(uname -s)"
    if [ "$HOST_OS" = "Darwin" ] && [ "$HOST_ARCH" = "arm64" ]; then
        TARGET="aarch64-apple-darwin"
    elif [ "$HOST_OS" = "Darwin" ]; then
        TARGET="x86_64-apple-darwin"
    elif [ "$HOST_ARCH" = "aarch64" ] || [ "$HOST_ARCH" = "arm64" ]; then
        TARGET="aarch64-unknown-linux-gnu"
    else
        TARGET="x86_64-unknown-linux-gnu"
    fi
fi
TARGET_PAL="$("$PIRC" --target="$TARGET" --print-target-info 2>/dev/null | sed -n 's/^pal=//p')"
if [ "${TARGET_PAL:-posix}" = "posix" ]; then
    LINK_LIBS="-lpthread -lm"
else
    LINK_LIBS="-lm"
fi

RT_LIB="$PL1_DIR/build/runtime/$TARGET/libpl1rt.a"

PASS=0
FAIL=0

# Normalize PL/I fixed-width list-directed padding (collapse runs of spaces, trim ends)
norm_out() {
    awk '{ gsub(/[ \t]+/, " "); sub(/^ /, ""); sub(/ $/, ""); print }' "$1"
}

run_single_test() {
    local name="$1"
    local src="$2"
    local expected="$3"

    local pir="$TMP_DIR/${name}.pir"
    local obj0="$TMP_DIR/${name}_o0.o"
    local obj2="$TMP_DIR/${name}_o2.o"
    local bin0="$TMP_DIR/${name}_o0"
    local bin2="$TMP_DIR/${name}_o2"
    local out0="$TMP_DIR/${name}_o0.out"
    local out2="$TMP_DIR/${name}_o2.out"
    local norm2="$TMP_DIR/${name}_o2.norm"
    local expf="$TMP_DIR/${name}.exp"

    printf '%s\n' "$expected" > "$expf"

    if ! "$PL1_PIR" --target="$TARGET" -I "$TEST_DIR" -o "$pir" "$src" 2>"$TMP_DIR/${name}.err"; then
        echo "  FAIL [$name]: pl1-pir failed:"
        cat "$TMP_DIR/${name}.err"
        FAIL=$((FAIL + 1))
        return
    fi

    if ! "$PIRC" --verify-hir "$pir" 2>"$TMP_DIR/${name}_ver.err"; then
        echo "  FAIL [$name]: pirc --verify-hir failed:"
        cat "$TMP_DIR/${name}_ver.err"
        FAIL=$((FAIL + 1))
        return
    fi

    "$PIRC" --target="$TARGET" -O0 -c "$pir" -o "$obj0"
    cc "$obj0" "$RT_LIB" -o "$bin0" $LINK_LIBS
    "$bin0" > "$out0"

    "$PIRC" --target="$TARGET" -O2 -c "$pir" -o "$obj2"
    cc "$obj2" "$RT_LIB" -o "$bin2" $LINK_LIBS
    "$bin2" > "$out2"

    if ! diff -u "$out0" "$out2"; then
        echo "  FAIL [$name]: -O0 vs -O2 output mismatch"
        FAIL=$((FAIL + 1))
        return
    fi

    norm_out "$out2" > "$norm2"
    if ! diff -u "$expf" "$norm2"; then
        echo "  FAIL [$name]: output mismatch vs expected"
        FAIL=$((FAIL + 1))
        return
    fi

    echo "  PASS [$name] (-O0 == -O2 == expected)"
    PASS=$((PASS + 1))
}

run_multi_unit_test() {
    local name="06_multi_unit"
    local pir_lib="$TMP_DIR/06_lib.pir"
    local pir_main="$TMP_DIR/06_main.pir"
    local obj_lib="$TMP_DIR/06_lib.o"
    local obj_main="$TMP_DIR/06_main.o"
    local bin="$TMP_DIR/06_multi_unit"
    local out="$TMP_DIR/06_multi_unit.out"
    local norm="$TMP_DIR/06_multi_unit.norm"
    local expf="$TMP_DIR/06_multi_unit.exp"

    printf '%s\n' "sep 123 150 157" > "$expf"

    "$PL1_PIR" --target="$TARGET" --define-globals -I "$TEST_DIR" -o "$pir_lib" "$TEST_DIR/06_lib.pl1"
    "$PL1_PIR" --target="$TARGET" -I "$TEST_DIR" -o "$pir_main" "$TEST_DIR/06_main.pl1"
    "$PIRC" --verify-hir "$pir_lib"
    "$PIRC" --verify-hir "$pir_main"

    "$PIRC" --target="$TARGET" -O2 -c "$pir_lib" -o "$obj_lib"
    "$PIRC" --target="$TARGET" -O2 -c "$pir_main" -o "$obj_main"
    cc "$obj_main" "$obj_lib" "$RT_LIB" -o "$bin" $LINK_LIBS
    "$bin" > "$out"

    norm_out "$out" > "$norm"
    if ! diff -u "$expf" "$norm"; then
        echo "  FAIL [$name]: output mismatch vs expected"
        FAIL=$((FAIL + 1))
        return
    fi

    echo "  PASS [$name] (separate compilation + %include + external static + secondary entry)"
    PASS=$((PASS + 1))
}

run_cross_target_tests() {
    local targets=(
        "x86_64-unknown-linux-gnu"
        "aarch64-unknown-linux-gnu"
        "riscv64-unknown-linux-gnu"
        "i386-unknown-linux-gnu"
        "aarch64-apple-darwin"
    )
    for t in "${targets[@]}"; do
        local pir="$TMP_DIR/cross_${t}.pir"
        if ! "$PL1_PIR" --target="$t" -I "$TEST_DIR" -o "$pir" "$TEST_DIR/04_procs_nonlocal.pl1" 2>"$TMP_DIR/cross_${t}.err"; then
            echo "  FAIL [cross:$t]: pl1-pir failed"
            cat "$TMP_DIR/cross_${t}.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! "$PIRC" --target="$t" --verify-hir "$pir" 2>"$TMP_DIR/cross_${t}_ver.err"; then
            echo "  FAIL [cross:$t]: pirc --verify-hir failed"
            cat "$TMP_DIR/cross_${t}_ver.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        echo "  PASS [cross:$t] (PIR HIR verified)"
        PASS=$((PASS + 1))
    done
}

echo "[pl1-pir] Running end-to-end PL/I test suite (target=$TARGET)..."

run_single_test "01_arith_ctrl" "$TEST_DIR/01_arith_ctrl.pl1" \
"sum10 55
even10 30
multi 49
pow2 63
big 1000000000042 scaled 42
builtins 17 -1 0 1 3 12 3
switch 3210
begin 77 1000"

run_single_test "02_strings_bits" "$TEST_DIR/02_strings_bits.pl1" \
'cat hello, PL/I! 12
substr abcXYZghijkl cXYZg
idx 3 4 5
trim hi hi edcba
xlat XYZ-123
rankbyte 65 B
bitand "10000010"b "11101110"b "00110101"b
bitxor "01101100"b 108
flags "10101101"b 173
unspec_h 104'

run_single_test "03_structs_arrays" "$TEST_DIR/03_structs_arrays.pl1" \
"grid 10 32 53 630
struct 12 34 112 34
defined 10 250 30 40
refer 11 777 Multics PL1"

run_single_test "04_procs_nonlocal" "$TEST_DIR/04_procs_nonlocal.pl1" \
"fact7 5040
nested 25
entryvar 42 42
star 5 0
nonlocal 123"

run_single_test "05_math_io" "$TEST_DIR/05_math_io.pl1" \
"f1 12 3 4 -4
f2 1000 2000"

run_multi_unit_test
run_cross_target_tests

echo "[pl1-pir] Results: $PASS passed, $FAIL failed"
if [ "$FAIL" -ne 0 ]; then
    exit 1
fi
