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

TARGET_PAL="$("$PIRC" --target="$TARGET" --print-target-info 2>/dev/null | sed -n 's/^pal=//p')"
if [ "$TARGET_PAL" = "posix" ] || [ -z "$TARGET_PAL" ]; then
    LINK_LIBS=(-lpthread -lm)
else
    LINK_LIBS=(-lm)
fi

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
    cc "$obj0" "$STD_LIB" -o "$bin0" "${LINK_LIBS[@]}"
    "$bin0" > "$out0"

    "$PIRC" --target="$TARGET" -O2 -c "$pir" -o "$obj2"
    cc "$obj2" "$STD_LIB" -o "$bin2" "${LINK_LIBS[@]}"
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

run_single_test "09_regressions" "$ROOT/tests/m2/09_regressions.mod" \
"m2_1_excl15=ok
ptr_casts=52,52,4660,4660,4660,4660
ptr_fp=4660,4660
f32_to_int=42,-17,123,65
f64_to_int=-98765,321,200
int_to_fp=-42,200,-1234,100000,15
for_lmin=5 for_lmax=7 for_lspan=6 for_ldyn=2 for_small=8
rng_pop=77
runcmd=0,7"

# M2-6: Verify unmatched (*$R=*) at depth 0 did not clobber rngchk (trap_if must remain in Idx)
if grep -q "trap_if" "$TMP_DIR/09_regressions.pir"; then
    echo "  PASS [09_regressions_rngchk] (unmatched (*\$R=*) kept range checks enabled)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [09_regressions_rngchk]: trap_if missing after unmatched (*\$R=*)"
    FAIL=$((FAIL + 1))
fi

# M2-5: Verify -g debug emission passes --verify-hir and emits .loc after label definitions
"$M2_PIR" -g --target="$TARGET" -I "$STD_SBM" -o "$TMP_DIR/09_dbg.pir" "$ROOT/tests/m2/09_regressions.mod"
if "$PIRC" --verify-hir "$TMP_DIR/09_dbg.pir" && awk '/^L[0-9]+:/{lbl=1; next} lbl && /\.loc /{ok=1; exit} lbl && !/^$/{lbl=0} END{exit !ok}' "$TMP_DIR/09_dbg.pir"; then
    echo "  PASS [09_regressions_dbg_loc] (-g --verify-hir + .loc reset at EmitLabelDef)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [09_regressions_dbg_loc]"
    FAIL=$((FAIL + 1))
fi

run_single_test "10_many_sigs" "$ROOT/tests/m2/10_many_sigs.mod" \
"sigs=68"

run_expect_fail() {
    local name="$1"
    local code="$2"
    local src="$TMP_DIR/${name}.mod"
    local pir="$TMP_DIR/${name}.pir"
    local errf="$TMP_DIR/${name}.err"
    printf '%s\n' "$code" > "$src"
    rm -f "$pir"
    local rc=0
    perl -e 'alarm 5; exec @ARGV' "$M2_PIR" --target="$TARGET" -I "$STD_SBM" -o "$pir" "$src" >/dev/null 2>"$errf" || rc=$?
    if [ "$rc" -eq 0 ]; then
        echo "  FAIL [$name]: expected compile error, but succeeded"
        FAIL=$((FAIL + 1))
    elif [ "$rc" -ge 128 ]; then
        echo "  FAIL [$name]: compiler crashed or timed out (exit $rc)"
        FAIL=$((FAIL + 1))
    else
        echo "  PASS [$name] (cleanly rejected, exit $rc)"
        PASS=$((PASS + 1))
    fi
}

run_cli_expect_fail() {
    local name="$1"
    shift
    local rc=0
    perl -e 'alarm 5; exec @ARGV' "$M2_PIR" "$@" >/dev/null 2>"$TMP_DIR/${name}.err" || rc=$?
    if [ "$rc" -eq 0 ]; then
        echo "  FAIL [$name]: expected CLI error, but succeeded"
        FAIL=$((FAIL + 1))
    elif [ "$rc" -ge 128 ]; then
        echo "  FAIL [$name]: compiler crashed or timed out (exit $rc)"
        FAIL=$((FAIL + 1))
    else
        echo "  PASS [$name] (CLI rejected, exit $rc)"
        PASS=$((PASS + 1))
    fi
}

