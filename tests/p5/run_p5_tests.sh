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

TARGET_INFO="$("$PIRC" --print-target-info)"
TARGET="${TARGET:-$(printf '%s\n' "$TARGET_INFO" | sed -n 's/^triple=//p')}"
TARGET_PAL="$(printf '%s\n' "$TARGET_INFO" | sed -n 's/^pal=//p')"
if [ "$TARGET_PAL" = "posix" ]; then
    LINK_LIBS=(-lpthread -lm)
elif [ "$TARGET_PAL" = "win32" ]; then
    LINK_LIBS=(-lm)
else
    LINK_LIBS=()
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
    cc "$obj0" "$RT_LIB" -o "$bin0" "${LINK_LIBS[@]}"
    "$bin0" > "$out0"

    "$PIRC" --target="$TARGET" -O2 -c "$pir" -o "$obj2"
    cc "$obj2" "$RT_LIB" -o "$bin2" "${LINK_LIBS[@]}"
    "$bin2" > "$out2"

    "$P5_PIR" --target="$TARGET" --no-checks -o "$pir_nc" "$src"
    "$PIRC" --verify-hir "$pir_nc"
    "$PIRC" --target="$TARGET" -O2 -c "$pir_nc" -o "$objnc"
    cc "$objnc" "$RT_LIB" -o "$binnc" "${LINK_LIBS[@]}"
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

run_stdin_test() {
    local name="$1"
    local src="$2"
    local stdin_file="$3"
    local expected="$4"

    local pir="$TMP_DIR/${name}.pir"
    local pir_nc="$TMP_DIR/${name}_nc.pir"
    local pir_dm="$TMP_DIR/${name}_dm.pir"
    local src_dm="$TMP_DIR/${name}_dm.pas"
    local obj0="$TMP_DIR/${name}_o0.o"
    local obj2="$TMP_DIR/${name}_o2.o"
    local objnc="$TMP_DIR/${name}_nc.o"
    local objdm="$TMP_DIR/${name}_dm.o"
    local bin0="$TMP_DIR/${name}_o0"
    local bin2="$TMP_DIR/${name}_o2"
    local binnc="$TMP_DIR/${name}_nc"
    local bindm="$TMP_DIR/${name}_dm"
    local out0="$TMP_DIR/${name}_o0.out"
    local out2="$TMP_DIR/${name}_o2.out"
    local outnc="$TMP_DIR/${name}_nc.out"
    local outdm="$TMP_DIR/${name}_dm.out"
    local expf="$TMP_DIR/${name}.exp"

    printf '%s\n' "$expected" > "$expf"

    if ! "$P5_PIR" --target="$TARGET" -o "$pir" "$src" 2>"$TMP_DIR/${name}.err"; then
        echo "  FAIL [$name]: p5-pir failed:"
        cat "$TMP_DIR/${name}.err"
        FAIL=$((FAIL + 1))
        return
    fi

    "$PIRC" --verify-hir "$pir"
    "$PIRC" --target="$TARGET" -O0 -c "$pir" -o "$obj0"
    cc "$obj0" "$RT_LIB" -o "$bin0" "${LINK_LIBS[@]}"
    "$bin0" < "$stdin_file" > "$out0"

    "$PIRC" --target="$TARGET" -O2 -c "$pir" -o "$obj2"
    cc "$obj2" "$RT_LIB" -o "$bin2" "${LINK_LIBS[@]}"
    "$bin2" < "$stdin_file" > "$out2"

    "$P5_PIR" --target="$TARGET" --no-checks -o "$pir_nc" "$src"
    "$PIRC" --verify-hir "$pir_nc"
    "$PIRC" --target="$TARGET" -O2 -c "$pir_nc" -o "$objnc"
    cc "$objnc" "$RT_LIB" -o "$binnc" "${LINK_LIBS[@]}"
    "$binnc" < "$stdin_file" > "$outnc"

    { printf '{$d-}\n'; cat "$src"; } > "$src_dm"
    "$P5_PIR" --target="$TARGET" -o "$pir_dm" "$src_dm"
    "$PIRC" --verify-hir "$pir_dm"
    "$PIRC" --target="$TARGET" -O2 -c "$pir_dm" -o "$objdm"
    cc "$objdm" "$RT_LIB" -o "$bindm" "${LINK_LIBS[@]}"
    "$bindm" < "$stdin_file" > "$outdm"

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
    if ! diff -u "$out2" "$outdm"; then
        echo "  FAIL [$name]: checked vs {\$d-} output mismatch"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! diff -u "$expf" "$out2"; then
        echo "  FAIL [$name]: output mismatch vs expected"
        FAIL=$((FAIL + 1))
        return
    fi

    echo "  PASS [$name] (-O0 == -O2 == --no-checks == {\$d-} == expected)"
    PASS=$((PASS + 1))
}

