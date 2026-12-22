#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# End-to-end test suite for f77-pir (Fortran 77 -> PIR v1.0.0 frontend).

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PIRC="${PIRC:-$ROOT/build/pirc}"
F77_DIR="$ROOT/frontends/f77-pir"
F77_PIR="$F77_DIR/f77-pir"
RT_LIB="$F77_DIR/build/libf77rt.a"
TMP_DIR="$F77_DIR/build/test_out"
mkdir -p "$TMP_DIR"

TARGET_INFO="$("$PIRC" --print-target-info)"
TARGET="${TARGET:-$(printf '%s\n' "$TARGET_INFO" | sed -n 's/^triple=//p')}"
TARGET_PAL="$(printf '%s\n' "$TARGET_INFO" | sed -n 's/^pal=//p')"
if [ "$TARGET_PAL" = "posix" ]; then
    PAL_LIBS="-lm -lpthread"
elif [ "$TARGET_PAL" = "win32" ]; then
    PAL_LIBS="-lm"
else
    PAL_LIBS=""
fi

PASS=0
FAIL=0

run_single_test() {
    local name="$1"
    local src="$2"
    local expected="$3"
    local extra_flags="${4:-}"

    local pir="$TMP_DIR/${name}.pir"
    local obj0="$TMP_DIR/${name}_o0.o"
    local obj2="$TMP_DIR/${name}_o2.o"
    local obj3="$TMP_DIR/${name}_o3.o"
    local bin0="$TMP_DIR/${name}_o0"
    local bin2="$TMP_DIR/${name}_o2"
    local bin3="$TMP_DIR/${name}_o3"
    local out0="$TMP_DIR/${name}_o0.out"
    local out2="$TMP_DIR/${name}_o2.out"
    local out3="$TMP_DIR/${name}_o3.out"
    local expf="$TMP_DIR/${name}.exp"

    printf '%s\n' "$expected" > "$expf"

    if ! "$F77_PIR" --target="$TARGET" $extra_flags -o "$pir" "$src" 2>"$TMP_DIR/${name}.err"; then
        echo "  FAIL [$name]: f77-pir failed:"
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
    ${CC:-cc} "$obj0" "$RT_LIB" $PAL_LIBS -o "$bin0"
    (cd "$TMP_DIR" && "$bin0") > "$out0"

    "$PIRC" --target="$TARGET" -O2 -c "$pir" -o "$obj2"
    ${CC:-cc} "$obj2" "$RT_LIB" $PAL_LIBS -o "$bin2"
    (cd "$TMP_DIR" && "$bin2") > "$out2"

    "$PIRC" --target="$TARGET" -O3 -c "$pir" -o "$obj3"
    ${CC:-cc} "$obj3" "$RT_LIB" $PAL_LIBS -o "$bin3"
    (cd "$TMP_DIR" && "$bin3") > "$out3"

    if ! diff -u "$out0" "$out2"; then
        echo "  FAIL [$name]: -O0 vs -O2 output mismatch"
        FAIL=$((FAIL + 1))
        return
    fi

    if ! diff -u "$out0" "$out3"; then
        echo "  FAIL [$name]: -O0 vs -O3 output mismatch"
        FAIL=$((FAIL + 1))
        return
    fi

    if ! diff -u "$expf" "$out2"; then
        echo "  FAIL [$name]: output mismatch vs expected"
        FAIL=$((FAIL + 1))
        return
    fi

    echo "  PASS [$name] (-O0 == -O2 == -O3 == expected)"
    PASS=$((PASS + 1))
}

echo "[f77-pir] Running Fortran 77 -> PIR end-to-end tests ($TARGET)..."

run_single_test "01_arith_types" "$ROOT/tests/f77/01_arith_types.f" \
"ints: 100 30000  -3  -2  17
pow_sign_dim: 1024 -27 -7  6  0
minmax:  1  9
fp:  3.75 0.125  3.00  45.0
round:  3  -3  3 -3.0
dintr:  4.0  7.25  1.5 -5.0  5.5
log: T T F
i8: 1000000000000"

run_single_test "02_control_flow" "$ROOT/tests/f77/02_control_flow.f" \
"do_sum:  85
nested:  324
while: 128  7
ifchain: 11111
arif: 111
cgoto: 1321
agoto: 12.0"

run_single_test "03_arrays_nd" "$ROOT/tests/f77/03_arrays_nd.f" \
"neg1d:  5  2  1  2  5
matmul:  40  80  50 100  60 120
cube: 232  2058
asum: 22.50"

run_single_test "04_subprograms_entry" "$ROOT/tests/f77/04_subprograms_entry.f" \
"swap: 22 11
save:  5  8 10
hof:  36.0  1.0
altret: 321
entry:   7  12  55"

run_single_test "05_common_equiv_data" "$ROOT/tests/f77/05_common_equiv_data.f" \
"common:  15  20  10  20  30  40
blank:  42 100
data:  7  7  9  9  9 [FORTRAN ]
equiv: 11 22 77 44
eqvdata: 100 200 300"