run_expect_trap() {
    local name="$1"
    local code="$2"
    local src="$TMP_DIR/${name}.mod"
    local pir="$TMP_DIR/${name}.pir"
    printf '%s\n' "$code" > "$src"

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

    for opt in O0 O2; do
        local obj="$TMP_DIR/${name}_${opt}.o"
        local bin="$TMP_DIR/${name}_${opt}"
        "$PIRC" --target="$TARGET" -"$opt" -c "$pir" -o "$obj"
        cc "$obj" "$STD_LIB" -o "$bin" "${LINK_LIBS[@]}"
        local rc=0
        bash -c '"$1" >/dev/null 2>&1' _ "$bin" 2>/dev/null || rc=$?
        if [ "$rc" -eq 0 ]; then
            echo "  FAIL [$name -$opt]: expected runtime trap, but exited 0"
            FAIL=$((FAIL + 1))
            return
        fi
    done
    echo "  PASS [$name] (trapped at -O0 and -O2)"
    PASS=$((PASS + 1))
}

run_single_test "11_audit_regressions" "$ROOT/tests/m2/11_audit_regressions.mod" \
"sc_const=ok
longcard=ok
ulong_val=ok
val_bool=ok
shifts_msk=ok
rec_word=ok
self_copy=ok
exact_str=ok
case_ext=121
open_arr=ok
for_ord=18
sets_in=ok
proc_cmp=ok
inc_dec2=ok
cfold=ok
udp_rec=141
local_mod=ok
sum16=136
scanner=ok
frame32k=42
fs_util=ok"

# Verify fake pragma (* price = qty*$R-discount *) kept range checks enabled
if awk '/CheckedAfterFakePragma/{f=1} f && /trap_if/{ok=1; exit} f && /^$/{f=0} END{exit !ok}' "$TMP_DIR/11_audit_regressions.pir"; then
    echo "  PASS [11_fake_pragma_rngchk] (trap_if preserved after (* price = qty*\$R-discount *))"
    PASS=$((PASS + 1))
else
    echo "  FAIL [11_fake_pragma_rngchk]: trap_if missing in CheckedAfterFakePragma"
    FAIL=$((FAIL + 1))
fi

# Verify near-32KB frame (%fp = alloca.ptr 32768) did not overflow/shrink to 8 bytes
if awk '/Near32KFrame/{f=1} f && /%fp = alloca\.ptr 32768/{ok=1; exit} f && /^$/{f=0} END{exit !ok}' "$TMP_DIR/11_audit_regressions.pir"; then
    echo "  PASS [11_frame32k_alloca] (Near32KFrame emitted 32768-byte %fp)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [11_frame32k_alloca]: Near32KFrame %fp alloca wrong"
    FAIL=$((FAIL + 1))
fi

# Runtime HALT(rc) with runtime variable rc := 42
cat <<'EOF' > "$TMP_DIR/halt42.mod"
MODULE Halt42;
  VAR rc: INTEGER;
BEGIN
  rc := 42;
  HALT(rc);
END Halt42.
EOF
"$M2_PIR" --target="$TARGET" -I "$STD_SBM" -o "$TMP_DIR/halt42.pir" "$TMP_DIR/halt42.mod"
"$PIRC" --verify-hir "$TMP_DIR/halt42.pir"
HALT_OK=1
for opt in O0 O2; do
    "$PIRC" --target="$TARGET" -"$opt" -c "$TMP_DIR/halt42.pir" -o "$TMP_DIR/halt42_${opt}.o"
    cc "$TMP_DIR/halt42_${opt}.o" "$STD_LIB" -o "$TMP_DIR/halt42_${opt}" "${LINK_LIBS[@]}"
    rc=0
    "$TMP_DIR/halt42_${opt}" || rc=$?
    if [ "$rc" -ne 42 ]; then
        echo "  FAIL [11_halt42 -$opt]: expected exit 42, got $rc"
        HALT_OK=0
    fi
done
if [ "$HALT_OK" -eq 1 ]; then
    echo "  PASS [11_halt42] (HALT(rc) exited 42 at -O0 and -O2)"
    PASS=$((PASS + 1))
else
    FAIL=$((FAIL + 1))
fi

