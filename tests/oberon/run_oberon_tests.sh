#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# End-to-end test suite for oberon-pir (Project Oberon-07 -> PIR v1.0.0 compiler).

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PIRC="${PIRC:-$ROOT/build/pirc}"
OR_DIR="$ROOT/frontends/oberon-pir"
OR_PIR="$OR_DIR/bin/oberon-pir"
TMP_DIR="$OR_DIR/build/test_out"
mkdir -p "$TMP_DIR"

HOST_ARCH="$(uname -m)"
HOST_OS="$(uname -s)"
if [ "$HOST_ARCH" = "arm64" ] || [ "$HOST_ARCH" = "aarch64" ]; then
    TRIPLE_ARCH="aarch64"
elif [ "$HOST_ARCH" = "amd64" ] || [ "$HOST_ARCH" = "x86_64" ]; then
    TRIPLE_ARCH="x86_64"
else
    TRIPLE_ARCH="$HOST_ARCH"
fi
case "$HOST_OS" in
    Darwin)  TARGET="${TRIPLE_ARCH}-apple-darwin" ;;
    FreeBSD) TARGET="${TRIPLE_ARCH}-unknown-freebsd" ;;
    OpenBSD) TARGET="${TRIPLE_ARCH}-unknown-openbsd" ;;
    NetBSD)  TARGET="${TRIPLE_ARCH}-unknown-netbsd" ;;
    *)       TARGET="${TRIPLE_ARCH}-unknown-linux-gnu" ;;
esac

TARGET_PAL="$("$PIRC" --target="$TARGET" --print-target-info 2>/dev/null | sed -n 's/^pal=//p')"
if [ "$TARGET_PAL" = "posix" ]; then
    PAL_LDFLAGS="-lpthread -lm"
else
    PAL_LDFLAGS="-lm"
fi

STD_SMB="$OR_DIR/build/stdlib/$TARGET/smb"
STD_LIB="$OR_DIR/build/stdlib/$TARGET/liboberonstdlib.a"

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

    if ! "$OR_PIR" --target="$TARGET" -I "$STD_SMB" --no-sym --main -o "$pir" "$src" 2>"$TMP_DIR/${name}.err"; then
        echo "  FAIL [$name]: oberon-pir failed:"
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
    cc "$obj0" "$STD_LIB" -o "$bin0" $PAL_LDFLAGS
    "$bin0" > "$out0"

    "$PIRC" --target="$TARGET" -O2 -c "$pir" -o "$obj2"
    cc "$obj2" "$STD_LIB" -o "$bin2" $PAL_LDFLAGS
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

echo "[oberon-pir] Running Oberon-07 -> PIR end-to-end tests ($TARGET)..."

run_single_test "01_arith_divmod" "$ROOT/tests/oberon/01_arith_divmod.Mod" \
"div=-3 mod=2
pos_div=2 pos_mod=1
exact_div=-2 exact_mod=0
abs=42 odd=ok incdec=5
byte=205 chr=A ord=90
lsl=48 asr=-4 ror=4"

run_single_test "02_control_flow" "$ROOT/tests/oberon/02_control_flow.Mod" \
"for_up=55
for_down=30
gcd=21
repeat=256
case=1499 chcase=1
sc_and=ok sc_or=ok"

run_single_test "03_arrays_strings" "$ROOT/tests/oberon/03_arrays_strings.Mod" \
"open_sum=15 doubled=30
grid=258
str=Oberon-07 len=9 cmp=ok
hex=OK"

run_single_test "04_sets" "$ROOT/tests/oberon/04_sets.Mod" \
"u=8 i=2 d=4 s=6
comp=26
incl_excl=ok
dyn=5"

run_single_test "05_records_oop" "$ROOT/tests/oberon/05_records_oop.Mod" \
"ptr_case=107,228
guard=7,5
var_rec=1007,2025,9
proj=77"

run_single_test "06_procs_and_lists" "$ROOT/tests/oberon/06_procs_and_lists.Mod" \
"list=10,20,30,40,50 sum=150
fact=720 add=42 mul=42
get=12345 put=67890 sz=4 bit0=1
copy=110"

run_single_test "07_floats" "$ROOT/tests/oberon/07_floats.Mod" \
"sqrt=300 floor=-4 abs=32 flt=17
unpk=150 exp=2 pack=600
real_bits=ok"

# Test 08: Separate compilation (cross-module record extension, type descriptors, globals, init order)
SEP_DIR="$TMP_DIR/sep08"
mkdir -p "$SEP_DIR"
"$OR_PIR" --target="$TARGET" -I "$STD_SMB" --out-dir "$SEP_DIR" -o "$SEP_DIR/Shapes.pir" "$ROOT/tests/oberon/08_separate_mod/Shapes.Mod"
"$OR_PIR" --target="$TARGET" -I "$STD_SMB" -I "$SEP_DIR" --out-dir "$SEP_DIR" -o "$SEP_DIR/Circles.pir" "$ROOT/tests/oberon/08_separate_mod/Circles.Mod"
"$OR_PIR" --target="$TARGET" -I "$STD_SMB" -I "$SEP_DIR" --no-sym --main -o "$SEP_DIR/Main08.pir" "$ROOT/tests/oberon/08_separate_mod/Main08.Mod"
"$PIRC" --verify-hir "$SEP_DIR/Shapes.pir"
"$PIRC" --verify-hir "$SEP_DIR/Circles.pir"
"$PIRC" --verify-hir "$SEP_DIR/Main08.pir"
"$PIRC" --target="$TARGET" -O2 -c "$SEP_DIR/Shapes.pir" -o "$SEP_DIR/Shapes.o"
"$PIRC" --target="$TARGET" -O2 -c "$SEP_DIR/Circles.pir" -o "$SEP_DIR/Circles.o"
"$PIRC" --target="$TARGET" -O2 -c "$SEP_DIR/Main08.pir" -o "$SEP_DIR/Main08.o"
cc "$SEP_DIR/Shapes.o" "$SEP_DIR/Circles.o" "$SEP_DIR/Main08.o" "$STD_LIB" -o "$SEP_DIR/Main08" $PAL_LDFLAGS
"$SEP_DIR/Main08" > "$SEP_DIR/Main08.out"
printf '%s\n' "init=100 id=7 area=48 count=101" > "$SEP_DIR/Main08.exp"
if diff -u "$SEP_DIR/Main08.exp" "$SEP_DIR/Main08.out"; then
    echo "  PASS [08_separate_mod] (cross-module SMB + record extension + TD + init)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [08_separate_mod]"
    FAIL=$((FAIL + 1))