run_single_test "06_complex_math" "$ROOT/tests/f77/06_complex_math.f" \
"cmul:  11.0  -2.0  5.0
cadd:  4.0  6.0
zdiv:  0.20  0.60
zpow:  -4.0   0.0
zeuler: -1.00  0.00
zsqrt:  2.0  1.0  2.0 -1.0"

run_single_test "07_characters" "$ROOT/tests/f77/07_characters.f" \
"cat:[HELLO WORL] len=10 idx= 7
ovlp:[DEFABC    ]
chr: 65 B
cmp: T T T T
arr1:6[ONE   ]
arr2:6[TWO   ]
arr3:6[THREE ]
fn:[HI PIR!     ]"

run_single_test "08_io_format" "$ROOT/tests/f77/08_io_format.f" \
"intw:[   42   3.25 OK]
intr: 42  3.25
intld: 60
asgfmt:  7 /   8
hr:  1  2
hr:  3  4
inq: T T
seq: 300  7.0
unf: 111 222 333 444"

run_single_test "09_noalias_blas" "$ROOT/tests/f77/09_noalias_blas.f" \
"daxpy:   2584.00    50180.00
dgemm:   600.0   160.0    70.0"

run_single_test "10_linpack_solve" "$ROOT/tests/f77/10_linpack_solve.f" \
"gauss:  2.00  3.00 -1.00
simp: 2.00000
bits:  40  40  32  20  15 T F"

run_single_test "13_real_flags_R" "$ROOT/tests/f77/13_real_flags.f" "realfn: 3.75" "-R"
run_single_test "13_real_flags_r8" "$ROOT/tests/f77/13_real_flags.f" "realfn: 3.75" "-r8"

run_single_test "14_edge_cases" "$ROOT/tests/f77/14_edge_cases.f" \
"eqc: 10 99 30 40
rdata: 1.50 0.00 4.50 2.50
cdata:  1.0 -4.0  5.0  8.0 T F
c2d: AA CC BB DD
fpdo: 5 2.50
mentry: 21  7.0  3.0  2.0
bsave: 10 35
litref: 12  3.5 3 [XYZ]
 ld: 123 T F"

run_single_test "16_audit_codegen" "$ROOT/tests/f77/16_audit_codegen.f" \
"fcast: 1.50 0.84147
char: T T T
elif: 2 0 1
bits: 16 -2147483648 0 0 F 2147483647 T
i8: 5000000000 1 1 1 5000000000 9 2
dowrap: 2 2 2 11
adjbnd: 42.0
fwdcall: T
cmath: T T T T T T T T
edge: -2147483648 0 -1.0 -2.0 [ABCDEF]"

run_single_test "17_audit_data_entry" "$ROOT/tests/f77/17_audit_data_entry.f" \
"entry:  3.0  4.0  3.75
cdata:  1.0  2.0 -1.5 -2.5  3.0  4.0 -2.5  1.5
trunc:  44  4464  -123456
eqvdo: 7 42
ualn: 7  3.25
asg: 1
asg: 2
asg: 3
lfmt: 999
manych:A1M3Z9
flit: T T T"

run_single_test "18_audit_io_format" "$ROOT/tests/f77/18_audit_io_format.f" \
"INLINE_OK
W=  42
   77
ld_cmplx:  1.5  2.5  10.0  -2.0
ld_rep:  7  7  7 /  1 20 30  9
ld_null:  1 20  3
ld_slash:  5 20 30
ld_log: T F F T
ld_longc: T
fr_dec: 123.45  0.0015
fr_bnbz:  12 12000
fr_aw:[DEF]
fr_eof:   1  10  99
HDR:   1   2
   3   4
HI       OK
123XY
e12:[  0.1235E+03]
1pe:[  1.2345E+02]
2pf:[  123.45]
e3:[   0.1235E+003]
sp:[  +42]
si5:[   42]
ovfi:[***]
ovff:[**********]
w300: T
  7 DONE
HIHI
intovf: T"

run_single_test "19_audit_files_direct" "$ROOT/tests/f77/19_audit_files_direct.f" \
"unk_new: 42 T 42
nonnul: 0 777
dir_unf: 100 200 300
dir_fmt:[REC_TWO ][REC_ONE ]
upd_fmt: 111 111 111 999   1
upd_unf: 10 10 T
inq1: T T 150
inq2:[FORMATTED][SEQUENTIAL][YES] T
inq3: F F F F F"

run_single_test "25_audit_nist_io" "$ROOT/tests/f77/25_audit_nist_io.f" \
"freal0:  0  9
freal_err: T T T T T
negz:[ 0.0][+0.0][.0][ 0.][ 0.000E+00][  0.E+00]
unf_ef:    0   12   10   12  670
fmt_pos:    4  100  150    2  109
form_err: T T
ld1:[ ABCD ]
ld2:[ -3 15.25 HELLO T]
ld3:[ 2.5E-11 0 ]
ldq:[ABCDEF UVWXYZ]
ldc:  10  20  10  77  30"