# Test 12: Stdin (InOut.ReadCard/ReadInt/ReadString) & Stderr (Terminal.WriteErrInt(MIN(LONGINT)))
"$M2_PIR" --target="$TARGET" -I "$STD_SBM" -o "$TMP_DIR/12_stdin_stderr.pir" "$ROOT/tests/m2/12_stdin_stderr.mod"
"$PIRC" --verify-hir "$TMP_DIR/12_stdin_stderr.pir"
printf '%s\n' "readcard=ok
readint=ok
readstr=ok" > "$TMP_DIR/12_stdin.exp"
printf '%s' "-2147483648" > "$TMP_DIR/12_stderr.exp"
IO_OK=1
for opt in O0 O2; do
    "$PIRC" --target="$TARGET" -"$opt" -c "$TMP_DIR/12_stdin_stderr.pir" -o "$TMP_DIR/12_${opt}.o"
    cc "$TMP_DIR/12_${opt}.o" "$STD_LIB" -o "$TMP_DIR/12_${opt}" "${LINK_LIBS[@]}"
    printf '%s' "-1 40000 65537 12345 40000 4294967296 99999999999999999999999999 -32768 foo bar" \
        | "$TMP_DIR/12_${opt}" >"$TMP_DIR/12_${opt}.out" 2>"$TMP_DIR/12_${opt}.err"
    if ! diff -u "$TMP_DIR/12_stdin.exp" "$TMP_DIR/12_${opt}.out" || \
       ! diff -u "$TMP_DIR/12_stderr.exp" "$TMP_DIR/12_${opt}.err"; then
        echo "  FAIL [12_stdin_stderr -$opt]"
        IO_OK=0
    fi
done
if [ "$IO_OK" -eq 1 ]; then
    echo "  PASS [12_stdin_stderr] (ReadCard/ReadInt/ReadString + WriteErrInt at -O0/-O2)"
    PASS=$((PASS + 1))
else
    FAIL=$((FAIL + 1))
fi

# Runtime trap tests
run_expect_trap "trap_card_dec" \
'(*$R+*)
MODULE TrapCardDec;
  VAR c: CARDINAL;
BEGIN
  c := 0;
  DEC(c);
END TrapCardDec.'

run_expect_trap "trap_for_subrange" \
'(*$R+*)
MODULE TrapForSub;
  TYPE Sub = [1..5];
  VAR s: Sub;
BEGIN
  FOR s := 1 TO 100 DO END;
END TrapForSub.'

run_expect_trap "trap_param_subrange" \
'(*$R+*)
MODULE TrapParamSub;
  TYPE Sub = [-10..10];
  VAR x: INTEGER;
  PROCEDURE P(v: Sub);
  BEGIN
  END P;
BEGIN
  x := 20;
  P(x);
END TrapParamSub.'

run_expect_fail "neg_lcard_to_subrange" \
'(*$R+*)
MODULE NegLCardSub;
  FROM SYSTEM IMPORT LONGCARD;
  TYPE Sub = [-10..10];
  PROCEDURE P(x: Sub);
  BEGIN
  END P;
BEGIN
  P(VAL(LONGCARD, -1D));
END NegLCardSub.'

# Test 13: Separate compilation / .SBM regressions (arena UAF, 2nd import + opaque ChangeAllRefs,
# POINTER TO CARDINAL, enum CONST non-pollution, ARRAY Idx, Idx OF INTEGER OutExt dedup)
SEP13_DIR="$TMP_DIR/sep13"
mkdir -p "$SEP13_DIR"
"$M2_PIR" --target="$TARGET" -I "$STD_SBM" --out-dir "$SEP13_DIR" "$ROOT/tests/m2/13_sep_regressions/ModA.DEF"
"$M2_PIR" --target="$TARGET" -I "$STD_SBM" -I "$SEP13_DIR" --out-dir "$SEP13_DIR" "$ROOT/tests/m2/13_sep_regressions/ModB.DEF"
"$M2_PIR" --target="$TARGET" -I "$STD_SBM" -I "$SEP13_DIR" --out-dir "$SEP13_DIR" "$ROOT/tests/m2/13_sep_regressions/Helper.DEF"
"$M2_PIR" --target="$TARGET" -I "$STD_SBM" -I "$SEP13_DIR" --out-dir "$SEP13_DIR" "$ROOT/tests/m2/13_sep_regressions/ModC.DEF"
for m in ModA ModB Helper ModC Main13; do
    "$M2_PIR" --target="$TARGET" -I "$STD_SBM" -I "$SEP13_DIR" -o "$SEP13_DIR/${m}.pir" "$ROOT/tests/m2/13_sep_regressions/${m}.MOD"
    "$PIRC" --verify-hir "$SEP13_DIR/${m}.pir"
