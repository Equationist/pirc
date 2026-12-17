#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# End-to-end test suite for p5-pir (Pascal-P5 ISO/IEC 7185 -> PIR v1.0.0 compiler).

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PIRC="${PIRC:-$ROOT/build/pirc}"
P5_DIR="$ROOT/frontends/p5-pir"
P5_PIR="$P5_DIR/bin/p5-pir"
TMP_DIR="$P5_DIR/build/test_out"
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

RT_LIB="$P5_DIR/build/runtime/$TARGET/libp5rt.a"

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

    if ! "$P5_PIR" --target="$TARGET" -o "$pir" "$src" 2>"$TMP_DIR/${name}.err"; then
        echo "  FAIL [$name]: p5-pir failed:"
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
    cc "$obj0" "$RT_LIB" -o "$bin0" -lm
    "$bin0" > "$out0"

    "$PIRC" --target="$TARGET" -O2 -c "$pir" -o "$obj2"
    cc "$obj2" "$RT_LIB" -o "$bin2" -lm
    "$bin2" > "$out2"

    "$P5_PIR" --target="$TARGET" --no-checks -o "$pir_nc" "$src"
    "$PIRC" --verify-hir "$pir_nc"
    "$PIRC" --target="$TARGET" -O2 -c "$pir_nc" -o "$objnc"
    cc "$objnc" "$RT_LIB" -o "$binnc" -lm
    "$binnc" > "$outnc"

    if ! diff -u "$out0" "$out2"; then
        echo "  FAIL [$name]: -O0 vs -O2 output mismatch"
        FAIL=$((FAIL + 1))
        return
    fi

    if ! diff -u "$out2" "$outnc"; then
        echo "  FAIL [$name]: checked vs --no-checks output mismatch"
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

echo "[p5-pir] Running Pascal-P5 (ISO/IEC 7185) -> PIR end-to-end tests ($TARGET)..."

run_single_test "01_arith_divmod" "$ROOT/tests/p5/01_arith_divmod.pas" \
"div=-2 mod=2
pos_div=2 pos_mod=1
exact_div=-2 exact_mod=0
abs=42 sqr=81 odd= true false
chr=A ord=90
enum=0,1,2
sub=5"

run_single_test "02_control_flow" "$ROOT/tests/p5/02_control_flow.pas" \
"for_up=55
for_down=30
gcd=21
repeat=256
case=2120
sparse=42
ipj_local=11
ipj_global=102"

run_single_test "03_arrays_pack_strings" "$ROOT/tests/p5/03_arrays_pack_strings.pas" \
"mat_sum=198
char_arr=1,3,5
str=PascalP5 cmp= true,false, true
unpack=..PascalP5..
pack=PaXYalP5"

run_single_test "04_sets_256" "$ROOT/tests/p5/04_sets_256.pas" \
"union_cnt=15
inter_cnt=8
diff_cnt=5
rel= true, true,false, true
mem= true,false, true
consonants=21"

run_single_test "05_records_variants_with" "$ROOT/tests/p5/05_records_variants_with.pas" \
"p1=42 p2=35
p3=42,7
with=33
disposed=ok"

run_single_test "06_procs_nested_formal" "$ROOT/tests/p5/06_procs_nested_formal.pas" \
"nested=291
fib10=55
swap=99,11"

run_single_test "07_reals_math" "$ROOT/tests/p5/07_reals_math.pas" \
"pi= 3.14159
trig= 0.500, 0.500
sqrt= 1.4142 exp_ln= 5.000
trunc=3,-3
round=4,-4
abs_sqr= 2.5,2.25"

run_single_test "08_files_text_binary" "$ROOT/tests/p5/08_files_text_binary.pas" \
"text_nums=123,-456 chars=AB lines=1
bin=10X;20Y;30Z;"

run_single_test "10_algo_stress" "$ROOT/tests/p5/10_algo_stress.pas" \
"primes_1000=168
sorted=5,9,16,20,24,98
ack_3_4=125"

# Test 09: ISO 7185 subrange runtime trap (checked traps non-zero; --no-checks runs)
echo "  Running runtime check trap test [09_runtime_trap]..."
"$P5_PIR" --target="$TARGET" -o "$TMP_DIR/09_chk.pir" "$ROOT/tests/p5/09_runtime_trap.pas"
"$PIRC" --verify-hir "$TMP_DIR/09_chk.pir"
"$PIRC" --target="$TARGET" -O2 -c "$TMP_DIR/09_chk.pir" -o "$TMP_DIR/09_chk.o"
cc "$TMP_DIR/09_chk.o" "$RT_LIB" -o "$TMP_DIR/09_chk" -lm
if "$TMP_DIR/09_chk" >/dev/null 2>"$TMP_DIR/09_chk.err"; then
    echo "  FAIL [09_runtime_trap]: expected non-zero trap on subrange violation"
    FAIL=$((FAIL + 1))
else
    "$P5_PIR" --target="$TARGET" --no-checks -o "$TMP_DIR/09_nc.pir" "$ROOT/tests/p5/09_runtime_trap.pas"
    "$PIRC" --verify-hir "$TMP_DIR/09_nc.pir"
    "$PIRC" --target="$TARGET" -O2 -c "$TMP_DIR/09_nc.pir" -o "$TMP_DIR/09_nc.o"
    cc "$TMP_DIR/09_nc.o" "$RT_LIB" -o "$TMP_DIR/09_nc" -lm
    out_nc="$("$TMP_DIR/09_nc")"
    if [ "$out_nc" = "escaped=15" ]; then
        echo "  PASS [09_runtime_trap] (checked trapped, --no-checks printed escaped=15)"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [09_runtime_trap]: --no-checks printed '$out_nc'"
        FAIL=$((FAIL + 1))
    fi
fi

# Negative compile-error test
echo "  Running negative compile-error rejection test..."
printf 'program Bad(output); var x: integer; begin x := true end.\n' > "$TMP_DIR/bad.pas"
if "$P5_PIR" --target="$TARGET" -o "$TMP_DIR/bad.pir" "$TMP_DIR/bad.pas" >/dev/null 2>&1; then
    echo "  FAIL [neg_type_error]: expected p5-pir to reject type error"
    FAIL=$((FAIL + 1))
else
    echo "  PASS [neg_type_error] (rejected invalid ISO 7185 program)"
    PASS=$((PASS + 1))
fi

# Cross-target PIR verification & codegen smoke check (x86_64 + riscv64)
echo "  Running cross-target PIR verification & codegen checks..."
for xtarget in x86_64-unknown-linux-gnu riscv64-unknown-linux-gnu; do
    "$P5_PIR" --target="$xtarget" -o "$TMP_DIR/x_${xtarget}.pir" "$ROOT/tests/p5/10_algo_stress.pas"
    "$PIRC" --verify-hir "$TMP_DIR/x_${xtarget}.pir"
    "$PIRC" --target="$xtarget" -O2 -c "$TMP_DIR/x_${xtarget}.pir" -o "$TMP_DIR/x_${xtarget}.o"
done
echo "  PASS [cross_target_codegen] (x86_64-unknown-linux-gnu, riscv64-unknown-linux-gnu)"
PASS=$((PASS + 1))

echo ""
echo "[p5-pir] Summary: PASS=$PASS FAIL=$FAIL"
[ "$FAIL" -eq 0 ]
