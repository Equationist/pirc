#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# End-to-end test suite for m2-pir (MacMETH Modula-2 PIM4 -> PIR v1.0.0 compiler).

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PIRC="${PIRC:-$ROOT/build/pirc}"
M2_DIR="$ROOT/frontends/m2-pir"
M2_PIR="$M2_DIR/bin/m2-pir"
TMP_DIR="$M2_DIR/build/test_out"
mkdir -p "$TMP_DIR"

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

STD_SBM="$M2_DIR/build/stdlib/$TARGET/sbm"
STD_LIB="$M2_DIR/build/stdlib/$TARGET/libm2stdlib.a"

PASS=0
FAIL=0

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
    local expf="$TMP_DIR/${name}.exp"

    printf '%s\n' "$expected" > "$expf"

    if ! "$M2_PIR" --target="$TARGET" -I "$STD_SBM" -o "$pir" "$src" 2>"$TMP_DIR/${name}.err"; then
        echo "  FAIL [$name]: m2-pir failed:"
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
    cc "$obj0" "$STD_LIB" -o "$bin0" -lm
    "$bin0" > "$out0"

    "$PIRC" --target="$TARGET" -O2 -c "$pir" -o "$obj2"
    cc "$obj2" "$STD_LIB" -o "$bin2" -lm
    "$bin2" > "$out2"

    if ! diff -u "$out0" "$out2"; then
        echo "  FAIL [$name]: -O0 vs -O2 output mismatch"
        FAIL=$((FAIL + 1))
        return
    fi

    if ! diff -u "$expf" "$out2"; then
        echo "  FAIL [$name]: output mismatch vs expected"
        FAIL=$((FAIL + 1))
        return
    fi

    echo "  PASS [$name] (-O0 == -O2 == expected)"
    PASS=$((PASS + 1))
}

echo "[m2-pir] Running Modula-2 -> PIR end-to-end tests ($TARGET)..."

run_single_test "01_arith_divmod" "$ROOT/tests/m2/01_arith_divmod.mod" \
"div=-3 mod=2
pos_div=2 pos_mod=1
exact_div=-2 exact_mod=0
ldiv=-14286 lmod=2
abs=42 odd=ok incdec=5
minmax=-32768,32767"

run_single_test "02_control_flow" "$ROOT/tests/m2/02_control_flow.mod" \
"for_up=55
for_down=30
for_max=3
case=2339
loop=315
sc_and=ok sc_or=ok"

run_single_test "03_arrays_records_with" "$ROOT/tests/m2/03_arrays_records_with.mod" \
"val_open=15 after=1
var_open=30
grid=480
with=42
str=Modula-2 len=8"

run_single_test "04_sets_and_enums" "$ROOT/tests/m2/04_sets_and_enums.mod" \
"union=6 inter=7 diff=10 symdiff=4
incl_excl_sub=ok
enum_set=ok"

run_single_test "05_procs_nested_indirect" "$ROOT/tests/m2/05_procs_nested_indirect.mod" \
"nested=498
fwd=ok
add=42 mul=42"

run_single_test "06_pointers_and_lists" "$ROOT/tests/m2/06_pointers_and_lists.mod" \
"list=10,20,30,40,50 sum=150
adr=ok ash=48 lsh=8 msk=15"

run_single_test "07_floats" "$ROOT/tests/m2/07_floats.mod" \
"sqrt32=300
sqrt64=14142
entier=-4 round=-4 abs=35
short_cmp=ok"

# Test 08: Separate compilation (DEFINITION + IMPLEMENTATION + opaque Handle + main)
SEP_DIR="$TMP_DIR/sep08"
mkdir -p "$SEP_DIR"
"$M2_PIR" --target="$TARGET" -I "$STD_SBM" --out-dir "$SEP_DIR" "$ROOT/tests/m2/08_separate_mod/Counter.DEF"
"$M2_PIR" --target="$TARGET" -I "$STD_SBM" -I "$SEP_DIR" -o "$SEP_DIR/Counter.pir" "$ROOT/tests/m2/08_separate_mod/Counter.MOD"
"$M2_PIR" --target="$TARGET" -I "$STD_SBM" -I "$SEP_DIR" -o "$SEP_DIR/Main08.pir" "$ROOT/tests/m2/08_separate_mod/Main08.MOD"
"$PIRC" --verify-hir "$SEP_DIR/Counter.pir"
"$PIRC" --verify-hir "$SEP_DIR/Main08.pir"
"$PIRC" --target="$TARGET" -O2 -c "$SEP_DIR/Counter.pir" -o "$SEP_DIR/Counter.o"
"$PIRC" --target="$TARGET" -O2 -c "$SEP_DIR/Main08.pir" -o "$SEP_DIR/Main08.o"
cc "$SEP_DIR/Counter.o" "$SEP_DIR/Main08.o" "$STD_LIB" -o "$SEP_DIR/Main08" -lm
"$SEP_DIR/Main08" > "$SEP_DIR/Main08.out"
printf '%s\n' "init_glb=100 h1=15 h2=27 glb=102" > "$SEP_DIR/Main08.exp"
if diff -u "$SEP_DIR/Main08.exp" "$SEP_DIR/Main08.out"; then
    echo "  PASS [08_separate_mod] (DEF/SBM + opaque type + IMPL + main)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [08_separate_mod]"
    FAIL=$((FAIL + 1))
fi

# Cross-target codegen smoke test (64-bit & 32-bit targets including m68k!)
echo "[m2-pir] Verifying cross-target PIR emission & assembly generation..."
for xtarget in x86_64-unknown-linux-gnu riscv64-unknown-linux-gnu i386-unknown-linux-gnu m68k-unknown-linux-gnu; do
    XDIR="$TMP_DIR/xt_${xtarget}"
    mkdir -p "$XDIR"
    "$M2_PIR" --target="$xtarget" --out-dir "$XDIR" "$M2_DIR/stdlib/M2RT.DEF"
    "$M2_PIR" --target="$xtarget" -I "$XDIR" --out-dir "$XDIR" "$M2_DIR/stdlib/InOut.DEF"
    "$M2_PIR" --target="$xtarget" -I "$XDIR" -o "$XDIR/test01.pir" "$ROOT/tests/m2/01_arith_divmod.mod"
    "$PIRC" --verify-hir "$XDIR/test01.pir"
    "$PIRC" --target="$xtarget" -O2 -S "$XDIR/test01.pir" -o "$XDIR/test01.s"
    echo "  PASS [cross-target $xtarget]"
    PASS=$((PASS + 1))
done

echo "[m2-pir] Summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
