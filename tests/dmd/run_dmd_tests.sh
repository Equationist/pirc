#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# End-to-end test suite for frontends/dmd-pir (DMD v2.114.0 -> PIR v1.0.0 HIR).
# Verifies every positive test via:
#   1. HIR verification (`pirc-san --verify-hir` if built, else `pirc --verify-hir`)
#   2. Native execution at `-O0` and `-O2` against exact expected stdout
#   3. Additional `-O1` equivalence on `16_opt_levels.d`
#   4. Pure-PIR LIR interpreter (`dmd-pir --interp`) on interp-compatible tests
#   5. Cross-target assembly lowering (`x86_64-apple-darwin` and `riscv64-unknown-linux-gnu`)
#   6. Negative test verifying inline `asm` produces a clean diagnostic and non-zero exit

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
# shellcheck source=../lib/host_env.sh
. "$ROOT/tests/lib/host_env.sh"

PIRC="${PIRC:-$ROOT/build/pirc}"
PIRC_VERIFY="$PIRC"
if [ -x "$ROOT/build/pirc-san" ]; then
    PIRC_VERIFY="$ROOT/build/pirc-san"
fi
TARGET="${TARGET:-$PIR_HOST_TRIPLE}"
DMD_PIR="${DMD_PIR:-$ROOT/frontends/dmd-pir/bin/dmd-pir}"
TMP_DIR="$ROOT/frontends/dmd-pir/build/test_out"
mkdir -p "$TMP_DIR"

if [ ! -x "$PIRC" ]; then
    echo "FAIL: pirc not found at $PIRC" >&2
    exit 1
fi
if [ ! -x "$DMD_PIR" ]; then
    echo "FAIL: dmd-pir not found at $DMD_PIR" >&2
    exit 1
fi

PASS=0
FAIL=0