# Check pure computational Fortran inside pirc --interp (provenance & alignment UB oracle!)
echo "  CHECK [15_interp_pure]: pirc --interp (-O0 vs -O2) provenance/alignment check..."
"$F77_PIR" --target="$TARGET" -o "$TMP_DIR/15_interp_pure.pir" "$ROOT/tests/f77/15_interp_pure.f"
cat >> "$TMP_DIR/15_interp_pure.pir" <<'PIREOF'

.proc export @main () : i32, cc "c", nounwind
entry:
    %r = call @pure_check__ () [nounwind]
    %ok = cmp_eq.i32 %r, 3908
    %rc = select.i32 %ok, 0, 1
    ret %rc
.endproc
PIREOF
"$PIRC" --verify-hir "$TMP_DIR/15_interp_pure.pir"
if "$PIRC" --target="$TARGET" -O0 --interp "$TMP_DIR/15_interp_pure.pir" && \
   "$PIRC" --target="$TARGET" -O2 --interp "$TMP_DIR/15_interp_pure.pir"; then
    echo "  PASS [15_interp_pure] (--interp -O0 == -O2 == 3908, zero provenance/alignment UB)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [15_interp_pure]: --interp failed!"
    FAIL=$((FAIL + 1))
fi

# Check aggressive noalias emission & SIMD auto-vectorization on 09_noalias_blas
echo "  CHECK [noalias_and_vec]: verifying ptr noalias + SIMD vectorization of DAXPY..."
if ! grep -q "daxpy_ (%a_n: ptr noalias, %a_da: ptr noalias, %a_dx: ptr noalias, %a_dy: ptr noalias)" "$TMP_DIR/09_noalias_blas.pir"; then
    echo "  FAIL [noalias_and_vec]: expected ptr noalias on all DAXPY parameters!"
    FAIL=$((FAIL + 1))
else
    "$PIRC" --target="$TARGET" -O2 --emit-lir "$TMP_DIR/09_noalias_blas.pir" > "$TMP_DIR/09_noalias_blas.lir"
    if grep -q "fmul\.v2f64\|fmul\.v4f64\|fma\.v2f64\|fma\.v4f64" "$TMP_DIR/09_noalias_blas.lir"; then
        echo "  PASS [noalias_and_vec] (all params noalias + DAXPY auto-vectorized!)"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [noalias_and_vec]: expected DAXPY to auto-vectorize under -O2!"
        FAIL=$((FAIL + 1))
    fi
fi

# Check multi-TU separate compilation with shared COMMON + BLOCK DATA
echo "  CHECK [11_multi_tu]: separate compilation with COMMON + BLOCK DATA..."
"$F77_PIR" --target="$TARGET" -o "$TMP_DIR/mtu_main.pir" "$ROOT/tests/f77/11_multi_tu/main.f"
"$F77_PIR" --target="$TARGET" -o "$TMP_DIR/mtu_lib.pir" "$ROOT/tests/f77/11_multi_tu/lib.f"
"$PIRC" --verify-hir "$TMP_DIR/mtu_main.pir"
"$PIRC" --verify-hir "$TMP_DIR/mtu_lib.pir"
"$PIRC" --target="$TARGET" -O2 -c "$TMP_DIR/mtu_main.pir" -o "$TMP_DIR/mtu_main.o"
"$PIRC" --target="$TARGET" -O2 -c "$TMP_DIR/mtu_lib.pir" -o "$TMP_DIR/mtu_lib.o"
${CC:-cc} "$TMP_DIR/mtu_main.o" "$TMP_DIR/mtu_lib.o" "$RT_LIB" $PAL_LIBS -o "$TMP_DIR/mtu_bin"
"$TMP_DIR/mtu_bin" > "$TMP_DIR/mtu.out"
printf 'multitu:  20.0  14\n' > "$TMP_DIR/mtu.exp"
if diff -u "$TMP_DIR/mtu.exp" "$TMP_DIR/mtu.out"; then
    echo "  PASS [11_multi_tu] (separate TUs + COMMON + BLOCK DATA)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [11_multi_tu]: output mismatch"
    FAIL=$((FAIL + 1))
fi

# Check -C runtime array bounds check
echo "  CHECK [12_bounds_check]: -C catches out-of-bounds subscript..."
"$F77_PIR" --target="$TARGET" -C -o "$TMP_DIR/12_oob.pir" "$ROOT/tests/f77/12_bounds_check.f"
"$PIRC" --verify-hir "$TMP_DIR/12_oob.pir"
"$PIRC" --target="$TARGET" -O2 -c "$TMP_DIR/12_oob.pir" -o "$TMP_DIR/12_oob.o"
${CC:-cc} "$TMP_DIR/12_oob.o" "$RT_LIB" $PAL_LIBS -o "$TMP_DIR/12_oob"
if "$TMP_DIR/12_oob" >/dev/null 2>"$TMP_DIR/12_oob.err"; then
    echo "  FAIL [12_bounds_check]: expected non-zero exit on OOB subscript"
    FAIL=$((FAIL + 1))