done
printf '%s\n' "color=2 card=105 grid=48 modc=41" > "$SEP13_DIR/Main13.exp"
SEP13_OK=1
for opt in O0 O2; do
    for m in ModA ModB Helper ModC Main13; do
        "$PIRC" --target="$TARGET" -"$opt" -c "$SEP13_DIR/${m}.pir" -o "$SEP13_DIR/${m}_${opt}.o"
    done
    cc "$SEP13_DIR/ModA_${opt}.o" "$SEP13_DIR/ModB_${opt}.o" "$SEP13_DIR/Helper_${opt}.o" \
       "$SEP13_DIR/ModC_${opt}.o" "$SEP13_DIR/Main13_${opt}.o" "$STD_LIB" -o "$SEP13_DIR/Main13_${opt}" "${LINK_LIBS[@]}"
    "$SEP13_DIR/Main13_${opt}" > "$SEP13_DIR/Main13_${opt}.out"
    if ! diff -u "$SEP13_DIR/Main13.exp" "$SEP13_DIR/Main13_${opt}.out"; then
        echo "  FAIL [13_sep_regressions -$opt]"
        SEP13_OK=0
    fi
done
if [ "$SEP13_OK" -eq 1 ]; then
    echo "  PASS [13_sep_regressions] (UAF/2nd-import/opaque/CardPtr/EnumConst/OutExt at -O0/-O2)"
    PASS=$((PASS + 1))
else
    FAIL=$((FAIL + 1))
fi

# Negative separate-compilation DEF/IMPL mismatch tests
SEPNEG_DIR="$TMP_DIR/sep_neg"
mkdir -p "$SEPNEG_DIR"

run_sep_mismatch() {
    local name="$1"
    local modname="$2"
    local defcode="$3"
    local impcode="$4"
    local ddir="$SEPNEG_DIR/$name"
    mkdir -p "$ddir"
    printf '%s\n' "$defcode" > "$ddir/${modname}.DEF"
    printf '%s\n' "$impcode" > "$ddir/${modname}.MOD"
    if ! "$M2_PIR" --target="$TARGET" -I "$STD_SBM" --out-dir "$ddir" "$ddir/${modname}.DEF" >/dev/null 2>"$ddir/def.err"; then
        echo "  FAIL [$name]: DEF failed unexpectedly:"
        cat "$ddir/def.err"
        FAIL=$((FAIL + 1))
        return
    fi
    local rc=0
    perl -e 'alarm 5; exec @ARGV' "$M2_PIR" --target="$TARGET" -I "$STD_SBM" -I "$ddir" -o "$ddir/${modname}.pir" "$ddir/${modname}.MOD" >/dev/null 2>"$ddir/imp.err" || rc=$?
    if [ "$rc" -eq 0 ]; then
        echo "  FAIL [$name]: expected DEF/IMPL mismatch error, but succeeded"
        FAIL=$((FAIL + 1))
    elif [ "$rc" -ge 128 ]; then
        echo "  FAIL [$name]: compiler crashed or timed out (exit $rc)"
        FAIL=$((FAIL + 1))
    else
        echo "  PASS [$name] (DEF/IMPL mismatch rejected, exit $rc)"
        PASS=$((PASS + 1))
    fi
}

run_sep_mismatch "sep_neg_arr_vs_open" "BadArr" \
'DEFINITION MODULE BadArr;
  TYPE A10 = ARRAY [0..9] OF INTEGER;
  PROCEDURE F(x: A10);
END BadArr.' \
'IMPLEMENTATION MODULE BadArr;
  PROCEDURE F(x: ARRAY OF INTEGER);
  BEGIN END F;
END BadArr.'

run_sep_mismatch "sep_neg_func_vs_proc" "BadRet" \
'DEFINITION MODULE BadRet;
  PROCEDURE Get(): INTEGER;
END BadRet.' \
'IMPLEMENTATION MODULE BadRet;
  PROCEDURE Get;
  BEGIN END Get;
END BadRet.'

run_sep_mismatch "sep_neg_opaque_longreal" "BadOpq" \
'DEFINITION MODULE BadOpq;
  TYPE H;