run_trap_test() {
    local name="$1"
    local code="$2"
    local expect_err="$3"
    local stdin_data="${4:-}"

    local src="$TMP_DIR/trap_${name}.pas"
    local pir="$TMP_DIR/trap_${name}.pir"
    local obj="$TMP_DIR/trap_${name}.o"
    local bin="$TMP_DIR/trap_${name}"
    local errf="$TMP_DIR/trap_${name}.err"

    printf '%s\n' "$code" > "$src"

    if ! "$P5_PIR" --target="$TARGET" -o "$pir" "$src" 2>"$errf"; then
        echo "  FAIL [trap_${name}]: p5-pir unexpectedly failed to compile:"
        cat "$errf"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$PIRC" --verify-hir "$pir" 2>"$errf"; then
        echo "  FAIL [trap_${name}]: --verify-hir failed:"
        cat "$errf"
        FAIL=$((FAIL + 1))
        return
    fi
    "$PIRC" --target="$TARGET" -O2 -c "$pir" -o "$obj"
    cc "$obj" "$RT_LIB" -o "$bin" "${LINK_LIBS[@]}"

    local rc=0
    set +e
    if [ -n "$stdin_data" ]; then
        printf '%s\n' "$stdin_data" | "$bin" >/dev/null 2>"$errf"
        rc=$?
    else
        "$bin" >/dev/null 2>"$errf"
        rc=$?
    fi
    set -e

    if [ "$rc" -eq 0 ]; then
        echo "  FAIL [trap_${name}]: expected non-zero runtime trap, exited 0"
        FAIL=$((FAIL + 1))
        return
    fi
    if [ "$rc" -ge 128 ]; then
        echo "  FAIL [trap_${name}]: crashed with signal (rc=$rc) instead of clean P5 trap"
        cat "$errf"
        FAIL=$((FAIL + 1))
        return
    fi
    if [ -n "$expect_err" ] && ! grep -qF "$expect_err" "$errf"; then
        echo "  FAIL [trap_${name}]: stderr missing '$expect_err' (got: $(cat "$errf"))"
        FAIL=$((FAIL + 1))
        return
    fi

    echo "  PASS [trap_${name}] (trapped rc=$rc: $expect_err)"
    PASS=$((PASS + 1))
}

run_neg_compile_test() {
    local name="$1"
    local code="$2"

    local src="$TMP_DIR/neg_${name}.pas"
    local pir="$TMP_DIR/neg_${name}.pir"
    local errf="$TMP_DIR/neg_${name}.err"

    printf '%s\n' "$code" > "$src"

    local rc=0
    set +e
    "$P5_PIR" --target="$TARGET" -o "$pir" "$src" >/dev/null 2>"$errf"
    rc=$?
    set -e

    if [ "$rc" -eq 0 ]; then
        echo "  FAIL [neg_${name}]: expected compile rejection, succeeded"
        FAIL=$((FAIL + 1))
        return
    fi
    if [ "$rc" -ge 128 ]; then
        echo "  FAIL [neg_${name}]: compiler crashed with signal (rc=$rc)"
        cat "$errf"
        FAIL=$((FAIL + 1))
        return
    fi
    if grep -qE "P5 runtime error|AddressSanitizer|UndefinedBehaviorSanitizer" "$errf"; then
        echo "  FAIL [neg_${name}]: compiler hit runtime trap/sanitizer error:"
        cat "$errf"
        FAIL=$((FAIL + 1))
        return
    fi

    echo "  PASS [neg_${name}] (cleanly rejected rc=$rc)"
    PASS=$((PASS + 1))
}

