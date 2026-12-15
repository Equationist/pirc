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
if [ "$HOST_OS" = "Darwin" ] && [ "$HOST_ARCH" = "arm64" ]; then
    TARGET="aarch64-apple-darwin"
elif [ "$HOST_OS" = "Darwin" ]; then
    TARGET="x86_64-apple-darwin"
elif [ "$HOST_ARCH" = "aarch64" ] || [ "$HOST_ARCH" = "arm64" ]; then
    TARGET="aarch64-unknown-linux-gnu"
else
    TARGET="x86_64-unknown-linux-gnu"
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
cc "$SEP_DIR/Shapes.o" "$SEP_DIR/Circles.o" "$SEP_DIR/Main08.o" "$STD_LIB" -o "$SEP_DIR/Main08" -lm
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
T10_PIR="$TMP_DIR/10_case_trap.pir"
T10_OBJ="$TMP_DIR/10_case_trap.o"
T10_BIN="$TMP_DIR/10_case_trap"
"$OR_PIR" --target="$TARGET" -I "$STD_SMB" --no-sym --main -o "$T10_PIR" "$ROOT/tests/oberon/10_case_trap.Mod"
"$PIRC" --verify-hir "$T10_PIR"
"$PIRC" --target="$TARGET" -O2 -c "$T10_PIR" -o "$T10_OBJ"
cc "$T10_OBJ" "$STD_LIB" -o "$T10_BIN" -lm
if "$T10_BIN" >"$TMP_DIR/10_case_trap.out" 2>"$TMP_DIR/10_case_trap.err"; then
    echo "  FAIL [10_case_trap]: expected runtime trap, exited 0"
    FAIL=$((FAIL + 1))
elif grep -q "trap 6" "$TMP_DIR/10_case_trap.err"; then
    echo "  PASS [10_case_trap] (unmatched CASE traps with trap 6)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [10_case_trap]: unexpected stderr:"
    cat "$TMP_DIR/10_case_trap.err"
    FAIL=$((FAIL + 1))
fi

# Negative compile tests (OBERON-2 pointer AddOp; OBERON-5 reversed/duplicate/overlapping CASE)
check_compile_reject() {
    local name="$1"
    local code="$2"
    local src="$TMP_DIR/${name}.Mod"
    local pir="$TMP_DIR/${name}.pir"
    printf '%s\n' "$code" > "$src"
    if "$OR_PIR" --target="$TARGET" -I "$STD_SMB" --no-sym -o "$pir" "$src" >/dev/null 2>"$TMP_DIR/${name}.err"; then
        echo "  FAIL [$name]: expected compile error, succeeded"
        FAIL=$((FAIL + 1))
    else
        echo "  PASS [$name] (rejected as expected)"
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
cc "$TREF_DIR/ManyTypes.o" "$TREF_DIR/UseMany.o" "$STD_LIB" -o "$TREF_DIR/UseMany" -lm
if [ "$("$TREF_DIR/UseMany")" = "141" ]; then
    echo "  PASS [many_types_smb] (>128 exported types SMB round-trip)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [many_types_smb]"
    FAIL=$((FAIL + 1))
fi

# Test OBERON-7: 64-bit arch allowlist (i686 -> PtrSize=4, x86_64 -> PtrSize=8)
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
"$OR_PIR" --target="i686-unknown-linux-gnu" --no-sym -o "$PSZ_DIR/i686.pir" "$PSZ_DIR/PtrSz.Mod"
"$OR_PIR" --target="x86_64-unknown-linux-gnu" --no-sym -o "$PSZ_DIR/x86_64.pir" "$PSZ_DIR/PtrSz.Mod"
"$PIRC" --verify-hir "$PSZ_DIR/i686.pir"
"$PIRC" --verify-hir "$PSZ_DIR/x86_64.pir"
if grep -q "const.i32 4" "$PSZ_DIR/i686.pir" && grep -q "const.i32 8" "$PSZ_DIR/x86_64.pir"; then
    echo "  PASS [ptrsize_allowlist] (i686=4, x86_64=8)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [ptrsize_allowlist]"
    FAIL=$((FAIL + 1))
fi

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