END BadOpq.' \
'IMPLEMENTATION MODULE BadOpq;
  TYPE H = LONGREAL;
END BadOpq.'

# Negative compile-error tests (must reject cleanly without crashing or hanging)
run_expect_fail "neg_lit_2147483648" \
'MODULE M; CONST X = 2147483648; BEGIN END M.'

run_expect_fail "neg_lit_99999999999D" \
'MODULE M; CONST X = 99999999999D; BEGIN END M.'

run_expect_fail "neg_lit_40000000001B" \
'MODULE M; CONST X = 40000000001B; BEGIN END M.'

run_expect_fail "neg_lit_1e100" \
'MODULE M; CONST X = 1.0E100; BEGIN END M.'

run_expect_fail "neg_lit_1eplus" \
'MODULE M; CONST X = 1.0E+; BEGIN END M.'

run_expect_fail "neg_const_mindiv" \
'MODULE M; CONST X = MIN(INTEGER) DIV (-1); BEGIN END M.'

run_expect_fail "neg_const_addovf" \
'MODULE M; CONST X = 30000 + 30000; BEGIN END M.'

run_expect_fail "neg_const_absmin" \
'MODULE M; CONST X = ABS(MIN(INTEGER)); BEGIN END M.'

run_expect_fail "neg_dup_export" \
'MODULE M;
  MODULE Inner;
    EXPORT X, X;
    VAR X: INTEGER;
  END Inner;
BEGIN END M.'

run_expect_fail "neg_mod_system" \
'MODULE M; IMPORT SYSTEM; VAR x: INTEGER; BEGIN x := SYSTEM; END M.'

run_expect_fail "neg_mod_inout" \
'MODULE M; IMPORT InOut; VAR x: INTEGER; BEGIN x := InOut; END M.'

run_expect_fail "neg_nested_cb" \
'MODULE M;
  PROCEDURE TakeCB(p: PROC); BEGIN END TakeCB;
  PROCEDURE Outer;
    PROCEDURE Nested; BEGIN END Nested;
  BEGIN TakeCB(Nested) END Outer;
BEGIN END M.'

run_expect_fail "neg_void_arg" \
'MODULE M;
  PROCEDURE VoidProc; BEGIN END VoidProc;
  PROCEDURE TakeInt(x: INTEGER); BEGIN END TakeInt;
BEGIN TakeInt(VoidProc()); END M.'

run_expect_fail "neg_rec_arg" \
'MODULE M;
  TYPE Rec = RECORD a: INTEGER END;
  VAR r: Rec;
  PROCEDURE TakeInt(x: INTEGER); BEGIN END TakeInt;
BEGIN TakeInt(r); END M.'

run_expect_fail "neg_type_arg" \
'MODULE M;
  PROCEDURE TakeInt(x: INTEGER); BEGIN END TakeInt;
BEGIN TakeInt(INTEGER); END M.'

run_expect_fail "neg_ret_rec" \
'MODULE M;
  TYPE Rec = RECORD a: INTEGER END;
  PROCEDURE MakeRec(): Rec;
    VAR r: Rec;
  BEGIN RETURN r END MakeRec;
BEGIN END M.'

run_expect_fail "neg_mut_str" \
'MODULE M;
  PROCEDURE MutStr(VAR s: ARRAY OF CHAR); BEGIN END MutStr;
BEGIN MutStr("hello"); END M.'

run_expect_fail "neg_open_mismatch" \
'MODULE M;
  PROCEDURE TakeReal(a: ARRAY OF REAL); BEGIN END TakeReal;
  PROCEDURE F(a: ARRAY OF INTEGER);
  BEGIN TakeReal(a) END F;
BEGIN END M.'

run_expect_fail "neg_call_proctyp" \
'MODULE M; BEGIN PROC; END M.'

run_expect_fail "neg_deref_typ" \
'MODULE M;
  TYPE P = POINTER TO INTEGER;
BEGIN P^ := 1; END M.'

run_expect_fail "neg_adr_expr" \
'MODULE M;
  FROM SYSTEM IMPORT ADR, ADDRESS;
  VAR i: INTEGER; a: ADDRESS;
BEGIN a := ADR(i + 1); END M.'

run_expect_fail "neg_adr_const" \
'MODULE M;
  FROM SYSTEM IMPORT ADR, ADDRESS;
  VAR a: ADDRESS;
BEGIN a := ADR(42); END M.'