run_positive() {
    local name="$1"
    local expected="$2"
    shift 2
    local srcs=("$@")
    local pir="$TMP_DIR/${name}.pir"
    local exp_file="$TMP_DIR/${name}.expected"
    local bin_o0="$TMP_DIR/${name}_o0"
    local bin_o1="$TMP_DIR/${name}_o1"
    local bin_o2="$TMP_DIR/${name}_o2"

    printf '%s\n' "$expected" > "$exp_file"

    # 1. Emit PIR & verify HIR
    if ! "$DMD_PIR" --target="$TARGET" --emit-pir "${srcs[@]}" -o "$pir" 2>"$TMP_DIR/${name}_emit.err"; then
        echo "  FAIL [$name]: dmd-pir --emit-pir failed:"
        cat "$TMP_DIR/${name}_emit.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$PIRC_VERIFY" --verify-hir "$pir" 2>"$TMP_DIR/${name}_verify.err"; then
        echo "  FAIL [$name]: --verify-hir failed:"
        cat "$TMP_DIR/${name}_verify.err"
        FAIL=$((FAIL + 1))
        return
    fi

    # 2. Native -O0 build & run
    if ! "$DMD_PIR" --pirc="$PIRC" --target="$TARGET" -O0 "${srcs[@]}" -o "$bin_o0" 2>"$TMP_DIR/${name}_o0.err"; then
        echo "  FAIL [$name]: native $TARGET -O0 build failed:"
        cat "$TMP_DIR/${name}_o0.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$bin_o0" >"$TMP_DIR/${name}_o0.out"; then
        echo "  FAIL [$name]: native -O0 execution returned non-zero"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! diff -u "$exp_file" "$TMP_DIR/${name}_o0.out"; then
        echo "  FAIL [$name]: native -O0 stdout mismatch"
        FAIL=$((FAIL + 1))
        return
    fi

    # 3. Native -O2 build & run
    if ! "$DMD_PIR" --pirc="$PIRC" --target="$TARGET" -O2 "${srcs[@]}" -o "$bin_o2" 2>"$TMP_DIR/${name}_o2.err"; then
        echo "  FAIL [$name]: native $TARGET -O2 build failed:"
        cat "$TMP_DIR/${name}_o2.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$bin_o2" >"$TMP_DIR/${name}_o2.out"; then
        echo "  FAIL [$name]: native -O2 execution returned non-zero"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! diff -u "$exp_file" "$TMP_DIR/${name}_o2.out"; then
        echo "  FAIL [$name]: native -O2 stdout mismatch"
        FAIL=$((FAIL + 1))
        return
    fi

    # 4. Extra -O1 check for 16_opt_levels
    if [ "$name" = "16_opt_levels" ]; then
        if ! "$DMD_PIR" --pirc="$PIRC" --target="$TARGET" -O1 "${srcs[@]}" -o "$bin_o1" 2>"$TMP_DIR/${name}_o1.err"; then
            echo "  FAIL [$name]: native -O1 build failed:"
            cat "$TMP_DIR/${name}_o1.err"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! "$bin_o1" >"$TMP_DIR/${name}_o1.out" || ! diff -u "$exp_file" "$TMP_DIR/${name}_o1.out"; then
            echo "  FAIL [$name]: native -O1 mismatch"
            FAIL=$((FAIL + 1))
            return
        fi
    fi

    # 5. Pure-PIR LIR interpreter check (--interp)
    case "$name" in
        01_arith_bits|04_functions|15_interp|16_opt_levels)
            if ! "$DMD_PIR" --pirc="$PIRC" --interp "${srcs[@]}" >"$TMP_DIR/${name}_interp.out" 2>"$TMP_DIR/${name}_interp.err"; then
                echo "  FAIL [$name]: --interp failed:"
                cat "$TMP_DIR/${name}_interp.err"
                FAIL=$((FAIL + 1))
                return
            fi
            if ! diff -u "$exp_file" "$TMP_DIR/${name}_interp.out"; then
                echo "  FAIL [$name]: --interp stdout mismatch"
                FAIL=$((FAIL + 1))
                return
            fi
            ;;
    esac

    # 6. Cross-target assembly lowering check for 17_cross_target
    if [ "$name" = "17_cross_target" ]; then
        for xt in x86_64-apple-darwin riscv64-unknown-linux-gnu; do
            local asm_out="$TMP_DIR/${name}_${xt}.s"
            if ! "$DMD_PIR" --pirc="$PIRC" --target="$xt" -O2 -S "${srcs[@]}" -o "$asm_out" 2>"$TMP_DIR/${name}_${xt}.err"; then
                echo "  FAIL [$name]: cross-target -S ($xt) failed:"
                cat "$TMP_DIR/${name}_${xt}.err"
                FAIL=$((FAIL + 1))
                return
            fi
            if [ ! -s "$asm_out" ]; then
                echo "  FAIL [$name]: empty assembly output for $xt"
                FAIL=$((FAIL + 1))
                return
            fi
        done
    fi

    echo "  PASS [$name]"
    PASS=$((PASS + 1))
}

run_negative_asm() {
    local name="18_reject_asm"
    local src="$ROOT/tests/dmd/18_reject_asm.d"
    local err="$TMP_DIR/${name}.err"
    local pir="$TMP_DIR/${name}.pir"
    if "$DMD_PIR" --target="$TARGET" --emit-pir "$src" -o "$pir" >"$TMP_DIR/${name}.out" 2>"$err"; then
        echo "  FAIL [$name]: expected non-zero exit for inline asm"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! grep -qi "asm" "$err"; then
        echo "  FAIL [$name]: expected diagnostic mentioning asm, got:"
        cat "$err"
        FAIL=$((FAIL + 1))
        return
    fi
    echo "  PASS [$name]"
    PASS=$((PASS + 1))
}

echo "[test-dmd] Running dmd-pir end-to-end test suite (target=$TARGET, verify=$(basename "$PIRC_VERIFY"))..."

run_positive "01_arith_bits" "$(cat <<'EOF'
add=35 sub=49 mul=-294 div=-6 mod=0
uwrap=16 udiv=268435455 umod=0
bits=a5001200 a5ff1234 5a5a1234 5a5aedcb
shl=48 sar=-4 shr=1073741820
narrow=264 12
sc=0 1 1 0 side=2
tern=100
EOF
)" "$ROOT/tests/dmd/01_arith_bits.d"