elif grep -q "Subscript out of range" "$TMP_DIR/12_oob.err"; then
    echo "  PASS [12_bounds_check] (-C bounds check caught OOB subscript)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [12_bounds_check]: unexpected error message:"
    cat "$TMP_DIR/12_oob.err"
    FAIL=$((FAIL + 1))
fi

# Check -R intrinsic procedure arg thunk, -h char literal, and -I2 forward subr
cat > "$TMP_DIR/20_flag_R.f" <<'FEOF'
      PROGRAM P
      INTRINSIC SIN
      REAL APPLY, R
      EXTERNAL APPLY
      R = APPLY(SIN, 1.0)
      WRITE(*,'(F8.5)') R
      END
      REAL FUNCTION APPLY(F, X)
      REAL F, X
      EXTERNAL F
      APPLY = F(X)
      END
FEOF
run_single_test "20_flag_R_intrinsic" "$TMP_DIR/20_flag_R.f" " 0.84147" "-R"

cat > "$TMP_DIR/21_flag_h.f" <<'FEOF'
      PROGRAM P
      CHARACTER*4 S
      S = 'A   '
      IF (S .EQ. 'A   ') WRITE(*,'(A)') 'OK'
      END
FEOF
run_single_test "21_flag_h_charlit" "$TMP_DIR/21_flag_h.f" "OK" "-h"

cat > "$TMP_DIR/22_flag_I2.f" <<'FEOF'
      PROGRAM P
      CALL SUB()
      END
      SUBROUTINE SUB()
      WRITE(*,'(I2)') 1
      END
FEOF
run_single_test "22_flag_I2_fwdsub" "$TMP_DIR/22_flag_I2.f" " 1" "-I2"

# Check CLI, negative diagnostics, file-preservation, and long-line/path hardening
echo "  CHECK [23_cli_and_neg]: CLI validation, error handling, and hardening..."
CLI_DIR="$TMP_DIR/cli_neg"
rm -rf "$CLI_DIR"
mkdir -p "$CLI_DIR/d1dir" "$CLI_DIR/cwd_t"
cat > "$CLI_DIR/valid.f" <<'FEOF'
      PROGRAM P
      WRITE(*,'(I1)') 1
      END
FEOF
cp "$CLI_DIR/valid.f" "$CLI_DIR/a.f"
cp "$CLI_DIR/valid.f" "$CLI_DIR/b.f"
cat > "$CLI_DIR/no_end.f" <<'FEOF'
      PROGRAM P
      PRINT *, 1
FEOF
cat > "$CLI_DIR/bad_endif.f" <<'FEOF'
      PROGRAM P
      ENDIF
      END
FEOF
cat > "$CLI_DIR/ovlp_data.f" <<'FEOF'
      PROGRAM P
      INTEGER I
      CHARACTER*4 C
      EQUIVALENCE (I, C)
      DATA I /1/, C /'ABCD'/
      PRINT *, I
      END
FEOF
cat > "$CLI_DIR/long_syms.f" <<'FEOF'
      PROGRAM P_1234567890_1234567890_1234567890_1234567890_AB
      INTEGER*8 H
      DATA H /Z'000000000000000000000000000000000000000000000000000000000
     &000000000000000000000000000000001'/
      CALL SUB_123456789012345678901(H)
      END
      SUBROUTINE SUB_123456789012345678901(X)
      INTEGER*8 X
      PRINT *, X
      END
      CHARACTER*4 FUNCTION CFN_12345678901234567890123456(F)
      CHARACTER*4 F
      EXTERNAL F
      CFN_12345678901234567890123456 = F()
      END
FEOF
cat > "$CLI_DIR/dup_sub.f" <<'FEOF'
      SUBROUTINE DUP_123456789012345678901()
      END
      SUBROUTINE DUP_123456789012345678901()
      END
FEOF

CLI_OK=1
cli_expect_fail() {
    local desc="$1"; shift
    if (cd "$CLI_DIR" && "$F77_PIR" "$@" </dev/null >/dev/null 2>"$CLI_DIR/err.log"); then
        echo "  FAIL [23_cli_and_neg]: expected failure for $desc"
        CLI_OK=0
    fi
}

# Missing final END must fail and preserve pre-existing -o file
printf 'KEEP_ME\n' > "$CLI_DIR/existing.pir"
cli_expect_fail "missing final END" -o "$CLI_DIR/existing.pir" "$CLI_DIR/no_end.f"
if [ "$(cat "$CLI_DIR/existing.pir")" != "KEEP_ME" ]; then
    echo "  FAIL [23_cli_and_neg]: missing-END deleted/clobbered existing -o file"
    CLI_OK=0