run_expect_fail "neg_with_type" \
'MODULE M;
  TYPE R = RECORD a: INTEGER END;
BEGIN WITH R DO a := 1 END; END M.'

run_expect_fail "neg_for_char_step" \
'MODULE M;
  VAR i: INTEGER;
BEGIN FOR i := 1 TO 10 BY "A" DO END; END M.'

run_expect_fail "neg_set_range" \
'MODULE M;
  VAR s: BITSET;
BEGIN s := {100..5}; END M.'

run_expect_fail "neg_val_rec4" \
'MODULE M;
  TYPE Rec4 = RECORD a, b: INTEGER END;
  VAR r: Rec4; i: INTEGER;
BEGIN i := VAL(INTEGER, r); END M.'

run_expect_fail "neg_lsh_ptr" \
'MODULE M;
  FROM SYSTEM IMPORT LSH;
  TYPE P = POINTER TO INTEGER;
  VAR p: P;
BEGIN p := LSH(p, 1); END M.'

# CLI negative tests
run_cli_expect_fail "neg_cli_trailing_o" -o
run_cli_expect_fail "neg_cli_empty_target" --target= "$ROOT/tests/m2/01_arith_divmod.mod"
run_cli_expect_fail "neg_cli_two_inputs" "$ROOT/tests/m2/01_arith_divmod.mod" "$ROOT/tests/m2/02_control_flow.mod"
run_cli_expect_fail "neg_cli_bad_ptr_size" --ptr-size=3 "$ROOT/tests/m2/01_arith_divmod.mod"
run_cli_expect_fail "neg_cli_bad_ptr_align" --ptr-align=3 "$ROOT/tests/m2/01_arith_divmod.mod"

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
cc "$SEP_DIR/Counter.o" "$SEP_DIR/Main08.o" "$STD_LIB" -o "$SEP_DIR/Main08" "${LINK_LIBS[@]}"
"$SEP_DIR/Main08" > "$SEP_DIR/Main08.out"
printf '%s\n' "init_glb=100 h1=15 h2=27 glb=102" > "$SEP_DIR/Main08.exp"
if diff -u "$SEP_DIR/Main08.exp" "$SEP_DIR/Main08.out"; then
    echo "  PASS [08_separate_mod] (DEF/SBM + opaque type + IMPL + main)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [08_separate_mod]"
    FAIL=$((FAIL + 1))
fi

# Cross-target codegen smoke test (64-bit & 32-bit targets including aliases like i686 & m68k!)
echo "[m2-pir] Verifying cross-target PIR emission & assembly generation..."
for xtarget in x86_64-unknown-linux-gnu riscv64-unknown-linux-gnu s390x-unknown-linux-gnu i386-unknown-linux-gnu i686-unknown-linux-gnu m68k-unknown-linux-gnu; do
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

# M2-4: Verify i686 (32-bit alias) uses 4-byte pointers while s390x (64-bit) uses 8-byte pointers
"$M2_PIR" --target="i686-unknown-linux-gnu" -I "$TMP_DIR/xt_i686-unknown-linux-gnu" -o "$TMP_DIR/xt_i686-unknown-linux-gnu/ptr.pir" "$ROOT/tests/m2/09_regressions.mod"
"$PIRC" --verify-hir "$TMP_DIR/xt_i686-unknown-linux-gnu/ptr.pir"
"$M2_PIR" --target="s390x-unknown-linux-gnu" -I "$TMP_DIR/xt_s390x-unknown-linux-gnu" -o "$TMP_DIR/xt_s390x-unknown-linux-gnu/ptr.pir" "$ROOT/tests/m2/09_regressions.mod"
"$PIRC" --verify-hir "$TMP_DIR/xt_s390x-unknown-linux-gnu/ptr.pir"
if grep -q "store.ptr .*, align 4" "$TMP_DIR/xt_i686-unknown-linux-gnu/ptr.pir" && \
   grep -q "store.ptr .*, align 8" "$TMP_DIR/xt_s390x-unknown-linux-gnu/ptr.pir"; then
    echo "  PASS [target_ptrsize] (i686=4B, s390x=8B)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [target_ptrsize]"
    FAIL=$((FAIL + 1))
fi

