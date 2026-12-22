#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# End-to-end test suite for a68-pir (100% self-hosted Algol 68RS -> PIR v1.0.0 compiler).

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PIRC="${PIRC:-$ROOT/build/pirc}"
A68_DIR="$ROOT/frontends/a68-pir"
A68_PIR="$A68_DIR/bin/a68-pir"
TMP_DIR="$A68_DIR/build/test_out"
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

STD_DIR="$A68_DIR/build/stdlib/$TARGET"
STD_LIB="$STD_DIR/liba68stdlib.a"
RT_LIB="$A68_DIR/build/runtime/$TARGET/liba68rt.a"

PASS=0
FAIL=0

run_single_test() {
    local name="$1"
    local src="$2"
    local expected="$3"

    local pir="$TMP_DIR/${name}.pir"
    local pir_nc="$TMP_DIR/${name}_nc.pir"
    local obj0="$TMP_DIR/${name}_o0.o"
    local obj2="$TMP_DIR/${name}_o2.o"
    local objnc="$TMP_DIR/${name}_nc.o"
    local bin0="$TMP_DIR/${name}_o0"
    local bin2="$TMP_DIR/${name}_o2"
    local binnc="$TMP_DIR/${name}_nc"
    local out0="$TMP_DIR/${name}_o0.out"
    local out2="$TMP_DIR/${name}_o2.out"
    local outnc="$TMP_DIR/${name}_nc.out"
    local expf="$TMP_DIR/${name}.exp"

    printf '%s\n' "$expected" > "$expf"

    if ! "$A68_PIR" --target="$TARGET" -I "$STD_DIR" -o "$pir" "$src" 2>"$TMP_DIR/${name}.err"; then
        echo "  FAIL [$name]: a68-pir failed:"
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
    cc "$obj0" "$STD_LIB" "$RT_LIB" -o "$bin0" $LINK_LIBS
    "$bin0" > "$out0"

    "$PIRC" --target="$TARGET" -O2 -c "$pir" -o "$obj2"
    cc "$obj2" "$STD_LIB" "$RT_LIB" -o "$bin2" $LINK_LIBS
    "$bin2" > "$out2"

    "$A68_PIR" --target="$TARGET" --no-checks -I "$STD_DIR" -o "$pir_nc" "$src" 2>"$TMP_DIR/${name}_nc.err"
    "$PIRC" --verify-hir "$pir_nc"
    "$PIRC" --target="$TARGET" -O2 -c "$pir_nc" -o "$objnc"
    cc "$objnc" "$STD_LIB" "$RT_LIB" -o "$binnc" $LINK_LIBS
    "$binnc" > "$outnc"

    if ! diff -u "$out0" "$out2"; then
        echo "  FAIL [$name]: -O0 vs -O2 output mismatch"
        FAIL=$((FAIL + 1))
        return
    fi

    if ! diff -u "$out2" "$outnc"; then
        echo "  FAIL [$name]: -O2 vs --no-checks output mismatch"
        FAIL=$((FAIL + 1))
        return
    fi

    if ! diff -u "$expf" "$out2"; then
        echo "  FAIL [$name]: output mismatch vs expected"
        FAIL=$((FAIL + 1))
        return
    fi

    echo "  PASS [$name] (-O0 == -O2 == --no-checks == expected)"
    PASS=$((PASS + 1))
}