fi

# -D1 debug flag must succeed cleanly
if ! (cd "$CLI_DIR/d1dir" && "$F77_PIR" -D1 -o "$CLI_DIR/d1dir/v.pir" "$CLI_DIR/valid.f" </dev/null >/dev/null 2>&1); then
    echo "  FAIL [23_cli_and_neg]: -D1 debug mode failed"
    CLI_OK=0
fi

# Rejected CLI flags & arguments
LONG_BAD_OPT="-$(printf 'Z%.0s' $(seq 1 1100))"
cli_expect_fail "-O missing arg" -O
cli_expect_fail "-Nn 0" -Nn 0 "$CLI_DIR/valid.f"
cli_expect_fail "1100-byte invalid flag" "$LONG_BAD_OPT"
cli_expect_fail "-o with multiple inputs" -o "$CLI_DIR/out.pir" "$CLI_DIR/a.f" "$CLI_DIR/b.f"
cli_expect_fail "--target=" --target= "$CLI_DIR/valid.f"
cli_expect_fail "-target=..." -target=x86_64-linux-gnu "$CLI_DIR/valid.f"
cli_expect_fail "--target with quote" --target='x"y' "$CLI_DIR/valid.f"
cli_expect_fail "mixed good.f bad.txt" "$CLI_DIR/valid.f" "$CLI_DIR/bad.txt"
cli_expect_fail "legacy -s" -s "$CLI_DIR/valid.f"
cli_expect_fail "legacy -I8" -I8 "$CLI_DIR/valid.f"
cli_expect_fail "legacy -i2" -i2 "$CLI_DIR/valid.f"
cli_expect_fail "legacy -W 1" -W 1 "$CLI_DIR/valid.f"

# -T /nonexistent must fail and preserve ./c_output in CWD
printf 'KEEP_COUT\n' > "$CLI_DIR/cwd_t/c_output"
if (cd "$CLI_DIR/cwd_t" && "$F77_PIR" -T /nonexistent_f77_dir_99999 "$CLI_DIR/valid.f" </dev/null >/dev/null 2>&1); then
    echo "  FAIL [23_cli_and_neg]: -T /nonexistent succeeded"
    CLI_OK=0
elif [ ! -f "$CLI_DIR/cwd_t/c_output" ] || [ "$(cat "$CLI_DIR/cwd_t/c_output")" != "KEEP_COUT" ]; then
    echo "  FAIL [23_cli_and_neg]: -T /nonexistent deleted ./c_output"
    CLI_OK=0
fi

# -o keep.pir nonexistent.f must fail and preserve keep.pir
printf 'KEEP_PIR\n' > "$CLI_DIR/keep.pir"
cli_expect_fail "-o keep.pir nonexistent.f" -o "$CLI_DIR/keep.pir" "$CLI_DIR/nonexistent_99999.f"
if [ ! -f "$CLI_DIR/keep.pir" ] || [ "$(cat "$CLI_DIR/keep.pir")" != "KEEP_PIR" ]; then
    echo "  FAIL [23_cli_and_neg]: nonexistent input deleted -o keep.pir"
    CLI_OK=0
fi

# Syntax / semantic negative cases & long-name/path stress cases
cli_expect_fail "unbalanced ENDIF" -o "$CLI_DIR/bad_endif.pir" "$CLI_DIR/bad_endif.f"
cli_expect_fail "overlapping EQUIVALENCE DATA" -o "$CLI_DIR/ovlp.pir" "$CLI_DIR/ovlp_data.f"
cli_expect_fail "duplicate 25-char subr" -o "$CLI_DIR/dup.pir" "$CLI_DIR/dup_sub.f"
if ! "$F77_PIR" --target="$TARGET" -o "$CLI_DIR/long_syms.pir" "$CLI_DIR/long_syms.f" </dev/null >/dev/null 2>"$CLI_DIR/long_syms.err" \
   || ! "$PIRC" --verify-hir "$CLI_DIR/long_syms.pir" >/dev/null 2>>"$CLI_DIR/long_syms.err"; then
    echo "  FAIL [23_cli_and_neg]: long_syms.f failed:"
    cat "$CLI_DIR/long_syms.err"
    CLI_OK=0
fi

LONG_SUB="$CLI_DIR/d123456789012345678901234567890/d123456789012345678901234567890/d123456789012345678901234567890/d123456789012345678901234567890/d123456789012345678901234567890/d123456789012345678901234567890"
mkdir -p "$LONG_SUB"
cp "$CLI_DIR/valid.f" "$LONG_SUB/long_path_source_file.f"
if ! "$F77_PIR" --target="$TARGET" -o "$CLI_DIR/long_path.pir" "$LONG_SUB/long_path_source_file.f" </dev/null >/dev/null 2>"$CLI_DIR/long_path.err" \
   || ! "$PIRC" --verify-hir "$CLI_DIR/long_path.pir" >/dev/null 2>>"$CLI_DIR/long_path.err"; then
    echo "  FAIL [23_cli_and_neg]: >270-char source path failed:"
    cat "$CLI_DIR/long_path.err"
    CLI_OK=0