fi

# Test 09: Pre-release regression suite (OBERON-1..8)
run_single_test "09_regressions" "$ROOT/tests/oberon/09_regressions.Mod" \
"oberon1=ok
oberon2=ok
oberon3=ok
oberon5=ok
oberon6=ok
oberon8=ok"

# Test 10: Unmatched CASE without ELSE traps at runtime (OBERON-5)
run_trap_test() {
    local name="$1"
    local src="$2"
    local expect_pat="$3"
    local desc="$4"

    local pir="$TMP_DIR/${name}.pir"
    local obj="$TMP_DIR/${name}.o"
    local bin="$TMP_DIR/${name}"

    "$OR_PIR" --target="$TARGET" -I "$STD_SMB" --no-sym --main -o "$pir" "$src"
    "$PIRC" --verify-hir "$pir"
    "$PIRC" --target="$TARGET" -O2 -c "$pir" -o "$obj"
    cc "$obj" "$STD_LIB" -o "$bin" $PAL_LDFLAGS
    if "$bin" >"$TMP_DIR/${name}.out" 2>"$TMP_DIR/${name}.err"; then
        echo "  FAIL [$name]: expected runtime trap, exited 0"
        FAIL=$((FAIL + 1))
    elif grep -q "$expect_pat" "$TMP_DIR/${name}.err"; then
        echo "  PASS [$name] ($desc)"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [$name]: unexpected stderr:"
        cat "$TMP_DIR/${name}.err"
        FAIL=$((FAIL + 1))
    fi
}

run_trap_test "10_case_trap" "$ROOT/tests/oberon/10_case_trap.Mod" "trap 6" "unmatched CASE traps with trap 6"

# Test 11: Comprehensive audit regressions (runtime / codegen / language / stdlib)
run_single_test "11_audit_regressions" "$ROOT/tests/oberon/11_audit_regressions.Mod" \
"guard_lval=ok
nil_type=ok
deref_rdo=ok
zero_local=ok
local_rec_arr=ok
proc_names=ok
orrt_trap=ok
long_sig=ok
const_fold=ok
pack_clamp=ok
sys_val=ok
sys_putget=ok
copy_self=ok
for_order=ok
nested_size=ok
literals=ok
strings_pos=ok
texts_intmin=ok
files_ops=ok"

# Test 12: Runtime stdin tests (In.Line blank lines + In.Int overflow rejection)
T12_PIR="$TMP_DIR/12_stdin_in.pir"
T12_OBJ="$TMP_DIR/12_stdin_in.o"
T12_BIN="$TMP_DIR/12_stdin_in"
"$OR_PIR" --target="$TARGET" -I "$STD_SMB" --no-sym --main -o "$T12_PIR" "$ROOT/tests/oberon/12_stdin_in.Mod"
"$PIRC" --verify-hir "$T12_PIR"
"$PIRC" --target="$TARGET" -O2 -c "$T12_PIR" -o "$T12_OBJ"
cc "$T12_OBJ" "$STD_LIB" -o "$T12_BIN" $PAL_LDFLAGS

printf 'a\n\nb\n' | "$T12_BIN" lines > "$TMP_DIR/12_lines.out"
printf '%s\n' "1:[a]" "2:[]" "3:[b]" "count=3" > "$TMP_DIR/12_lines.exp"
if diff -u "$TMP_DIR/12_lines.exp" "$TMP_DIR/12_lines.out"; then
    echo "  PASS [12_stdin_in_lines] (In.Line preserves blank lines)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [12_stdin_in_lines]"
    FAIL=$((FAIL + 1))
fi

t12_ovf_pos="$(printf '3000000000\n' | "$T12_BIN" intovf)"
t12_ovf_neg="$(printf -- '-3000000000\n' | "$T12_BIN" intovf)"
t12_intmin="$(printf -- '-2147483648\n' | "$T12_BIN" intmin)"
if [ "$t12_ovf_pos" = "ovf=rejected" ] && [ "$t12_ovf_neg" = "ovf=rejected" ] && [ "$t12_intmin" = "intmin=ok" ]; then
    echo "  PASS [12_stdin_in_int] (In.Int rejects overflow, accepts INT_MIN)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [12_stdin_in_int]: pos='$t12_ovf_pos' neg='$t12_ovf_neg' min='$t12_intmin'"
    FAIL=$((FAIL + 1))
fi

# Tests 13-14: Additional runtime trap regressions
run_trap_test "13_div_neg_trap" "$ROOT/tests/oberon/13_div_neg_trap.Mod" "trap 8" "negative runtime divisor traps with trap 8"
run_trap_test "14_empty_open_copy_trap" "$ROOT/tests/oberon/14_empty_open_copy_trap.Mod" "trap 3" "fixed := open of empty record overflow traps with trap 3"

