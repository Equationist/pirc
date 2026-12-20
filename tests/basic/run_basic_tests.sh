#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# End-to-end test suite for basic-pir (adapted Multics BASIC -> PIR v1.0.0).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PIRC="${PIRC:-$ROOT/build/pirc}"
BASIC_DIR="$ROOT/frontends/basic-pir"
BASIC_BIN="$BASIC_DIR/bin/basic-pir"

TARGET="$("$PIRC" --print-target-info | sed -n 's/^triple=//p')"
RT_LIB="$BASIC_DIR/build/runtime/$TARGET/libbasicrt.a"
PAL="$("$PIRC" --print-target-info | sed -n 's/^pal=//p')"
LINK_LIBS="-lm"
if [ "$PAL" = "posix" ]; then
    LINK_LIBS="-lpthread -lm"
fi

TMPDIR="$(mktemp -d)"
trap 'rm -rf "$TMPDIR"' EXIT

PASS=0
FAIL=0

run_basic_test() {
    local name="$1"
    local src="$ROOT/tests/basic/${name}.bas"
    local expected="$2"
    local pir="$TMPDIR/${name}.pir"

    if ! "$BASIC_BIN" --target="$TARGET" "$src" -o "$pir" 2>"$TMPDIR/${name}.err"; then
        echo "  FAIL [$name] basic-pir compile failed:"
        cat "$TMPDIR/${name}.err"
        FAIL=$((FAIL + 1))
        return
    fi

    if ! "$PIRC" --verify-hir "$pir" 2>"$TMPDIR/${name}.verr"; then
        echo "  FAIL [$name] HIR verify failed:"
        cat "$TMPDIR/${name}.verr"
        FAIL=$((FAIL + 1))
        return
    fi

    local out0="" out2=""
    for opt in O0 O2; do
        local obj="$TMPDIR/${name}_${opt}.o"
        local exe="$TMPDIR/${name}_${opt}"
        if ! "$PIRC" --target="$TARGET" "-${opt}" -c "$pir" -o "$obj" 2>"$TMPDIR/${name}_${opt}.cerr"; then
            echo "  FAIL [$name] pirc -${opt} failed:"
            cat "$TMPDIR/${name}_${opt}.cerr"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! cc "$obj" "$RT_LIB" $LINK_LIBS -o "$exe" 2>"$TMPDIR/${name}_${opt}.lerr"; then
            echo "  FAIL [$name] link -${opt} failed:"
            cat "$TMPDIR/${name}_${opt}.lerr"
            FAIL=$((FAIL + 1))
            return
        fi
        local res
        res="$("$exe")"
        if [ "$opt" = "O0" ]; then out0="$res"; else out2="$res"; fi
    done

    if [ "$out0" != "$expected" ]; then
        echo "  FAIL [$name] -O0 output mismatch:"
        diff -u <(printf '%s\n' "$expected") <(printf '%s\n' "$out0") || true
        FAIL=$((FAIL + 1))
        return
    fi
    if [ "$out2" != "$expected" ]; then
        echo "  FAIL [$name] -O2 output mismatch:"
        diff -u <(printf '%s\n' "$expected") <(printf '%s\n' "$out2") || true
        FAIL=$((FAIL + 1))
        return
    fi

    echo "  PASS [$name] (-O0 == -O2 == expected)"
    PASS=$((PASS + 1))
}

echo "[basic-pir] Running end-to-end Multics BASIC test suite (target=$TARGET)..."

run_basic_test "01_arith_ctrl" "$(cat <<'EOF'
A= 13 B= 5 C= 5 P= 21 
S1= 55 I= 11 
S2= 30 
S3= 22 
Z= 0 
ON_GOSUB= 4326 
ON_GOTO= 20 
REL= 15 
EOF
)"

run_basic_test "02_strings_data" "$(cat <<'EOF'
Hello, World!
LEN= 13 
SEG=Hello
SST=World
MID=World
LEFT=Hello RIGHT=World!
POS= 8  11 
CHR=A ASC= 97  32 
VAL= 42.5  TST= 1  0 
STR=123
CMP_OK
DATA= 10  20 -3.5 alpha beta
RESET= 10 alpha
CHG= 3  65  66  67 
CHG_S=DEF
N=  12.35 S=HI   
EOF
)"

run_basic_test "03_funcs_subs" "$(cat <<'EOF'
FNA= 35 
FNA2= 125 
FNS= 55 
FNF= 720 
FNG=[BASIC]
SUB_SCALAR= 107  20 
SUB_VEC= 150 A1= 999 
SUB_MAT= 14 
EOF
)"

run_basic_test "04_arrays_mat" "$(cat <<'EOF'
ADD= 2  2  3  5 
SMUL= 2  4  6  8 
MMUL= 7  10  15  22 
TRN= 1  3  2  4 
DET=-2 
AINV= 1  0  0  1 
DOT= 32 
CONZER= 1  1  0  0 
EOF
)"

run_basic_test "05_math_builtins" "$(cat <<'EOF'
ABS= 7.5  3 
SQR= 4  1.5 
INT= 3 -4 
CLG= 4 -3 
SGN=-1  0  1 
MAX= 9 
MIN=-2 
MOD= 2  4 
TRIG= 0  1000  1000  0 
EOF
)"

# Cross-target HIR verification across diverse architectures/pointer-widths/endianness
for ct in x86_64-unknown-linux-gnu aarch64-unknown-linux-gnu riscv64-unknown-linux-gnu i386-unknown-linux-gnu sparc64-unknown-linux-gnu avr-unknown-elf; do
    cpir="$TMPDIR/cross_${ct}.pir"
    if "$BASIC_BIN" --target="$ct" "$ROOT/tests/basic/01_arith_ctrl.bas" -o "$cpir" && \
       "$PIRC" --target="$ct" --verify-hir "$cpir"; then
        echo "  PASS [cross:$ct] (PIR HIR verified)"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [cross:$ct]"
        FAIL=$((FAIL + 1))
    fi
done

echo "[basic-pir] Results: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