# Verify 16-bit pointer targets (z80, stm8, mos6502) emit 2-byte pointers & pass --verify-hir
cat <<'EOF' > "$TMP_DIR/ptr16_check.mod"
MODULE Ptr16Check;
  FROM SYSTEM IMPORT ADDRESS, SIZE;
  VAR p: ADDRESS;
      sz: INTEGER;
BEGIN
  p := NIL;
  sz := SIZE(ADDRESS);
END Ptr16Check.
EOF
for xtarget16 in z80-unknown-elf stm8-unknown-elf mos6502-unknown-elf; do
    P16_PIR="$TMP_DIR/ptr16_${xtarget16}.pir"
    if "$M2_PIR" --target="$xtarget16" -o "$P16_PIR" "$TMP_DIR/ptr16_check.mod" && \
       "$PIRC" --verify-hir "$P16_PIR" && \
       grep -q "store.ptr .*, align 2" "$P16_PIR" && \
       grep -q "const.i16 2" "$P16_PIR"; then
        echo "  PASS [target_ptrsize_16 $xtarget16] (PtrSize=2, align 2, --verify-hir)"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [target_ptrsize_16 $xtarget16]"
        FAIL=$((FAIL + 1))
    fi
done

# Test 14: PAL runtime (PirBufFile, GetEnv, File I/O, RunCmd, BusyReadChar, 64-bit fmt) + FileUtil Windows/POSIX paths
"$M2_PIR" --target="$TARGET" -I "$STD_SBM" -o "$TMP_DIR/14_pal_and_paths.pir" "$ROOT/tests/m2/14_pal_and_paths.mod"
"$PIRC" --verify-hir "$TMP_DIR/14_pal_and_paths.pir"
printf '%s\n' "fmt=-2147483648,  42,4294967295,DEADBEEF,  3.5
env=ok
file=ok
runcmd=ok
busy=ok
paths=ok" > "$TMP_DIR/14_pal.exp"
PAL_OK=1
for opt in O0 O2; do
    "$PIRC" --target="$TARGET" -"$opt" -c "$TMP_DIR/14_pal_and_paths.pir" -o "$TMP_DIR/14_${opt}.o"
    cc "$TMP_DIR/14_${opt}.o" "$STD_LIB" -o "$TMP_DIR/14_${opt}" "${LINK_LIBS[@]}"
    printf 'Z!' | M2_PAL_TEST_ENV="hello_pal" M2_PAL_TMP_FILE="$TMP_DIR/pal_io_${opt}.bin" \
        "$TMP_DIR/14_${opt}" >"$TMP_DIR/14_${opt}.out"
    if ! diff -u "$TMP_DIR/14_pal.exp" "$TMP_DIR/14_${opt}.out"; then
        echo "  FAIL [14_pal_and_paths -$opt]"
        PAL_OK=0
    fi
done
if [ "$PAL_OK" -eq 1 ]; then
    echo "  PASS [14_pal_and_paths] (PAL bufio/env/file/shell/poll + FileUtil POSIX/Win paths at -O0/-O2)"
    PASS=$((PASS + 1))
else
    FAIL=$((FAIL + 1))
fi

# Target-clamped frame & module global alignment + --ptr-size / --ptr-align verification
cat <<'EOF' > "$TMP_DIR/target_align_check.mod"
MODULE TargetAlignCheck;
  FROM SYSTEM IMPORT ADDRESS, SIZE;
  VAR gPtr: ADDRESS;
      gReal: LONGREAL;
      gSz: INTEGER;

  PROCEDURE Outer(a: ARRAY OF INTEGER);
    VAR x: LONGREAL;
        i, s: INTEGER;
    PROCEDURE Inner;
    BEGIN
      x := 1.5D0;
    END Inner;
  BEGIN
    s := 0;
    FOR i := 0 TO HIGH(a) DO
      s := s + a[i];
    END;
    Inner;
  END Outer;

BEGIN
  gPtr := NIL;
  gReal := 2.5D0;
  gSz := SIZE(ADDRESS);
END TargetAlignCheck.
EOF

# 32-bit target: align clamped to 4 (no align 8!)
"$M2_PIR" --target="i686-unknown-linux-gnu" -o "$TMP_DIR/align_i686.pir" "$TMP_DIR/target_align_check.mod"
if "$PIRC" --verify-hir "$TMP_DIR/align_i686.pir" && \
   grep -q '%fp = alloca\.ptr .*, align 4' "$TMP_DIR/align_i686.pir" && \
   grep -q '\.data export @M2__TargetAlignCheck__G, .*, align 4' "$TMP_DIR/align_i686.pir" && \
   ! grep -q 'align 8' "$TMP_DIR/align_i686.pir"; then
    echo "  PASS [target_align_i686] (frame/global/alloca_dyn clamped to align 4, zero align 8)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [target_align_i686]"
    FAIL=$((FAIL + 1))