# Test 15: Separate compilation / .smb audit regressions
SEP15_SRC="$ROOT/tests/oberon/15_audit_sep_mod"
SEP15_DIR="$TMP_DIR/sep15"
rm -rf "$SEP15_DIR"
mkdir -p "$SEP15_DIR"
"$OR_PIR" --target="$TARGET" -I "$STD_SMB" --out-dir "$SEP15_DIR" -o "$SEP15_DIR/SepA.pir" "$SEP15_SRC/SepA.Mod"
"$OR_PIR" --target="$TARGET" -I "$STD_SMB" -I "$SEP15_DIR" --out-dir "$SEP15_DIR" -o "$SEP15_DIR/SepB.pir" "$SEP15_SRC/SepB.Mod"
"$OR_PIR" --target="$TARGET" -I "$STD_SMB" -I "$SEP15_DIR" --out-dir "$SEP15_DIR" -o "$SEP15_DIR/SepC.pir" "$SEP15_SRC/SepC.Mod"
"$OR_PIR" --target="$TARGET" -I "$STD_SMB" -I "$SEP15_DIR" --out-dir "$SEP15_DIR" -o "$SEP15_DIR/SepNoPollute.pir" "$SEP15_SRC/SepNoPollute.Mod"
"$OR_PIR" --target="$TARGET" -I "$STD_SMB" --out-dir "$SEP15_DIR" -o "$SEP15_DIR/ModNameThirtyCharactersLong123.pir" "$SEP15_SRC/ModNameThirtyCharactersLong123.Mod"
"$OR_PIR" --target="$TARGET" -I "$STD_SMB" -I "$SEP15_DIR" --no-sym --main -o "$SEP15_DIR/Main15.pir" "$SEP15_SRC/Main15.Mod"
for m in SepA SepB SepC SepNoPollute ModNameThirtyCharactersLong123 Main15; do
    "$PIRC" --verify-hir "$SEP15_DIR/${m}.pir"
    "$PIRC" --target="$TARGET" -O0 -c "$SEP15_DIR/${m}.pir" -o "$SEP15_DIR/${m}_o0.o"
    "$PIRC" --target="$TARGET" -O2 -c "$SEP15_DIR/${m}.pir" -o "$SEP15_DIR/${m}_o2.o"
done
cc "$SEP15_DIR/SepA_o0.o" "$SEP15_DIR/SepB_o0.o" "$SEP15_DIR/SepC_o0.o" \
   "$SEP15_DIR/SepNoPollute_o0.o" "$SEP15_DIR/ModNameThirtyCharactersLong123_o0.o" \
   "$SEP15_DIR/Main15_o0.o" "$STD_LIB" -o "$SEP15_DIR/Main15_o0" $PAL_LDFLAGS
cc "$SEP15_DIR/SepA_o2.o" "$SEP15_DIR/SepB_o2.o" "$SEP15_DIR/SepC_o2.o" \
   "$SEP15_DIR/SepNoPollute_o2.o" "$SEP15_DIR/ModNameThirtyCharactersLong123_o2.o" \
   "$SEP15_DIR/Main15_o2.o" "$STD_LIB" -o "$SEP15_DIR/Main15_o2" $PAL_LDFLAGS
"$SEP15_DIR/Main15_o0" > "$SEP15_DIR/Main15_o0.out"
"$SEP15_DIR/Main15_o2" > "$SEP15_DIR/Main15_o2.out"
printf '%s\n' \
    "msg=hello" \
    "alias=19" \
    "nopollute=ok" \
    "chain4=20" \
    "anon_td=ok" \
    "anon_var=55" \
    "mod30=42" > "$SEP15_DIR/Main15.exp"
if diff -u "$SEP15_DIR/Main15_o0.out" "$SEP15_DIR/Main15_o2.out" && diff -u "$SEP15_DIR/Main15.exp" "$SEP15_DIR/Main15_o2.out"; then
    echo "  PASS [15_audit_sep_mod] (string CONST, alias, non-pollute, 4-mod chain, anon/opaque TD, anon VAR, 30-char mod)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [15_audit_sep_mod]"
    FAIL=$((FAIL + 1))
fi

# Portable timeout wrapper (macOS lacks GNU timeout)
run_with_timeout() {
    local secs="$1"
    shift
    if command -v timeout >/dev/null 2>&1; then
        timeout "$secs" "$@"
    elif command -v perl >/dev/null 2>&1; then
        perl -e 'alarm shift; exec @ARGV' "$secs" "$@"
    else
        "$@"
    fi
}

# Test: Inconsistent .smb key mismatch is rejected cleanly
KEY_DIR="$TMP_DIR/smb_key_mismatch"
rm -rf "$KEY_DIR"
mkdir -p "$KEY_DIR"
cat > "$KEY_DIR/KeyA.Mod" <<'EOF'
MODULE KeyA;
  TYPE T* = RECORD a*: INTEGER END ;
END KeyA.
EOF
cat > "$KEY_DIR/KeyB.Mod" <<'EOF'
MODULE KeyB;
  IMPORT KeyA;
  TYPE U* = RECORD t*: KeyA.T END ;
END KeyB.
EOF
cat > "$KEY_DIR/KeyMain.Mod" <<'EOF'
MODULE KeyMain;
  IMPORT KeyA, KeyB;
  VAR u: KeyB.U;
BEGIN u.t.a := 1
END KeyMain.
EOF
"$OR_PIR" --target="$TARGET" -I "$STD_SMB" --out-dir "$KEY_DIR" -o "$KEY_DIR/KeyA.pir" "$KEY_DIR/KeyA.Mod"
"$OR_PIR" --target="$TARGET" -I "$STD_SMB" -I "$KEY_DIR" --out-dir "$KEY_DIR" -o "$KEY_DIR/KeyB.pir" "$KEY_DIR/KeyB.Mod"
# Change KeyA's exported interface so KeyA.smb gets a new key while KeyB.smb retains the old one
cat > "$KEY_DIR/KeyA.Mod" <<'EOF'
MODULE KeyA;
  TYPE T* = RECORD a*, b*: INTEGER END ;