run_trap_test() {
    local name="$1"
    local src="$2"
    local expect_substr="$3"

    local pir="$TMP_DIR/${name}.pir"
    local obj="$TMP_DIR/${name}.o"
    local bin="$TMP_DIR/${name}"
    local errf="$TMP_DIR/${name}_run.err"

    if ! "$A68_PIR" --target="$TARGET" -I "$STD_DIR" -o "$pir" "$src" 2>"$TMP_DIR/${name}.err"; then
        echo "  FAIL [$name]: a68-pir failed:"
        cat "$TMP_DIR/${name}.err"
        FAIL=$((FAIL + 1))
        return
    fi
    "$PIRC" --verify-hir "$pir"
    "$PIRC" --target="$TARGET" -O2 -c "$pir" -o "$obj"
    cc "$obj" "$STD_LIB" "$RT_LIB" -o "$bin" $LINK_LIBS

    set +e
    "$bin" > /dev/null 2>"$errf"
    local rc=$?
    set -e
    if [ "$rc" -eq 0 ]; then
        echo "  FAIL [$name]: expected non-zero trap exit, got 0"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! grep -q "$expect_substr" "$errf"; then
        echo "  FAIL [$name]: expected stderr matching '$expect_substr', got:"
        cat "$errf"
        FAIL=$((FAIL + 1))
        return
    fi
    echo "  PASS [$name] (trapped as expected: rc=$rc)"
    PASS=$((PASS + 1))
}

run_neg_test() {
    local name="$1"
    local src="$2"
    local pir="$TMP_DIR/${name}.pir"

    set +e
    "$A68_PIR" --target="$TARGET" -I "$STD_DIR" -o "$pir" "$src" 2>"$TMP_DIR/${name}.err"
    local rc=$?
    set -e
    if [ "$rc" -eq 0 ]; then
        echo "  FAIL [$name]: expected compile failure, got 0"
        FAIL=$((FAIL + 1))
        return
    fi
    echo "  PASS [$name] (rejected invalid source as expected)"
    PASS=$((PASS + 1))
}

run_cross_test() {
    local name="$1"
    local xtarget="$2"
    local src="$3"
    local xdir="$TMP_DIR/cross_${xtarget}"
    mkdir -p "$xdir"

    if ! "$A68_PIR" --target="$xtarget" --out-dir "$xdir" "$A68_DIR/stdlib/standard.a68" -o "$xdir/standard.pir" 2>"$xdir/std.err"; then
        echo "  FAIL [$name]: stdlib compile for $xtarget failed"
        cat "$xdir/std.err"
        FAIL=$((FAIL + 1))
        return
    fi
    "$PIRC" --verify-hir "$xdir/standard.pir"
    "$PIRC" --target="$xtarget" -O2 -c "$xdir/standard.pir" -o "$xdir/standard.o"

    if ! "$A68_PIR" --target="$xtarget" -I "$xdir" "$src" -o "$xdir/${name}.pir" 2>"$xdir/${name}.err"; then
        echo "  FAIL [$name]: compile for $xtarget failed"
        cat "$xdir/${name}.err"
        FAIL=$((FAIL + 1))
        return
    fi
    "$PIRC" --verify-hir "$xdir/${name}.pir"
    "$PIRC" --target="$xtarget" -O2 -c "$xdir/${name}.pir" -o "$xdir/${name}.o"

    echo "  PASS [$name] (cross-target $xtarget HIR + -O2 codegen OK)"
    PASS=$((PASS + 1))
}

echo "[a68-pir] Running Algol 68RS -> PIR end-to-end tests ($TARGET)..."

run_single_test "01_arith_bits" "$ROOT/tests/a68/01_arith_bits.a68" \
"22 12 85 3 2 3 1024
3 -1 0 1 T F 123
123 4
15 4095 32 T F T F"

run_single_test "02_control_flow" "$ROOT/tests/a68/02_control_flow.a68" \
"-10 0 10 20 
42 -1 100 200 300 -1 
28 30 F T T 1
43"

run_single_test "03_arrays_slices" "$ROOT/tests/a68/03_arrays_slices.a68" \
"1 6 3 20 40
0 2 10 12 211
1 2 111 112
2 4 4
9"

run_single_test "04_structs_refs" "$ROOT/tests/a68/04_structs_refs.a68" \
"20 30 40 50 60 70 80 
T F T"

run_single_test "05_unions_caseu" "$ROOT/tests/a68/05_unions_caseu.a68" \
"I:42 B:T S:hi OTHER
SUB-I:77
1 3 4"