run_neg_cli_test() {
    local name="$1"
    local expect_err="$2"
    shift 2

    local errf="$TMP_DIR/cli_${name}.err"
    local rc=0
    set +e
    "$P5_PIR" "$@" >/dev/null 2>"$errf"
    rc=$?
    set -e

    if [ "$rc" -eq 0 ]; then
        echo "  FAIL [neg_cli_${name}]: expected CLI error, succeeded"
        FAIL=$((FAIL + 1))
        return
    fi
    if [ "$rc" -ge 128 ]; then
        echo "  FAIL [neg_cli_${name}]: driver crashed with signal (rc=$rc)"
        FAIL=$((FAIL + 1))
        return
    fi
    if [ -n "$expect_err" ] && ! grep -qF "$expect_err" "$errf"; then
        echo "  FAIL [neg_cli_${name}]: stderr missing '$expect_err' (got: $(cat "$errf"))"
        FAIL=$((FAIL + 1))
        return
    fi

    echo "  PASS [neg_cli_${name}] (rejected: $expect_err)"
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

run_single_test "11_audit_regressions" "$ROOT/tests/p5/11_audit_regressions.pas" \
"retbuf=211,211.75,236.75
dead_case=77
promo130=8515,1,2
set_pool= true,false, true,false, true
proc_pool=1,2,17
self_mov=3,96,192
undisc=42
formal_arr=42
fwd_formal=110
ret_sub=7
bin_real=3.14
bin_sub=5;77,20,30,40
pack_enum=11,22;11,11,22
zero_for=0
empty_set= true,false,false,false,false,false,false, true,false, true,false
round=4503599627370497,0
fmt_neg0=|  0.00|
fmt_sci=|-1.5000000000000000000000e+000|
eof_out= true
heap_churn=50000
local_files=11325
driver_str=*** Error: user message
str250=A,M,Z"

run_single_test "13_pvs_conformance" "$ROOT/tests/p5/13_pvs_conformance.pas" \
"mixed_set= true, true
shadow_ret=7,9
extbin=42K, true
page_txt=A,12,B,12
long_dispose=ok
fwd_ok=54"

# Test 12: Text read into 1-byte subrange array element (checked, --no-checks, {$d-}) + 260-zero real
{ printf '7\n'; printf '0%.0s' $(seq 1 260); printf '.5\n'; } > "$TMP_DIR/12_stdin_read.in"
run_stdin_test "12_stdin_read" "$ROOT/tests/p5/12_stdin_read.pas" "$TMP_DIR/12_stdin_read.in" \
"7 42 43 44
0.5"

# Test 09: ISO 7185 subrange runtime trap (checked traps non-zero; --no-checks runs)
echo "  Running runtime check trap tests..."
"$P5_PIR" --target="$TARGET" -o "$TMP_DIR/09_chk.pir" "$ROOT/tests/p5/09_runtime_trap.pas"
"$PIRC" --verify-hir "$TMP_DIR/09_chk.pir"
"$PIRC" --target="$TARGET" -O2 -c "$TMP_DIR/09_chk.pir" -o "$TMP_DIR/09_chk.o"
cc "$TMP_DIR/09_chk.o" "$RT_LIB" -o "$TMP_DIR/09_chk" "${LINK_LIBS[@]}"
if "$TMP_DIR/09_chk" >/dev/null 2>"$TMP_DIR/09_chk.err"; then
    echo "  FAIL [09_runtime_trap]: expected non-zero trap on subrange violation"
    FAIL=$((FAIL + 1))
else
    "$P5_PIR" --target="$TARGET" --no-checks -o "$TMP_DIR/09_nc.pir" "$ROOT/tests/p5/09_runtime_trap.pas"
    "$PIRC" --verify-hir "$TMP_DIR/09_nc.pir"
    "$PIRC" --target="$TARGET" -O2 -c "$TMP_DIR/09_nc.pir" -o "$TMP_DIR/09_nc.o"
    cc "$TMP_DIR/09_nc.o" "$RT_LIB" -o "$TMP_DIR/09_nc" "${LINK_LIBS[@]}"
    out_nc="$("$TMP_DIR/09_nc")"
    if [ "$out_nc" = "escaped=15" ]; then
        echo "  PASS [09_runtime_trap] (checked trapped, --no-checks printed escaped=15)"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [09_runtime_trap]: --no-checks printed '$out_nc'"
        FAIL=$((FAIL + 1))
    fi
fi

# Additional runtime trap regression tests
run_trap_test "chr300" \
    'program T(output); var n: integer; c: char; begin n := 300; c := chr(n); writeln(c) end.' \
    "value out of range"
run_trap_test "variant_tag" \
    'program T(output); type Tag12 = 1..2; Rec = record case tag: Tag12 of 1: (a: integer); 2: (b: real) end; var r: Rec; n: integer; begin n := 257; r.tag := n; writeln(r.tag) end.' \
    "value out of range"
run_trap_test "trunc_overflow" \
    'program T(output); var x: real; begin x := 1.0e30; writeln(trunc(x)) end.' \
    "real argument out of range"
run_trap_test "exp_overflow" \
    'program T(output); var x: real; begin x := 1000.0; writeln(exp(x)) end.' \
    "real argument out of range"
run_trap_test "div_int64_min" \
    'program T(output); var a, b, c: integer; begin a := -maxint - 1; b := -1; c := a div b; writeln(c) end.' \
    "arithmetic overflow"
run_trap_test "read_real_overflow" \
    'program T(input, output); var r: real; begin read(r); writeln(r) end.' \
    "real input overflow" \
    "1e500"
run_trap_test "dispose_tag_short_after_long" \
    'program T(output); type R = record case t: boolean of true: (a: integer); false: (b: char) end; var p: ^R; begin new(p, true); dispose(p) end.' \
    "new/dispose tags mismatch"
run_trap_test "dispose_tag_count_mismatch" \
    'program T(output); type Tag2 = 1..2; R = record case t1: boolean of false: (q: integer); true: (case t2: Tag2 of 1: (a: integer); 2: (b: char)) end; var p: ^R; begin new(p, true, 1); dispose(p, true) end.' \
    "new/dispose tags mismatch"
run_trap_test "dispose_tag_val_mismatch" \
    'program T(output); type R = record case t: boolean of true: (a: integer); false: (b: char) end; var p: ^R; begin new(p, true); dispose(p, false) end.' \
    "new/dispose tags mismatch"

# Negative compile-error & driver CLI tests
echo "  Running negative compile-error & CLI rejection tests..."
run_neg_compile_test "type_error" \
    'program Bad(output); var x: integer; begin x := true end.'
run_neg_compile_test "ord_real" \
    'program Bad(output); begin writeln(ord(1.5)) end.'
run_neg_compile_test "ord_ptr" \
    'program Bad(output); var p: ^integer; begin new(p); writeln(ord(p)) end.'
run_neg_compile_test "formal_sin" \
    'program Bad(output); function Apply(function f(x: real): real): real; begin Apply := f(1.0) end; begin writeln(Apply(sin)) end.'
run_neg_compile_test "formal_writeln" \
    'program Bad(output); procedure Run(procedure p); begin p end; begin Run(writeln) end.'
run_neg_compile_test "formal_few_args" \
    'program Bad(output); procedure P(a, b: integer); begin writeln(a + b) end; procedure CallIt(procedure f(a, b: integer)); begin f(1) end; begin CallIt(P) end.'
run_neg_compile_test "formal_ret_nested" \
    'program Bad(output); procedure Outer(procedure p(function f: integer)); begin end; procedure BadP(function f: real); begin end; begin Outer(BadP) end.'
run_neg_compile_test "int_overflow" \
    'program Bad(output); var x: integer; begin x := 9223372036854775809; writeln(x) end.'
run_neg_compile_test "set_range_mismatch" \
    "program Bad(output); var s: set of 0..255; begin s := [1..'a'] end."
run_neg_compile_test "packed_heap_var" \
    'program Bad(output); type Sub100 = 0..100; Rec = packed record a: Sub100; b: char end; var p: ^Rec; procedure Inc1(var x: Sub100); begin x := 1 end; begin new(p); p^.a := 0; Inc1(p^.a) end.'
run_neg_compile_test "huge_case" \
    'program Bad(output); var x: integer; begin x := 0; case x of -maxint: writeln(1); maxint: writeln(2) end end.'
run_neg_compile_test "subrange_str" \
    "program Bad(output); type t = 1..'abc'; var x: t; begin x := 1 end."
run_neg_compile_test "undecl_func" \
    'program Bad(output); var x: integer; begin x := undecl(1); writeln(x) end.'
run_neg_compile_test "pvs_dev043_rec_fwd_shadow" \
    'program Bad(output); type rec = record ptr: ^fred; fred: integer end; fred = rec; begin end.'
run_neg_compile_test "pvs_dev043_nested_rec_fwd_shadow" \
    'program Bad(output); type rec = record inner: record p: ^fred end; fred: integer end; fred = integer; begin end.'
run_neg_compile_test "pvs_dev110_func_deref_lhs" \
    'program Bad(output); type ptr = ^integer; function f: ptr; var p: ptr; begin new(p); f := p; f^ := 10 end; begin end.'
run_neg_compile_test "pvs_dev113_fwd_dup_params" \
    'program Bad(output); procedure one(var a: integer); forward; procedure one(var a: integer); begin a := 1 end; begin end.'
run_neg_compile_test "pvs_dev116_fwd_func_dup_params" \
    'program Bad(output); function f(b: boolean): boolean; forward; function f(b: boolean): boolean; begin f := true end; begin end.'
run_neg_compile_test "pvs_dev126_param_missing_semi" \
    'program Bad(output); procedure p(var i: integer var j: integer); begin i := j end; begin end.'
run_neg_compile_test "pvs_dev141_param_congruity_sec" \
    'program Bad(output); var a, b: integer; procedure p(procedure f(var x, y: integer)); begin f(a, b) end; procedure act(var x: integer; var y: integer); begin end; begin p(act) end.'
run_neg_compile_test "pvs_dev151_pack_unpacked" \
    'program Bad(output); var a, b: array[1..2] of integer; begin a[1] := 1; a[2] := 2; pack(a, 1, b) end.'
run_neg_compile_test "pvs_dev152_unpack_packed" \
    'program Bad(output); var a, b: packed array[1..2] of integer; begin a[1] := 1; a[2] := 2; unpack(a, b, 1) end.'
run_neg_compile_test "pvs_dev234_for_val_param" \
    'program Bad(output); procedure p(i: integer); begin for i := 1 to 5 do writeln(i) end; begin p(1) end.'
run_neg_compile_test "pvs_dev264_fwd_ptr_redecl" \
    'program Bad(output); type q = ^integer; r = record a: char end; var v: q; procedure integer; begin end; begin integer end.'
run_neg_compile_test "pvs_dev266_rec_missing_semi_case" \
    'program Bad(output); var r: record a: integer case s: boolean of true: (b: integer); false: (c: integer) end; begin end.'
run_neg_compile_test "pvs_lev1_conformant_array" \
    'program Bad(output); function sum(var a: array[l..u: integer] of integer): integer; var s, i: integer; begin s := 0; for i := l to u do s := s + a[i]; sum := s end; begin end.'
run_neg_compile_test "pvs_undecl_ext_file" \
    'program Bad(output, missing); begin writeln(1) end.'
run_neg_compile_test "pvs_nonfile_ext_param" \
    'program Bad(output, x); var x: integer; begin x := 1; writeln(x) end.'

printf 'program Ok(output); begin writeln(1) end.\n' > "$TMP_DIR/cli_ok.pas"
run_neg_cli_test "missing_o" "requires an argument" -o
run_neg_cli_test "dup_input" "multiple input files" "$TMP_DIR/cli_ok.pas" "$TMP_DIR/cli_ok.pas"
run_neg_cli_test "empty_pcom" "requires a non-empty path" --pcom= "$TMP_DIR/cli_ok.pas"
run_neg_cli_test "empty_p5_to_pir" "requires a non-empty path" --p5-to-pir= "$TMP_DIR/cli_ok.pas"
run_neg_cli_test "empty_pirc" "requires a non-empty path" --pirc= "$TMP_DIR/cli_ok.pas"

# PAL temp-file cleanup & default target-info (no --target) regression test
echo "  Running PAL temp-file cleanup & default target-info tests..."
PAL_TMP_DIR="$TMP_DIR/pal_tmp_check"
rm -rf "$PAL_TMP_DIR"
mkdir -p "$PAL_TMP_DIR"
TMPDIR="$PAL_TMP_DIR" PIRC="$PIRC" "$P5_PIR" -o "$TMP_DIR/pal_default.pir" "$ROOT/tests/p5/08_files_text_binary.pas"
"$PIRC" --verify-hir "$TMP_DIR/pal_default.pir"
"$PIRC" --target="$TARGET" -O0 -c "$TMP_DIR/pal_default.pir" -o "$TMP_DIR/pal_default_o0.o"
cc "$TMP_DIR/pal_default_o0.o" "$RT_LIB" -o "$TMP_DIR/pal_default_o0" "${LINK_LIBS[@]}"
"$PIRC" --target="$TARGET" -O2 -c "$TMP_DIR/pal_default.pir" -o "$TMP_DIR/pal_default_o2.o"
cc "$TMP_DIR/pal_default_o2.o" "$RT_LIB" -o "$TMP_DIR/pal_default_o2" "${LINK_LIBS[@]}"
TMPDIR="$PAL_TMP_DIR" "$TMP_DIR/pal_default_o0" > "$TMP_DIR/pal_default_o0.out"
TMPDIR="$PAL_TMP_DIR" "$TMP_DIR/pal_default_o2" > "$TMP_DIR/pal_default_o2.out"
leaked_temps="$(ls -A "$PAL_TMP_DIR" | wc -l | tr -d ' ')"
if [ "$leaked_temps" -ne 0 ]; then
    echo "  FAIL [pal_temp_cleanup]: leaked $leaked_temps temp files in $PAL_TMP_DIR"
    ls -la "$PAL_TMP_DIR"
    FAIL=$((FAIL + 1))
elif ! diff -u "$TMP_DIR/pal_default_o0.out" "$TMP_DIR/pal_default_o2.out"; then
    echo "  FAIL [pal_temp_cleanup]: -O0 vs -O2 mismatch without --target"
    FAIL=$((FAIL + 1))
else
    echo "  PASS [pal_temp_cleanup] (0 leaked temp files; default pirc --print-target-info -O0 == -O2)"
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

# Cross-target big-endian codegen & byte-param normalization verification (s390x)
cat > "$TMP_DIR/be_byte_params.pas" << 'EOF'
program BigEndianByteParams(output);
type
  Sub100 = 0..100;
procedure Show(c: char; b: boolean; n: Sub100);
begin
  writeln(c, ' ', b:5, ' ', n:1)
end;
begin
  Show('A', true, 42)
end.
EOF
"$P5_PIR" --target=s390x-unknown-linux-gnu -o "$TMP_DIR/be_s390x.pir" "$TMP_DIR/be_byte_params.pas"
"$PIRC" --verify-hir "$TMP_DIR/be_s390x.pir"
"$PIRC" --target=s390x-unknown-linux-gnu -O2 -c "$TMP_DIR/be_s390x.pir" -o "$TMP_DIR/be_s390x.o"
"$P5_PIR" --target=x86_64-unknown-linux-gnu -o "$TMP_DIR/le_x86_64.pir" "$TMP_DIR/be_byte_params.pas"

be_copy="$(sed -n '/^copy_args:/,/^body_start:/p' "$TMP_DIR/be_s390x.pir")"
le_copy="$(sed -n '/^copy_args:/,/^body_start:/p' "$TMP_DIR/le_x86_64.pir")"
be_ok=1
for off7 in -57 -65 -73; do
    if ! printf '%s\n' "$be_copy" | grep -qE "ptr_add\.i64 %v[0-9]+, ${off7}$"; then
        echo "  FAIL [cross_target_s390x_be]: missing big-endian LSB ptr_add (${off7}) in copy_args"
        be_ok=0
    fi
done
if [ "$(printf '%s\n' "$be_copy" | grep -c 'load\.i8')" -lt 3 ] || \
   [ "$(printf '%s\n' "$be_copy" | grep -c 'store\.i8')" -lt 3 ]; then
    echo "  FAIL [cross_target_s390x_be]: missing load.i8/store.i8 byte-param normalization in copy_args"
    be_ok=0
fi
if printf '%s\n' "$le_copy" | grep -qE "load\.i8|store\.i8"; then
    echo "  FAIL [cross_target_s390x_be]: little-endian copy_args unexpectedly emitted byte normalization"
    be_ok=0
fi
if [ "$be_ok" -eq 1 ]; then
    echo "  PASS [cross_target_s390x_be] (s390x --verify-hir + -O2 -c + BE +7 load.i8/store.i8 normalization)"
    PASS=$((PASS + 1))
else
    FAIL=$((FAIL + 1))
fi

echo ""
echo "[p5-pir] Summary: PASS=$PASS FAIL=$FAIL"
[ "$FAIL" -eq 0 ]