END KeyA.
EOF
"$OR_PIR" --target="$TARGET" -I "$STD_SMB" --out-dir "$KEY_DIR" -o "$KEY_DIR/KeyA.pir" "$KEY_DIR/KeyA.Mod"
set +e
run_with_timeout 5 "$OR_PIR" --target="$TARGET" -I "$STD_SMB" -I "$KEY_DIR" --no-sym -o "$KEY_DIR/KeyMain.pir" "$KEY_DIR/KeyMain.Mod" >/dev/null 2>"$KEY_DIR/KeyMain.err"
key_rc=$?
set -e
if [ "$key_rc" -ne 0 ] && [ "$key_rc" -lt 128 ] && [ "$key_rc" -ne 124 ] \
   && grep -q "inconsistent import" "$KEY_DIR/KeyMain.err" \
   && ! grep -q "oberon-pir runtime trap" "$KEY_DIR/KeyMain.err"; then
    echo "  PASS [smb_key_mismatch] (inconsistent .smb key rejected cleanly)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [smb_key_mismatch]: rc=$key_rc"
    cat "$KEY_DIR/KeyMain.err"
    FAIL=$((FAIL + 1))
fi

# Negative compile tests (must reject cleanly: non-zero, no crash/signal, no internal runtime trap, no hang)
check_compile_reject() {
    local name="$1"
    local code="$2"
    local src="$TMP_DIR/${name}.Mod"
    local pir="$TMP_DIR/${name}.pir"
    local err="$TMP_DIR/${name}.err"
    printf '%s\n' "$code" > "$src"
    set +e
    run_with_timeout 5 "$OR_PIR" --target="$TARGET" -I "$STD_SMB" --no-sym -o "$pir" "$src" >/dev/null 2>"$err"
    local rc=$?
    set -e
    if [ "$rc" -eq 0 ]; then
        echo "  FAIL [$name]: expected compile error, succeeded"
        FAIL=$((FAIL + 1))
    elif [ "$rc" -eq 124 ] || [ "$rc" -ge 128 ]; then
        echo "  FAIL [$name]: compiler crashed or timed out (rc=$rc)"
        cat "$err"
        FAIL=$((FAIL + 1))
    elif grep -q "oberon-pir runtime trap" "$err"; then
        echo "  FAIL [$name]: compiler hit internal runtime trap:"
        cat "$err"
        FAIL=$((FAIL + 1))
    else
        echo "  PASS [$name] (rejected cleanly)"
        PASS=$((PASS + 1))
    fi
}

check_compile_reject "neg_ptr_add" \
'MODULE NegPtrAdd;
  TYPE R = RECORD a: INTEGER END; P = POINTER TO R;
  VAR p: P; n: INTEGER;
BEGIN n := 1 + p
END NegPtrAdd.'

check_compile_reject "neg_addr_ptr_add" \
'MODULE NegAddrPtrAdd;
  IMPORT SYSTEM;
  TYPE R = RECORD a: INTEGER END; P = POINTER TO R;
  VAR p: P; a: SYSTEM.ADDRESS;
BEGIN a := SYSTEM.ADR(p) + p
END NegAddrPtrAdd.'

check_compile_reject "neg_case_reversed" \
'MODULE NegCaseRev;
  VAR n: INTEGER;
BEGIN n := 4; CASE n OF 5..3: n := 0 ELSE n := 1 END
END NegCaseRev.'

check_compile_reject "neg_case_dup" \
'MODULE NegCaseDup;
  VAR n: INTEGER;
BEGIN n := 1; CASE n OF 1: n := 10 | 1: n := 20 ELSE n := 0 END
END NegCaseDup.'

check_compile_reject "neg_case_overlap" \
'MODULE NegCaseOvl;
  VAR n: INTEGER;
BEGIN n := 3; CASE n OF 1..5: n := 10 | 4..8: n := 20 ELSE n := 0 END
END NegCaseOvl.'

# Audit negative scanner / literal tests
check_compile_reject "neg_lit_17digits" \
'MODULE NegLit17;
  CONST X = 10000000000000000;
END NegLit17.'

check_compile_reject "neg_hex_overflow" \
'MODULE NegHexOvf;
  CONST X = 100000000H;
END NegHexOvf.'

check_compile_reject "neg_char_overflow" \
'MODULE NegCharOvf;
  CONST C = 0FFFFFFFFX;
END NegCharOvf.'

check_compile_reject "neg_bad_hex_float" \
'MODULE NegBadHexFloat;
  CONST R = 1A.5;
END NegBadHexFloat.'

check_compile_reject "neg_real_overflow" \
'MODULE NegRealOvf;
  CONST R = 5.0E38;
END NegRealOvf.'

check_compile_reject "neg_unterm_str" \
'MODULE NegUntermStr;
  CONST S = "hello'

check_compile_reject "neg_unclosed_set" \
'MODULE NegUnclosedSet;
  VAR s: SET;