run_single_test "06_procs_manorboy" "$ROOT/tests/a68/06_procs_manorboy.a68" \
"1 0 -2 0 1 0 1 -1 -10 -30 -67 
15 22 25"

run_single_test "07_ops_prio" "$ROOT/tests/a68/07_ops_prio.a68" \
"5 0 -5 -3 -4"

run_single_test "08_real_compl_math" "$ROOT/tests/a68/08_real_compl_math.a68" \
"6.50 10.00 1.60 6.25
3 -4 4 -4
1.4142 1.0000 1.0000 1.5000
4.0 2.0 11.0 -2.0 5.0 -4.0"

run_single_test "09_strings_fmt" "$ROOT/tests/a68/09_strings_fmt.a68" \
"Hello, World!
ababab T T T T
abcd
C 67
 +42|-7|3.142"

# Test 10: Separate compilation (DECS + USE)
echo "  Running [10_decs_separate]..."
DECS_DIR="$TMP_DIR/t10"
mkdir -p "$DECS_DIR"
if "$A68_PIR" --target="$TARGET" --out-dir "$DECS_DIR" "$ROOT/tests/a68/10_decs_mod.a68" -o "$DECS_DIR/t10_mod.pir" \
   && "$PIRC" --verify-hir "$DECS_DIR/t10_mod.pir" \
   && "$PIRC" --target="$TARGET" -O2 -c "$DECS_DIR/t10_mod.pir" -o "$DECS_DIR/t10_mod.o" \
   && "$A68_PIR" --target="$TARGET" -I "$STD_DIR" -I "$DECS_DIR" "$ROOT/tests/a68/10_decs_use.a68" -o "$DECS_DIR/t10_use.pir" \
   && "$PIRC" --verify-hir "$DECS_DIR/t10_use.pir" \
   && "$PIRC" --target="$TARGET" -O2 -c "$DECS_DIR/t10_use.pir" -o "$DECS_DIR/t10_use.o" \
   && cc "$DECS_DIR/t10_mod.o" "$DECS_DIR/t10_use.o" "$STD_LIB" "$RT_LIB" -o "$DECS_DIR/t10" $LINK_LIBS; then
    "$DECS_DIR/t10" > "$DECS_DIR/t10.out"
    printf '1337 100 125 140 55 decs-ok\n' > "$DECS_DIR/t10.exp"
    if diff -u "$DECS_DIR/t10.exp" "$DECS_DIR/t10.out"; then
        echo "  PASS [10_decs_separate] (DECS/KEEP/USE verified)"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [10_decs_separate]: output mismatch"
        FAIL=$((FAIL + 1))
    fi
else
    echo "  FAIL [10_decs_separate]: build failed"
    FAIL=$((FAIL + 1))
fi

run_single_test "11_goto_nonlocal" "$ROOT/tests/a68/11_goto_nonlocal.a68" \
"15 70 -999"

run_trap_test "12_trap_bounds" "$ROOT/tests/a68/12_trap_bounds.a68" "out of bounds"
run_trap_test "13_trap_div0" "$ROOT/tests/a68/13_trap_div0.a68" "division by zero"
run_neg_test "14_neg_type_err" "$ROOT/tests/a68/14_neg_type_err.a68"

run_single_test "15_rows_select_forall" "$ROOT/tests/a68/15_rows_select_forall.a68" \
"1 5 60 0 ok
3 6 beta g
42 99 T
25 T abXd! 33 q s
615 1 6
44 11 1 3"

run_single_test "16_straight_procs_long" "$ROOT/tests/a68/16_straight_procs_long.a68" \
"6126 6010 3018
1234 15
T T 1000000
12 2"

run_neg_test "17_neg_cyclic_union" "$ROOT/tests/a68/17_neg_cyclic_union.a68"