fi

if [ "$CLI_OK" -eq 1 ]; then
    echo "  PASS [23_cli_and_neg] (all CLI, error, long-symbol, and >270-char path checks)"
    PASS=$((PASS + 1))
else
    FAIL=$((FAIL + 1))
fi

# Cross-target 32-bit pointer alignment, 64-bit signext ABI, and unaligned COMMON --interp
echo "  CHECK [24_cross_target_abi]: 32-bit align, s390x/rv64 signext, unaligned COMMON..."
XT_DIR="$TMP_DIR/xtarget"
rm -rf "$XT_DIR"
mkdir -p "$XT_DIR"
cat > "$XT_DIR/cat_io.f" <<'FEOF'
      SUBROUTINE CATIO(U, A, B)
      INTEGER U
      CHARACTER*4 A, B
      CHARACTER*8 C
      C = A // B
      WRITE(U, '(A)') C
      END
FEOF
cat > "$XT_DIR/signext_abi.f" <<'FEOF'
      INTEGER*2 FUNCTION F16(A, B, C)
      INTEGER*2 A, B
      CHARACTER*(*) C
      INTEGER X
      X = ISHFT(LEN(C), -1)
      F16 = A + B + X
      END
FEOF
cat > "$XT_DIR/unaligned_common.f" <<'FEOF'
      INTEGER FUNCTION CHKBLK()
      COMMON /BLK/ I, D
      INTEGER I
      DOUBLE PRECISION D
      I = 7
      D = 3.25D0
      IF (I .EQ. 7 .AND. D .EQ. 3.25D0) THEN
          CHKBLK = 42
      ELSE
          CHKBLK = 0
      ENDIF
      END
FEOF

XT_OK=1
for t32 in riscv32-unknown-linux-gnu i386-unknown-linux-gnu; do
    p32="$XT_DIR/cat_${t32}.pir"
    if ! "$F77_PIR" --target="$t32" -o "$p32" "$XT_DIR/cat_io.f" </dev/null >/dev/null 2>"$XT_DIR/xt.err" \
       || grep -qE '(store|load)\.ptr.*align 8' "$p32" \
       || ! grep -qE '(store|load)\.ptr.*align 4' "$p32" \
       || ! "$PIRC" --verify-hir "$p32" >/dev/null 2>>"$XT_DIR/xt.err" \
       || ! "$PIRC" --target="$t32" -O2 -S "$p32" -o "$XT_DIR/cat_${t32}.s" >/dev/null 2>>"$XT_DIR/xt.err"; then
        echo "  FAIL [24_cross_target_abi]: 32-bit check failed for $t32"
        cat "$XT_DIR/xt.err"
        XT_OK=0
    fi
done

for t64 in s390x-unknown-linux-gnu riscv64-unknown-linux-gnu; do
    p64="$XT_DIR/sext_${t64}.pir"
    if ! "$F77_PIR" --target="$t64" -o "$p64" "$XT_DIR/signext_abi.f" </dev/null >/dev/null 2>"$XT_DIR/xt.err" \
       || ! grep -q ': i16, cc "c", signext' "$p64" \
       || ! grep -q 'i32 signext' "$p64" \
       || ! "$PIRC" --verify-hir "$p64" >/dev/null 2>>"$XT_DIR/xt.err" \
       || ! "$PIRC" --target="$t64" -O2 -S "$p64" -o "$XT_DIR/sext_${t64}.s" >/dev/null 2>>"$XT_DIR/xt.err"; then
        echo "  FAIL [24_cross_target_abi]: signext check failed for $t64"
        cat "$XT_DIR/xt.err"
        XT_OK=0
    fi
done

pcom="$XT_DIR/unaligned_common.pir"
"$F77_PIR" --target="$TARGET" -o "$pcom" "$XT_DIR/unaligned_common.f" </dev/null 2>"$XT_DIR/xt.err"
if grep -qE '(store|load)\.f64.*align 8' "$pcom" || ! grep -qE '(store|load)\.f64.*align 4' "$pcom"; then
    echo "  FAIL [24_cross_target_abi]: expected align 4 (no align 8) on unaligned COMMON f64"
    XT_OK=0
else
    cat >> "$pcom" <<'PIREOF'

.proc export @main () : i32, cc "c", nounwind
entry:
    %r = call @chkblk_ () [nounwind]
    %ok = cmp_eq.i32 %r, 42
    %rc = select.i32 %ok, 0, 1
    ret %rc
.endproc
PIREOF
    if ! "$PIRC" --verify-hir "$pcom" >/dev/null 2>>"$XT_DIR/xt.err" \
       || ! "$PIRC" --target="$TARGET" -O0 --interp "$pcom" >/dev/null 2>>"$XT_DIR/xt.err" \
       || ! "$PIRC" --target="$TARGET" -O2 --interp "$pcom" >/dev/null 2>>"$XT_DIR/xt.err"; then
        echo "  FAIL [24_cross_target_abi]: unaligned COMMON --interp failed"
        cat "$XT_DIR/xt.err"
        XT_OK=0
    fi