run_positive "02_floats" "$(cat <<'EOF'
f64=5.50 1.50 7.00 1.75
f32=6.00 2.67
cmp=1 0 1 1
cast=-7 42 -123.0
math=3.00 3.0 4.0 5.25 2.50
EOF
)" "$ROOT/tests/dmd/02_floats.d"

run_positive "03_control_flow" "$(cat <<'EOF'
loops=10 15 25 15 4321
refarr=3 6 9 12
ctrl=6 15 7
switches=20 2 3 -1
EOF
)" "$ROOT/tests/dmd/03_control_flow.d"

run_positive "04_functions" "$(cat <<'EOF'
fib=55 swap=22,11 divmod=9,2
def=111 103 6
ovl=14 7 65
ufcs=11 fp=42
EOF
)" "$ROOT/tests/dmd/04_functions.d"

run_positive "05_structs_unions" "$(cat <<'EOF'
def=1,2 sum=4,9 diff=2,-1 prod=3,20 dot=23
cmp=1 eq=1
alias_this=42
union=1,2,3,4
dtors=30
EOF
)" "$ROOT/tests/dmd/05_structs_unions.d"

run_positive "06_arrays_slices" "$(cat <<'EOF'
slice=3:20,30,40
dyn=3:3,9 dyn2=5:3,15 copy0=99
grown=5:9,0
str=hello world len=11 eq=1 ne=1 lt=1
EOF
)" "$ROOT/tests/dmd/06_arrays_slices.d"

run_positive "07_assoc_arrays" "$(cat <<'EOF'
intAA=len:2 p20:250 p99:0 rem:1 sum:600
strAA=len:3 two:2 sum:24
structAA=len:2 found:12 miss:0
EOF
)" "$ROOT/tests/dmd/07_assoc_arrays.d"

run_positive "08_classes_virtuals" "$(cat <<'EOF'
virt=15 20 total=19 24 super=1
cast=1 1 1
typeid=1 1
EOF
)" "$ROOT/tests/dmd/08_classes_virtuals.d"

run_positive "09_interfaces" "$(cat <<'EOF'
iface=12 42
back=7 7 cross=10
EOF
)" "$ROOT/tests/dmd/09_interfaces.d"

run_positive "10_templates_ctfe" "$(cat <<'EOF'
tmpl=25 3.50 pair=7,99
ctfe=3628800 mixin=8,13 sf=35 traits=3
EOF
)" "$ROOT/tests/dmd/10_templates_ctfe.d"

run_positive "11_delegates_closures" "$(cat <<'EOF'
closure=18 33
nested=10
method_dg=15 22 22
opApply=60
EOF
)" "$ROOT/tests/dmd/11_delegates_closures.d"

run_positive "12_exceptions_scope" "$(cat <<'EOF'
ok=21 fail=31 code=42 fin=1 base=77
EOF
)" "$ROOT/tests/dmd/12_exceptions_scope.d"

run_positive "13_ffi_varargs" "$(cat <<'EOF'
fmt=10:val=123:ok
sorted=3,7,19,25,42
varargs=100
EOF
)" "$ROOT/tests/dmd/13_ffi_varargs.d"

run_positive "14_multi_module" "$(cat <<'EOF'
mod=100 acc=25
EOF
)" "$ROOT/tests/dmd/14_multi_module/main.d" "$ROOT/tests/dmd/14_multi_module/mathutil.d"

run_positive "15_interp" "$(cat <<'EOF'
interp=3:6
EOF
)" "$ROOT/tests/dmd/15_interp.d"

run_positive "16_opt_levels" "$(cat <<'EOF'
opt=111 441
EOF
)" "$ROOT/tests/dmd/16_opt_levels.d"

run_positive "17_cross_target" "$(cat <<'EOF'
cross=70
EOF
)" "$ROOT/tests/dmd/17_cross_target.d"

run_positive "19_aa_slice_float_is_vaarg" "$(cat <<'EOF'
intSliceAA=1 100 200 0 1
wideStrAA=11 22 33 44
sarrAA=56 57
floatIs=5 10 5
va2=71
EOF
)" "$ROOT/tests/dmd/19_aa_slice_float_is_vaarg.d"

run_negative_asm

echo "[test-dmd] Summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