# Cross-target verification & codegen
run_cross_test "18_cross_x86_64" "x86_64-unknown-linux-gnu" "$ROOT/tests/a68/06_procs_manorboy.a68"
run_cross_test "19_cross_riscv64" "riscv64-unknown-linux-gnu" "$ROOT/tests/a68/06_procs_manorboy.a68"

# Self-hosting 0-byte fixpoint verification
if make -C "$A68_DIR" PIRC="$ROOT/build/pirc" fixpoint >/dev/null; then
    echo "  PASS [20_selfhost_fixpoint] (0-byte Stage 3 == Stage 4)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [20_selfhost_fixpoint]"
    FAIL=$((FAIL + 1))
fi

# Test 21: PAL PirBufFile stdin/stdout transput roundtrip
echo "  Running [21_pal_io_read]..."
IO_DIR="$TMP_DIR/t21"
mkdir -p "$IO_DIR"
if "$A68_PIR" --target="$TARGET" -I "$STD_DIR" -o "$IO_DIR/t21.pir" "$ROOT/tests/a68/21_pal_io_read.a68" \
   && "$PIRC" --verify-hir "$IO_DIR/t21.pir" \
   && "$PIRC" --target="$TARGET" -O0 -c "$IO_DIR/t21.pir" -o "$IO_DIR/t21_o0.o" \
   && cc "$IO_DIR/t21_o0.o" "$STD_LIB" "$RT_LIB" -o "$IO_DIR/t21_o0" $LINK_LIBS \
   && "$PIRC" --target="$TARGET" -O2 -c "$IO_DIR/t21.pir" -o "$IO_DIR/t21_o2.o" \
   && cc "$IO_DIR/t21_o2.o" "$STD_LIB" "$RT_LIB" -o "$IO_DIR/t21_o2" $LINK_LIBS; then
    printf '  -17 59 3.25e0 F T\nHello PAL bufio!\n' > "$IO_DIR/t21.in"
    printf '42 3.25 F T 10\nHello PAL bufio!\n' > "$IO_DIR/t21.exp"
    "$IO_DIR/t21_o0" < "$IO_DIR/t21.in" > "$IO_DIR/t21_o0.out"
    "$IO_DIR/t21_o2" < "$IO_DIR/t21.in" > "$IO_DIR/t21_o2.out"
    if diff -u "$IO_DIR/t21_o0.out" "$IO_DIR/t21_o2.out" && diff -u "$IO_DIR/t21.exp" "$IO_DIR/t21_o2.out"; then
        echo "  PASS [21_pal_io_read] (PAL PirBufFile stdin/stdout -O0 == -O2 == expected)"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [21_pal_io_read]: output mismatch"
        FAIL=$((FAIL + 1))
    fi
else
    echo "  FAIL [21_pal_io_read]: build failed"
    FAIL=$((FAIL + 1))
fi

# Test 22: Cross-target 32-bit i386 non-local GOTO (ptrtoint.i32 / switch.i32)
run_cross_test "22_cross_i386_nlgoto" "i386-unknown-linux-gnu" "$ROOT/tests/a68/11_goto_nonlocal.a68"
if grep -q "ptrtoint\.i32 %exn" "$TMP_DIR/cross_i386-unknown-linux-gnu/22_cross_i386_nlgoto.pir" \
   && grep -q "switch\.i32 " "$TMP_DIR/cross_i386-unknown-linux-gnu/22_cross_i386_nlgoto.pir"; then
    echo "  PASS [22b_i386_ptrtoint_i32] (verified ptrtoint.i32 + switch.i32 on 32-bit target)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [22b_i386_ptrtoint_i32]: expected ptrtoint.i32 + switch.i32"
    FAIL=$((FAIL + 1))
fi

# Test 23: Cross-target 32-bit riscv32 closures & heap frames
run_cross_test "23_cross_riscv32" "riscv32-unknown-linux-gnu" "$ROOT/tests/a68/06_procs_manorboy.a68"

