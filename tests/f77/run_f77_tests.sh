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
    ${CC:-cc} "$obj0" "$RT_LIB" -lm -o "$bin0"
    "$bin0" > "$out0"

    "$PIRC" --target="$TARGET" -O2 -c "$pir" -o "$obj2"
    ${CC:-cc} "$obj2" "$RT_LIB" -lm -o "$bin2"
    "$bin2" > "$out2"

    "$PIRC" --target="$TARGET" -O3 -c "$pir" -o "$obj3"
    ${CC:-cc} "$obj3" "$RT_LIB" -lm -o "$bin3"
    "$bin3" > "$out3"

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
    if grep -q "fmul\.v2f64\|fmul\.v4f64" "$TMP_DIR/09_noalias_blas.lir"; then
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
${CC:-cc} "$TMP_DIR/mtu_main.o" "$TMP_DIR/mtu_lib.o" "$RT_LIB" -lm -o "$TMP_DIR/mtu_bin"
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
${CC:-cc} "$TMP_DIR/12_oob.o" "$RT_LIB" -lm -o "$TMP_DIR/12_oob"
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

echo ""
echo "[f77-pir] Summary: $PASS passed, $FAIL failed."
[ "$FAIL" -eq 0 ]