BEGIN s := {1'

# Audit negative semantic / parser / type tests
check_compile_reject "neg_proc_assign" \
'MODULE NegProcAssign;
  PROCEDURE P; BEGIN END P;
  PROCEDURE Q; BEGIN END Q;
BEGIN P := Q
END NegProcAssign.'

check_compile_reject "neg_var_rvalue" \
'MODULE NegVarRval;
  VAR a, b: INTEGER;
  PROCEDURE Bump(VAR x: INTEGER); BEGIN INC(x) END Bump;
BEGIN a := 1; b := 2; Bump(a + b)
END NegVarRval.'

check_compile_reject "neg_inc_rvalue" \
'MODULE NegIncRval;
  VAR a, b: INTEGER;
BEGIN a := 1; b := 2; INC(a + b)
END NegIncRval.'

check_compile_reject "neg_ord_real" \
'MODULE NegOrdReal;
  VAR r: REAL; n: INTEGER;
BEGIN r := 1.0; n := ORD(r)
END NegOrdReal.'

check_compile_reject "neg_unpk_byte" \
'MODULE NegUnpkByte;
  VAR r: REAL; b: BYTE;
BEGIN r := 1.5; UNPK(r, b)
END NegUnpkByte.'

check_compile_reject "neg_sysget_rec" \
'MODULE NegSysGetRec;
  IMPORT SYSTEM;
  TYPE R = RECORD a: INTEGER END;
  VAR rec: R; adr: SYSTEM.ADDRESS;
BEGIN adr := SYSTEM.ADR(rec); SYSTEM.GET(adr, rec)
END NegSysGetRec.'

check_compile_reject "neg_const_proc_alias" \
'MODULE NegConstProc;
  PROCEDURE Foo;
    CONST Alias = Foo;
  BEGIN
  END Foo;
END NegConstProc.'

check_compile_reject "neg_case_rvalue_ptr" \
'MODULE NegCaseRvalPtr;
  TYPE
    Base = POINTER TO BaseDesc;
    BaseDesc = RECORD a: INTEGER END;
    Ext = POINTER TO ExtDesc;
    ExtDesc = RECORD (BaseDesc) b: INTEGER END;
  PROCEDURE GetPtr(): Base;
    VAR p: Base;
  BEGIN NEW(p); RETURN p
  END GetPtr;
BEGIN
  CASE GetPtr() OF
    Ext:
  END
END NegCaseRvalPtr.'

check_compile_reject "neg_is_non_type" \
'MODULE NegIsNonType;
  TYPE
    R = RECORD a: INTEGER END;
    P = POINTER TO R;
  VAR p, q: P; b: BOOLEAN;
BEGIN NEW(p); NEW(q); b := p IS q
END NegIsNonType.'

check_compile_reject "neg_inc_3args" \
'MODULE NegInc3;
  VAR x: INTEGER;
BEGIN x := 0; INC(x, 1, 99)
END NegInc3.'

check_compile_reject "neg_case_missing_comma" \
'MODULE NegCaseNoComma;
  VAR n: INTEGER;
BEGIN n := 1; CASE n OF 1 2: END
END NegCaseNoComma.'

check_compile_reject "neg_case_trailing_comma" \
'MODULE NegCaseTrailComma;
  VAR n: INTEGER;
BEGIN n := 1; CASE n OF 1,: END
END NegCaseTrailComma.'

check_compile_reject "neg_len_type" \
'MODULE NegLenType;
  TYPE ArrType = ARRAY 4 OF INTEGER;
  VAR n: INTEGER;
BEGIN n := LEN(ArrType)
END NegLenType.'

check_compile_reject "neg_unary_plus_str" \
'MODULE NegUnaryPlusStr;
  CONST S = +"hi";
END NegUnaryPlusStr.'

check_compile_reject "neg_hex_str_to_char" \
'MODULE NegHexStrChar;
  VAR ch: CHAR;
BEGIN ch := $4142$
END NegHexStrChar.'

check_compile_reject "neg_array_size_ovf" \
'MODULE NegArrOvf;
  VAR a: ARRAY 600000000 OF INTEGER;
END NegArrOvf.'

check_compile_reject "neg_dup_import_sys" \
'MODULE NegDupSys;
  IMPORT SYSTEM, SYSTEM;
END NegDupSys.'

# CLI negative tests
CLI_DUMMY="$TMP_DIR/cli_dummy.Mod"
cat > "$CLI_DUMMY" <<'EOF'
MODULE CliDummy;
END CliDummy.
EOF

check_cli_reject() {
    local name="$1"
    shift
    local err="$TMP_DIR/${name}.err"
    set +e
    run_with_timeout 5 "$OR_PIR" "$@" >/dev/null 2>"$err"
    local rc=$?
    set -e
    if [ "$rc" -eq 0 ]; then
        echo "  FAIL [$name]: expected CLI error, succeeded"
        FAIL=$((FAIL + 1))
    elif [ "$rc" -eq 124 ] || [ "$rc" -ge 128 ]; then
        echo "  FAIL [$name]: CLI crashed or timed out (rc=$rc)"
        cat "$err"
        FAIL=$((FAIL + 1))
    elif grep -q "oberon-pir runtime trap" "$err"; then
        echo "  FAIL [$name]: CLI hit internal runtime trap:"
        cat "$err"
        FAIL=$((FAIL + 1))
    else
        echo "  PASS [$name] (CLI rejected cleanly)"
        PASS=$((PASS + 1))
    fi
}

check_cli_reject "cli_target_generic" --target=generic --no-sym -o "$TMP_DIR/cli.pir" "$CLI_DUMMY"
check_cli_reject "cli_target_empty" --target= --no-sym -o "$TMP_DIR/cli.pir" "$CLI_DUMMY"
check_cli_reject "cli_trailing_o" "$CLI_DUMMY" -o
check_cli_reject "cli_symonly_nosym" --sym-only --no-sym "$CLI_DUMMY"
check_cli_reject "cli_two_inputs" --no-sym -o "$TMP_DIR/cli.pir" "$CLI_DUMMY" "$CLI_DUMMY"

# Test OBERON-8: > 128 exported types .smb symbol-file round-trip
TREF_DIR="$TMP_DIR/many_types"
mkdir -p "$TREF_DIR"
{
    echo "MODULE ManyTypes;"
    echo "  TYPE"
    i=1
    while [ "$i" -le 140 ]; do
        echo "    T${i}* = RECORD f*: INTEGER END;"
        i=$((i + 1))
    done
    echo "    P140* = POINTER TO T140;"
    echo "  PROCEDURE Make*(VAR r: T140);"
    echo "  BEGIN r.f := 140"
    echo "  END Make;"
    echo "END ManyTypes."
} > "$TREF_DIR/ManyTypes.Mod"
cat > "$TREF_DIR/UseMany.Mod" <<'EOF'
MODULE UseMany;
  IMPORT ManyTypes, Out;
  VAR x: ManyTypes.T140; p: ManyTypes.P140;
BEGIN
  ManyTypes.Make(x);
  NEW(p); p.f := x.f + 1;
  Out.Int(p.f, 0); Out.Ln
END UseMany.
EOF
"$OR_PIR" --target="$TARGET" -I "$STD_SMB" --out-dir "$TREF_DIR" -o "$TREF_DIR/ManyTypes.pir" "$TREF_DIR/ManyTypes.Mod"
"$OR_PIR" --target="$TARGET" -I "$STD_SMB" -I "$TREF_DIR" --no-sym --main -o "$TREF_DIR/UseMany.pir" "$TREF_DIR/UseMany.Mod"
"$PIRC" --verify-hir "$TREF_DIR/ManyTypes.pir"
"$PIRC" --verify-hir "$TREF_DIR/UseMany.pir"
"$PIRC" --target="$TARGET" -O2 -c "$TREF_DIR/ManyTypes.pir" -o "$TREF_DIR/ManyTypes.o"
"$PIRC" --target="$TARGET" -O2 -c "$TREF_DIR/UseMany.pir" -o "$TREF_DIR/UseMany.o"
cc "$TREF_DIR/ManyTypes.o" "$TREF_DIR/UseMany.o" "$STD_LIB" -o "$TREF_DIR/UseMany" $PAL_LDFLAGS
if [ "$("$TREF_DIR/UseMany")" = "141" ]; then
    echo "  PASS [many_types_smb] (>128 exported types SMB round-trip)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [many_types_smb]"
    FAIL=$((FAIL + 1))
fi

# Test OBERON-7 + Audit: Cross-target PtrSize allowlist (16/32/64-bit targets)
PSZ_DIR="$TMP_DIR/ptrsize_check"
mkdir -p "$PSZ_DIR"
cat > "$PSZ_DIR/PtrSz.Mod" <<'EOF'
MODULE PtrSz;
  IMPORT SYSTEM;
  PROCEDURE GetSz*(): INTEGER;
  BEGIN RETURN SYSTEM.SIZE(SYSTEM.ADDRESS)
  END GetSz;
END PtrSz.
EOF

check_ptrsize() {
    local tgt="$1"
    local expect="$2"
    local pir="$PSZ_DIR/${tgt}.pir"
    "$OR_PIR" --target="$tgt" --no-sym -o "$pir" "$PSZ_DIR/PtrSz.Mod"
    "$PIRC" --verify-hir "$pir"
    if grep -q "const.i32 ${expect}" "$pir"; then
        echo "  PASS [ptrsize $tgt] (PtrSize=$expect)"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [ptrsize $tgt]: expected const.i32 $expect"
        FAIL=$((FAIL + 1))
    fi
}

check_ptrsize "i686-unknown-linux-gnu" 4
check_ptrsize "x86_64-unknown-linux-gnu" 8
check_ptrsize "wasm64-unknown-wasi" 8
check_ptrsize "z80-unknown-elf" 2
check_ptrsize "stm8-unknown-elf" 2
check_ptrsize "mos6502-unknown-elf" 2

# Audit: 16-bit target open-array _len uses align 4 at offset 4 (not 2) & passes --verify-hir
cat > "$PSZ_DIR/MspOpen.Mod" <<'EOF'
MODULE MspOpen;
  PROCEDURE Sum*(a: ARRAY OF INTEGER): INTEGER;
  BEGIN RETURN LEN(a)
  END Sum;
END MspOpen.
EOF
MSP_PIR="$PSZ_DIR/msp430_open.pir"
"$OR_PIR" --target="msp430-unknown-elf" --no-sym -o "$MSP_PIR" "$PSZ_DIR/MspOpen.Mod"
"$PIRC" --verify-hir "$MSP_PIR"
if grep -q "ptr_add\.iptr %fp, 4" "$MSP_PIR" \
   && grep -q "store\.i32 %p0_len, .*, align 4" "$MSP_PIR" \
   && ! grep -q "ptr_add\.iptr %fp, 2" "$MSP_PIR"; then
    echo "  PASS [msp430_open_array_align] (_len at offset 4 with align 4, HIR verified)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [msp430_open_array_align]: unexpected PIR:"
    cat "$MSP_PIR"
    FAIL=$((FAIL + 1))
fi

# Test 16: PAL runtime migration regressions (PirBufFile, FileExists dir, FileRename, formatting)
run_single_test "16_pal_runtime" "$ROOT/tests/oberon/16_pal_runtime.Mod" \
"exists_dir=ok
bufio_large=ok
rename_del=ok
int=[  -2147483648][  0][42]
hex= 1234ABCD
real=1.5 fix=[  3.125]"

# Test 16b: Unflushed stdout (no trailing newline) flushed cleanly on normal exit via __pir_os_atexit
FLUSH_DIR="$TMP_DIR/atexit_flush"
rm -rf "$FLUSH_DIR"
mkdir -p "$FLUSH_DIR"
cat > "$FLUSH_DIR/FlushExit.Mod" <<'EOF'
MODULE FlushExit;
  IMPORT Out;
BEGIN
  Out.String("flushed_on_exit")
END FlushExit.
EOF
"$OR_PIR" --target="$TARGET" -I "$STD_SMB" --no-sym --main -o "$FLUSH_DIR/FlushExit.pir" "$FLUSH_DIR/FlushExit.Mod"
"$PIRC" --verify-hir "$FLUSH_DIR/FlushExit.pir"
"$PIRC" --target="$TARGET" -O0 -c "$FLUSH_DIR/FlushExit.pir" -o "$FLUSH_DIR/FlushExit_o0.o"
"$PIRC" --target="$TARGET" -O2 -c "$FLUSH_DIR/FlushExit.pir" -o "$FLUSH_DIR/FlushExit_o2.o"
cc "$FLUSH_DIR/FlushExit_o0.o" "$STD_LIB" -o "$FLUSH_DIR/FlushExit_o0" $PAL_LDFLAGS
cc "$FLUSH_DIR/FlushExit_o2.o" "$STD_LIB" -o "$FLUSH_DIR/FlushExit_o2" $PAL_LDFLAGS
if [ "$("$FLUSH_DIR/FlushExit_o0")" = "flushed_on_exit" ] && [ "$("$FLUSH_DIR/FlushExit_o2")" = "flushed_on_exit" ]; then
    echo "  PASS [16b_stdout_atexit_flush] (unflushed PirBufFile stdout flushed on normal exit)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [16b_stdout_atexit_flush]"
    FAIL=$((FAIL + 1))
fi

# Test 16c: Path separator ('/' and '\') & Windows drive prefix handling in ORPir & Files
PATH_DIR="$TMP_DIR/path_sep_drive"
rm -rf "$PATH_DIR"
mkdir -p "$PATH_DIR/sub"
cat > "$PATH_DIR/dir.v1\\noext" <<'EOF'
MODULE PathBack;
END PathBack.
EOF
cat > "$PATH_DIR/C:.Mod" <<'EOF'
MODULE PathDrvDot;
END PathDrvDot.
EOF
cat > "$PATH_DIR/C:hello.Mod" <<'EOF'
MODULE PathDrvStem;
END PathDrvStem.
EOF
(
    cd "$PATH_DIR"
    "$OR_PIR" --target="$TARGET" --no-sym 'dir.v1\noext'
    "$OR_PIR" --target="$TARGET" --no-sym 'C:.Mod'
    "$OR_PIR" --target="$TARGET" --no-sym 'C:hello.Mod'
)
if [ -f "$PATH_DIR/dir.v1\\noext.pir" ] && [ ! -f "$PATH_DIR/dir.pir" ] \
   && [ -f "$PATH_DIR/C:.Mod.pir" ] && [ ! -f "$PATH_DIR/C:.pir" ] \
   && [ -f "$PATH_DIR/C:hello.pir" ]; then
    echo "  PASS [16c_orpir_path_sep_drive] (MakeDefaultOut handles backslash & drive prefix)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [16c_orpir_path_sep_drive]: unexpected outputs:"
    ls -la "$PATH_DIR"
    FAIL=$((FAIL + 1))
fi

# Test 16d: Files.Mod HasDirPart & JoinPath with backslash and Windows drive prefix
cat > "$PATH_DIR/TestFilesPaths.Mod" <<'EOF'
MODULE TestFilesPaths;
  IMPORT Files, ORRT, Out;
  VAR f: Files.File; r: Files.Rider;
BEGIN
  Files.SetOutDir("sub");
  f := Files.New("plain.dat");
  ASSERT(f # NIL); Files.Set(r, f, 0); Files.WriteByte(r, 1); Files.Register(f);
  f := Files.New("C:drv.dat");
  ASSERT(f # NIL); Files.Set(r, f, 0); Files.WriteByte(r, 2); Files.Register(f);
  f := Files.New("a\b.dat");
  ASSERT(f # NIL); Files.Set(r, f, 0); Files.WriteByte(r, 3); Files.Register(f);
  ASSERT(ORRT.FileExists("sub/plain.dat") = 1);
  ASSERT(ORRT.FileExists("C:drv.dat") = 1);
  ASSERT(ORRT.FileExists("sub/C:drv.dat") = 0);
  ASSERT(ORRT.FileExists("a\b.dat") = 1);
  ASSERT(ORRT.FileExists("sub/a\b.dat") = 0);
  Out.String("files_paths=ok"); Out.Ln
END TestFilesPaths.
EOF
"$OR_PIR" --target="$TARGET" -I "$STD_SMB" --no-sym --main -o "$PATH_DIR/TestFilesPaths.pir" "$PATH_DIR/TestFilesPaths.Mod"
"$PIRC" --verify-hir "$PATH_DIR/TestFilesPaths.pir"
"$PIRC" --target="$TARGET" -O2 -c "$PATH_DIR/TestFilesPaths.pir" -o "$PATH_DIR/TestFilesPaths.o"
cc "$PATH_DIR/TestFilesPaths.o" "$STD_LIB" -o "$PATH_DIR/TestFilesPaths" $PAL_LDFLAGS
if [ "$(cd "$PATH_DIR" && ./TestFilesPaths)" = "files_paths=ok" ]; then
    echo "  PASS [16d_files_path_sep_drive] (Files.New/Old respect backslash & drive prefix)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [16d_files_path_sep_drive]"
    FAIL=$((FAIL + 1))
fi

# Test 16e: Target frame & module global alignment clamping (no hardcoded align 8 on 16/32-bit)
cat > "$PSZ_DIR/AlignCheck.Mod" <<'EOF'
MODULE AlignCheck;
  VAR g: INTEGER;
  PROCEDURE Foo*(x: INTEGER): INTEGER;
    VAR a: INTEGER;
  BEGIN a := x + g; RETURN a
  END Foo;
BEGIN g := 7
END AlignCheck.
EOF
"$OR_PIR" --target="i686-unknown-linux-gnu" --no-sym -o "$PSZ_DIR/align32.pir" "$PSZ_DIR/AlignCheck.Mod"
"$PIRC" --verify-hir "$PSZ_DIR/align32.pir"
if grep -q "alloca\.ptr .*, align 4" "$PSZ_DIR/align32.pir" \
   && grep -q "___G, array(.*, i8), align 4" "$PSZ_DIR/align32.pir" \
   && ! grep -q "align 8" "$PSZ_DIR/align32.pir"; then
    echo "  PASS [16e_align_clamp_32] (32-bit target clamps frame & global alignment to 4)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [16e_align_clamp_32]: unexpected PIR:"
    cat "$PSZ_DIR/align32.pir"
    FAIL=$((FAIL + 1))
fi

"$OR_PIR" --target="msp430-unknown-elf" --no-sym -o "$PSZ_DIR/align16.pir" "$PSZ_DIR/AlignCheck.Mod"
"$PIRC" --verify-hir "$PSZ_DIR/align16.pir"
if grep -q "alloca\.ptr .*, align 2" "$PSZ_DIR/align16.pir" \
   && grep -q "___G, array(.*, i8), align 2" "$PSZ_DIR/align16.pir" \
   && ! grep -q "align 8" "$PSZ_DIR/align16.pir"; then
    echo "  PASS [16f_align_clamp_16] (16-bit target clamps frame & global alignment to 2)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [16f_align_clamp_16]: unexpected PIR:"
    cat "$PSZ_DIR/align16.pir"
    FAIL=$((FAIL + 1))
fi

# Test 16g: --ptr-size=<N> override (new target arch, either flag order, override known arch, CLI errors)
"$OR_PIR" --target="future32-unknown-elf" --ptr-size=4 --no-sym -o "$PSZ_DIR/future32.pir" "$PSZ_DIR/PtrSz.Mod"
"$OR_PIR" --ptr-size=2 --target="future16-unknown-elf" --no-sym -o "$PSZ_DIR/future16.pir" "$PSZ_DIR/PtrSz.Mod"
"$OR_PIR" --target="x86_64-unknown-linux-gnu" --ptr-size=4 --no-sym -o "$PSZ_DIR/x32ovr.pir" "$PSZ_DIR/PtrSz.Mod"
"$OR_PIR" --ptr-size 4 --target "future32b-unknown-elf" --no-sym -o "$PSZ_DIR/future32b.pir" "$PSZ_DIR/PtrSz.Mod"
"$PIRC" --verify-hir "$PSZ_DIR/x32ovr.pir"
if grep -q 'const\.i32 4' "$PSZ_DIR/future32.pir" && grep -q 'align 4' "$PSZ_DIR/future32.pir" \
   && grep -q 'const\.i32 2' "$PSZ_DIR/future16.pir" && grep -q 'align 2' "$PSZ_DIR/future16.pir" \
   && grep -q 'const\.i32 4' "$PSZ_DIR/x32ovr.pir" && grep -q 'align 4' "$PSZ_DIR/x32ovr.pir" \
   && grep -q 'const\.i32 4' "$PSZ_DIR/future32b.pir"; then
    echo "  PASS [16g_ptr_size_override] (--ptr-size works for arbitrary arches & either option order)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [16g_ptr_size_override]"
    FAIL=$((FAIL + 1))
fi

check_cli_reject "cli_ptr_size_bad3" --ptr-size=3 --no-sym -o "$TMP_DIR/cli.pir" "$CLI_DUMMY"
check_cli_reject "cli_ptr_size_zero" --ptr-size=0 --no-sym -o "$TMP_DIR/cli.pir" "$CLI_DUMMY"
check_cli_reject "cli_ptr_size_empty" --ptr-size= --no-sym -o "$TMP_DIR/cli.pir" "$CLI_DUMMY"
check_cli_reject "cli_ptr_size_alpha" --ptr-size=abc --no-sym -o "$TMP_DIR/cli.pir" "$CLI_DUMMY"
check_cli_reject "cli_ptr_size_trailing" "$CLI_DUMMY" --ptr-size

# Cross-target codegen smoke test (64-bit & 32-bit targets)
echo "[oberon-pir] Verifying cross-target PIR emission & assembly generation..."
for xtarget in x86_64-unknown-linux-gnu riscv64-unknown-linux-gnu i386-unknown-linux-gnu m68k-unknown-linux-gnu; do
    XDIR="$TMP_DIR/xt_${xtarget}"
    mkdir -p "$XDIR"
    "$OR_PIR" --target="$xtarget" --out-dir "$XDIR" --sym-only "$OR_DIR/stdlib/ORRT.Mod"
    "$OR_PIR" --target="$xtarget" -I "$XDIR" --out-dir "$XDIR" -o "$XDIR/Out.pir" "$OR_DIR/stdlib/Out.Mod"
    "$OR_PIR" --target="$xtarget" -I "$XDIR" --no-sym --main -o "$XDIR/test01.pir" "$ROOT/tests/oberon/01_arith_divmod.Mod"
    "$PIRC" --verify-hir "$XDIR/Out.pir"
    "$PIRC" --verify-hir "$XDIR/test01.pir"
    "$PIRC" --target="$xtarget" -O2 -S "$XDIR/test01.pir" -o "$XDIR/test01.s"
    echo "  PASS [cross-target $xtarget]"
    PASS=$((PASS + 1))
done

echo "[oberon-pir] Summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