fi

if [ "$XT_OK" -eq 1 ]; then
    echo "  PASS [24_cross_target_abi] (rv32/i386 align 4, s390x/rv64 signext, unaligned COMMON --interp)"
    PASS=$((PASS + 1))
else
    FAIL=$((FAIL + 1))
fi

# PAL temp-file / TMPDIR-TEMP / 8-bit, 16-bit, 32-bit, 64-bit target-agnostic alignment checks
echo "  CHECK [26_pal_and_target_agnostic]: PAL scratch/TMPDIR/TEMP + 8/16/32/64-bit target alignments..."
PAL_DIR="$TMP_DIR/pal_check"
rm -rf "$PAL_DIR"
mkdir -p "$PAL_DIR/custom_tmpdir" "$PAL_DIR/custom_temp" "$PAL_DIR/rt_tmp"

cat > "$PAL_DIR/blocks.f" <<'FEOF'
      SUBROUTINE BLKS(U)
      INTEGER U
      COMMON /CBLK/ A, B
      DOUBLE PRECISION A, B
      INTEGER E1(2), E2
      EQUIVALENCE (E1(1), E2)
      DATA E1 /11, 22/
      A = 1.5D0
      B = 2.5D0
      WRITE(U, '(2I4)') E2, E1(2)
      END
FEOF

cat > "$PAL_DIR/pal_scratch.f" <<'FEOF'
      PROGRAM PALSCR
      INTEGER I, IOS
      LOGICAL EX
      OPEN(UNIT=41, STATUS='SCRATCH', FORM='FORMATTED')
      WRITE(41, '(I4)') 123
      WRITE(41, '(I4)') 456
      BACKSPACE 41
      READ(41, '(I4)') I
      WRITE(*, '(A,I4)') 'SCR:', I
      CLOSE(41)
      OPEN(UNIT=42, FILE='pal_new_test.dat', STATUS='NEW')
      WRITE(42, '(I4)') 789
      ENDFILE 42
      CLOSE(42)
      OPEN(UNIT=43, FILE='pal_new_test.dat', STATUS='NEW', IOSTAT=IOS)
      INQUIRE(FILE='pal_new_test.dat', EXIST=EX)
      WRITE(*, '(A,L2,L2)') 'NEW:', (IOS .NE. 0), EX
      OPEN(UNIT=44, FILE='pal_new_test.dat', STATUS='OLD')
      CLOSE(44, STATUS='DELETE')
      INQUIRE(FILE='pal_new_test.dat', EXIST=EX)
      WRITE(*, '(A,L2)') 'DEL:', EX
      END
FEOF

PAL_OK=1
# 1. Verify TMPDIR and TEMP env handling (and clean temp dir removal)
if ! env TMPDIR="$PAL_DIR/custom_tmpdir" "$F77_PIR" --target="$TARGET" -o "$PAL_DIR/t1.pir" "$PAL_DIR/blocks.f" </dev/null >/dev/null 2>"$PAL_DIR/pal.err" \
   || ! "$PIRC" --verify-hir "$PAL_DIR/t1.pir" >/dev/null 2>>"$PAL_DIR/pal.err" \
   || [ -n "$(ls -A "$PAL_DIR/custom_tmpdir")" ]; then
    echo "  FAIL [26_pal_and_target_agnostic]: TMPDIR handling or temp cleanup failed"
    cat "$PAL_DIR/pal.err"
    PAL_OK=0
fi

if ! env -u TMPDIR TEMP="$PAL_DIR/custom_temp" "$F77_PIR" -o "$PAL_DIR/t2.pir" "$PAL_DIR/blocks.f" </dev/null >/dev/null 2>"$PAL_DIR/pal.err" \
   || ! "$PIRC" --verify-hir "$PAL_DIR/t2.pir" >/dev/null 2>>"$PAL_DIR/pal.err" \
   || [ -n "$(ls -A "$PAL_DIR/custom_temp")" ]; then
    echo "  FAIL [26_pal_and_target_agnostic]: TEMP fallback or no---target probing failed"
    cat "$PAL_DIR/pal.err"
    PAL_OK=0
fi