fi

# 16-bit target (z80): align clamped to 2 (no align 4 or align 8!)
"$M2_PIR" --target="z80-unknown-elf" -o "$TMP_DIR/align_z80.pir" "$TMP_DIR/target_align_check.mod"
if "$PIRC" --verify-hir "$TMP_DIR/align_z80.pir" && \
   grep -q '%fp = alloca\.ptr .*, align 2' "$TMP_DIR/align_z80.pir" && \
   grep -q '\.data export @M2__TargetAlignCheck__G, .*, align 2' "$TMP_DIR/align_z80.pir" && \
   ! grep -Eq 'align [48]' "$TMP_DIR/align_z80.pir"; then
    echo "  PASS [target_align_z80] (frame/global/alloca_dyn clamped to align 2, zero align 4/8)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [target_align_z80]"
    FAIL=$((FAIL + 1))
fi

# AVR target: ptr_bytes=2, ptr_align=1 (all alignments clamped to 1!)
"$M2_PIR" --target="avr-unknown-elf" -o "$TMP_DIR/align_avr.pir" "$TMP_DIR/target_align_check.mod"
if "$PIRC" --verify-hir "$TMP_DIR/align_avr.pir" && \
   grep -q '%fp = alloca\.ptr .*, align 1' "$TMP_DIR/align_avr.pir" && \
   grep -q '\.data export @M2__TargetAlignCheck__G, .*, align 1' "$TMP_DIR/align_avr.pir" && \
   ! grep -Eq 'align [248]' "$TMP_DIR/align_avr.pir"; then
    echo "  PASS [target_align_avr] (frame/global/alloca_dyn clamped to align 1, zero align 2/4/8)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [target_align_avr]"
    FAIL=$((FAIL + 1))
fi

# Explicit --ptr-size=4 on generic target
"$M2_PIR" --target="generic" --ptr-size=4 -o "$TMP_DIR/ptrsize_gen4.pir" "$TMP_DIR/target_align_check.mod"
if "$PIRC" --verify-hir "$TMP_DIR/ptrsize_gen4.pir" && \
   grep -q 'const\.i16 4' "$TMP_DIR/ptrsize_gen4.pir" && \
   grep -q '%fp = alloca\.ptr .*, align 4' "$TMP_DIR/ptrsize_gen4.pir" && \
   grep -q '\.data export @M2__TargetAlignCheck__G, .*, align 4' "$TMP_DIR/ptrsize_gen4.pir" && \
   ! grep -q 'align 8' "$TMP_DIR/ptrsize_gen4.pir"; then
    echo "  PASS [cli_ptr_size_4] (--target=generic --ptr-size=4 -> PtrSize=4, align 4)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [cli_ptr_size_4]"
    FAIL=$((FAIL + 1))
fi

# Explicit --ptr-size=2 --ptr-align=1 on generic target
"$M2_PIR" --target="generic" --ptr-size=2 --ptr-align=1 -o "$TMP_DIR/ptrsize_gen2_a1.pir" "$TMP_DIR/target_align_check.mod"
if "$PIRC" --verify-hir "$TMP_DIR/ptrsize_gen2_a1.pir" && \
   grep -q 'const\.i16 2' "$TMP_DIR/ptrsize_gen2_a1.pir" && \
   grep -q '%fp = alloca\.ptr .*, align 1' "$TMP_DIR/ptrsize_gen2_a1.pir" && \
   grep -q '\.data export @M2__TargetAlignCheck__G, .*, align 1' "$TMP_DIR/ptrsize_gen2_a1.pir" && \
   ! grep -Eq 'align [248]' "$TMP_DIR/ptrsize_gen2_a1.pir"; then
    echo "  PASS [cli_ptr_size_2_align_1] (--target=generic --ptr-size=2 --ptr-align=1 -> PtrSize=2, align 1)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [cli_ptr_size_2_align_1]"
    FAIL=$((FAIL + 1))
fi

echo "[m2-pir] Summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