# Test 24: Cross-target 16-bit msp430 non-local GOTO HIR verification (ptrtoint.i16 / switch.i16)
M16_DIR="$TMP_DIR/cross_msp430"
mkdir -p "$M16_DIR"
if "$A68_PIR" --target="msp430-unknown-elf" --out-dir "$M16_DIR" "$A68_DIR/stdlib/standard.a68" -o "$M16_DIR/standard.pir" \
   && "$A68_PIR" --target="msp430-unknown-elf" -I "$M16_DIR" "$ROOT/tests/a68/11_goto_nonlocal.a68" -o "$M16_DIR/t11.pir" \
   && "$PIRC" --target="msp430-unknown-elf" --verify-hir "$M16_DIR/t11.pir" \
   && grep -q "ptrtoint\.i16 %exn" "$M16_DIR/t11.pir" \
   && grep -q "switch\.i16 " "$M16_DIR/t11.pir"; then
    echo "  PASS [24_cross_msp430_hir] (verified ptrtoint.i16 + switch.i16 on 16-bit target)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [24_cross_msp430_hir]"
    FAIL=$((FAIL + 1))
fi

# Test 25: Trailing path separator handling in --out-dir and -I
TSEP_DIR="$TMP_DIR/t25_sep"
mkdir -p "$TSEP_DIR"
if "$A68_PIR" --target="$TARGET" --out-dir "$TSEP_DIR/" "$ROOT/tests/a68/10_decs_mod.a68" -o "$TSEP_DIR/mod.pir" \
   && "$A68_PIR" --target="$TARGET" -I "$STD_DIR/" -I "$TSEP_DIR/" "$ROOT/tests/a68/10_decs_use.a68" -o "$TSEP_DIR/use.pir" \
   && "$PIRC" --verify-hir "$TSEP_DIR/use.pir"; then
    echo "  PASS [25_decs_trailing_sep] (--out-dir dir/ and -I dir/ handled cleanly)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [25_decs_trailing_sep]"
    FAIL=$((FAIL + 1))
fi

# Test 26: Stack-allocated frames for non-escaping nested PROCs with arguments vs heap frames for escaping closures
cat > "$TMP_DIR/26_stack_frame.a68" <<'A68EOF'
PROGRAM t26 CONTEXT VOID USE standard
BEGIN
    PROC compute = (INT n) INT:
    BEGIN
        INT acc := 0;
        PROC add_step = (INT a, INT b) VOID:
            acc +:= a * 3 + b;
        PROC get_acc = INT: acc;
        FOR i TO n DO
            add_step(i, IF i MOD 2 = 0 THEN 1 ELSE 2 FI)
        OD;
        get_acc
    END;
    print_int(compute(5)); newline
END
FINISH
A68EOF
run_single_test "26_stack_frame_exec" "$TMP_DIR/26_stack_frame.a68" "53"
sed -n '/\.proc @__a68_t26_r2001_compute/,/\.endproc/p' "$TMP_DIR/26_stack_frame_exec.pir" > "$TMP_DIR/26_compute.pir"
if grep -q "alloca @__a68_fr_" "$TMP_DIR/26_compute.pir" \
   && ! grep -q "call @__a68_alloc_zero" "$TMP_DIR/26_compute.pir" \
   && ! grep -q "alloca @a68_fn" "$TMP_DIR/26_compute.pir" \
   && grep -q "call @__a68_alloc_zero" "$TMP_DIR/06_procs_manorboy.pir"; then
    echo "  PASS [26b_stack_vs_heap_frame] (non-escaping nested PROC uses stack alloca; escaping closure uses heap)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [26b_stack_vs_heap_frame]: expected stack frame on 26_stack_frame and heap frame on 06_procs_manorboy"
    FAIL=$((FAIL + 1))
fi

echo "========================================"
echo "[a68-pir] Results: $PASS passed, $FAIL failed"
echo "========================================"
[ "$FAIL" -eq 0 ]