# 2. Verify target-agnostic alignment clamping across 8-bit, 16-bit, 32-bit, and 64-bit targets
for spec in "avr-unknown-none:1:align (2|4|8)" "msp430-unknown-none:2:align (4|8)" "i386-unknown-linux-gnu:4:align 8" "x86_64-pc-windows-msvc:8:NOMATCH_SENTINEL"; do
    tgt="${spec%%:*}"
    rest="${spec#*:}"
    want_al="${rest%%:*}"
    forbid_re="${rest#*:}"
    out_pir="$PAL_DIR/blk_${tgt}.pir"
    if ! "$F77_PIR" --target="$tgt" -o "$out_pir" "$PAL_DIR/blocks.f" </dev/null >/dev/null 2>"$PAL_DIR/pal.err" \
       || ! grep -q "cblk_, align ${want_al}" "$out_pir" \
       || grep -qE "$forbid_re" "$out_pir" \
       || ! "$PIRC" --verify-hir "$out_pir" >/dev/null 2>>"$PAL_DIR/pal.err"; then
        echo "  FAIL [26_pal_and_target_agnostic]: alignment check failed for $tgt (expected align $want_al)"
        cat "$PAL_DIR/pal.err"
        PAL_OK=0
    fi
done

# 3. Verify PAL-backed SCRATCH auto-unlink + NEW O_EXCL + ENDFILE + CLOSE(DELETE) + INQUIRE
"$F77_PIR" --target="$TARGET" -o "$PAL_DIR/pal_scratch.pir" "$PAL_DIR/pal_scratch.f"
"$PIRC" --verify-hir "$PAL_DIR/pal_scratch.pir"
"$PIRC" --target="$TARGET" -O2 -c "$PAL_DIR/pal_scratch.pir" -o "$PAL_DIR/pal_scratch.o"
${CC:-cc} "$PAL_DIR/pal_scratch.o" "$RT_LIB" $PAL_LIBS -o "$PAL_DIR/pal_scratch"
(cd "$PAL_DIR" && env TMPDIR="$PAL_DIR/rt_tmp" "$PAL_DIR/pal_scratch") > "$PAL_DIR/pal_scratch.out"
printf 'SCR: 456\nNEW: T T\nDEL: F\n' > "$PAL_DIR/pal_scratch.exp"
if ! diff -u "$PAL_DIR/pal_scratch.exp" "$PAL_DIR/pal_scratch.out" \
   || [ -n "$(ls -A "$PAL_DIR/rt_tmp")" ]; then
    echo "  FAIL [26_pal_and_target_agnostic]: PAL scratch/NEW/DELETE runtime check failed or leaked temp file"
    ls -la "$PAL_DIR/rt_tmp"
    PAL_OK=0
fi

if [ "$PAL_OK" -eq 1 ]; then
    echo "  PASS [26_pal_and_target_agnostic] (PAL scratch auto-unlink, TMPDIR/TEMP, avr/msp430/i386/win64 aligns)"
    PASS=$((PASS + 1))
else
    FAIL=$((FAIL + 1))
fi

# Check single-precision REAL stays f32 on f32-only/embedded targets (e.g. riscv32imafc, thumbv7em)
echo "  CHECK [27_embedded_f32_no_f64_promo]: verifying f32-only targets avoid K&R f64 promotion..."
cat > "$TMP_DIR/27_real_sp.f" <<'FEOF'
      REAL FUNCTION SADDSQ(X, Y)
      REAL X, Y
      SADDSQ = ABS(X) + AMIN1(X, Y) * 2.0
      END
FEOF
F32_OK=1
for etgt in "riscv32imafc-unknown-elf" "thumbv7em-none-eabihf"; do
    epir="$TMP_DIR/27_${etgt}.pir"
    if ! "$F77_PIR" --target="$etgt" -o "$epir" "$TMP_DIR/27_real_sp.f" >/dev/null 2>"$TMP_DIR/27.err" \
       || ! "$PIRC" --verify-hir "$epir" >/dev/null 2>>"$TMP_DIR/27.err" \
       || ! grep -q "saddsq_.*: f32," "$epir" \
       || ! grep -q "fabs\.f32 " "$epir" \
       || grep -qE "fpext\.f64|fabs\.f64|fadd\.f64|fmin\.f64" "$epir"; then
        echo "  FAIL [27_embedded_f32_no_f64_promo]: unexpected f64 promotion on $etgt"
        cat "$TMP_DIR/27.err"
        F32_OK=0
    fi
done
# Verify explicit -!R still forces f64 when requested
epir_fr="$TMP_DIR/27_rv32_forceR.pir"
if ! "$F77_PIR" -!R --target="riscv32imafc-unknown-elf" -o "$epir_fr" "$TMP_DIR/27_real_sp.f" >/dev/null 2>"$TMP_DIR/27.err" \
   || ! grep -q "saddsq_.*: f64," "$epir_fr"; then
    echo "  FAIL [27_embedded_f32_no_f64_promo]: explicit -!R override failed"
    F32_OK=0
fi
if [ "$F32_OK" -eq 1 ]; then
    echo "  PASS [27_embedded_f32_no_f64_promo] (riscv32imafc/thumbv7em stay f32; -!R override works)"
    PASS=$((PASS + 1))
else
    FAIL=$((FAIL + 1))
fi

echo ""
echo "[f77-pir] Summary: $PASS passed, $FAIL failed."
[ "$FAIL" -eq 0 ]
