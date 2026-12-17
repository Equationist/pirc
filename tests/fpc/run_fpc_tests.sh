#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# End-to-end test suite for frontends/fpc-pir (FreePascal 3.2.4 -> PIR v1.0.0 HIR).
# Verifies every test via:
#   1. Upstream FPC version query (`-iV` == 3.2.4)
#   2. HIR verification (`fpc-pir --emit-pir` + `pirc --verify-hir`)
#   3. Native host execution at `-O0`, `-O2`, and `-O3` against exact expected output
#   4. LIR interpreter differential check (`fpc-pir --interp -O0` and `-O2`) on interp-compatible tests
#   5. Negative test: inline `asm ... end` cleanly rejected with non-zero exit
#   6. Cross-target PIR -> assembly lowering (`x86_64-apple-darwin`, `riscv64-unknown-linux-gnu`)

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
# shellcheck source=../lib/host_env.sh
. "$ROOT/tests/lib/host_env.sh"

PIRC="${PIRC:-$ROOT/build/pirc}"
TARGET="${TARGET:-$PIR_HOST_TRIPLE}"
FPC_PIR="${FPC_PIR:-$ROOT/frontends/fpc-pir/bin/fpc-pir}"
TMP_DIR="$ROOT/frontends/fpc-pir/build/test_out"
rm -rf "$TMP_DIR"
mkdir -p "$TMP_DIR"

if [ ! -x "$PIRC" ]; then
    echo "FAIL: pirc not found at $PIRC" >&2
    exit 1
fi
if [ ! -x "$FPC_PIR" ]; then
    echo "FAIL: fpc-pir not found at $FPC_PIR" >&2
    exit 1
fi

PASS=0
FAIL=0

# 0. Version query sanity
VER="$("$FPC_PIR" -iV 2>/dev/null | tr -d '\r\n')"
if [ "$VER" != "3.2.4" ]; then
    echo "  FAIL [version]: expected '3.2.4', got '$VER'"
    FAIL=$((FAIL + 1))
else
    echo "  PASS [version]: -iV = $VER"
    PASS=$((PASS + 1))
fi

expected_for() {
    case "$1" in
        01_arith_and_bits)
            cat <<'EOF'
107
93
700
14
2
-14
-2
-42
200
-1000
50000
1000000000000
15728640
4293984255
4278255615
1048576
128
-4
3
3221225472
20
20
16
13330
EOF
            ;;
        02_control_flow)
            cat <<'EOF'
85
140
7
120
ZAABBBX
2
42
EOF
            ;;
        03_procs_and_nested)
            cat <<'EOF'
22 11
35 15
16
13
6
14
34
55
44
EOF
            ;;
        04_floats_and_math)
            cat <<'EOF'
55
15
70
175
3
506
1275
3 -3
4 -4
1000
2000
gt
lt
eq
EOF
            ;;
        05_strings)
            cat <<'EOF'
Hello, World!
13
World
8
FreePascal->PIR
15
Pascal
Free->PIR
FreePASCAL->PIR
12345
-987 0
AZ5
hello_pir
HELLO_PIR
6
WideOK
ans=42
EOF
            ;;
        06_records_and_variants)
            cat <<'EOF'
130
10 20
15 17 25 43
4 7 513 1
1 2 3 4
EOF
            ;;
        07_arrays_and_dynarrays)
            cat <<'EOF'
9 49 135
11 23 102
5 4 150
3 20 30 40
7 280
10
EOF
            ;;
        08_enums_and_sets)
            cat <<'EOF'
1 2 0 0 3
blue_in
red_out
1 1
1 0
1 0
1 0 1
1 1
range_ok
1 0 1 1 0
1 1 0
1
EOF
            ;;
        09_classes_and_oop)
            cat <<'EOF'
Rex 4
5
Rex:sound+woof
20 10
1 1
Rex:sound+woof
destroy:Rex
EOF
            ;;
        10_objects_and_interfaces)
            cat <<'EOF'
20
27
27
115
136
EOF
            ;;
        11_procvars_and_methods)
            cat <<'EOF'
7
42
62
123
EOF
            ;;
        12_exceptions)
            cat <<'EOF'
inner_try
inner_normal
inner_finally
inner_try
inner_finally
caught_my:boom:77
recaught:boom
done
EOF
            ;;
        13_multi_unit)
            cat <<'EOF'
unit_init:100
123
168
unit_fini:168
EOF
            ;;
        14_c_extern_varargs)
            cat <<'EOF'
14
14
fpc:324:999999
EOF
            ;;
        15_dialects_and_modes)
            cat <<'EOF'
42
100
1 2 3 4
EOF
            ;;
        16_generics)
            cat <<'EOF'
42
77
88
gen_ok
42
100
EOF
            ;;
        *)
            echo "UNKNOWN TEST $1" >&2
            return 1
            ;;
    esac
}

run_one() {
    local src="$1"
    local name
    name="$(basename "$src" .pas)"
    local exp="$TMP_DIR/${name}.exp"
    local pir="$TMP_DIR/${name}.pir"
    local udir="$TMP_DIR/u_${name}"
    mkdir -p "$udir"
    expected_for "$name" >"$exp"

    local extra_args=(-Fu"$ROOT/tests/fpc" -FU"$udir")

    # 1. Emit PIR & verify HIR
    if ! "$FPC_PIR" --pirc="$PIRC" --target="$TARGET" --emit-pir "${extra_args[@]}" "$src" -o "$pir" 2>"$TMP_DIR/${name}_emit.err"; then
        echo "  FAIL [$name]: fpc-pir --emit-pir failed:"
        cat "$TMP_DIR/${name}_emit.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$PIRC" --verify-hir "$pir" 2>"$TMP_DIR/${name}_verify.err"; then
        echo "  FAIL [$name]: pirc --verify-hir failed:"
        cat "$TMP_DIR/${name}_verify.err"
        FAIL=$((FAIL + 1))
        return
    fi

    # 2. Native host build & execution at -O0, -O2, -O3
    for opt in -O0 -O2 -O3; do
        local bin="$TMP_DIR/${name}_${opt#-}"
        local out="$TMP_DIR/${name}_${opt#-}.out"
        if ! "$FPC_PIR" --pirc="$PIRC" --target="$TARGET" "$opt" "${extra_args[@]}" "$src" -o "$bin" 2>"$TMP_DIR/${name}_${opt#-}.err"; then
            echo "  FAIL [$name]: native $TARGET $opt build failed:"
            cat "$TMP_DIR/${name}_${opt#-}.err"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! "$bin" >"$out"; then
            echo "  FAIL [$name]: native $TARGET $opt exited non-zero"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! cmp -s "$exp" "$out"; then
            echo "  FAIL [$name]: native $TARGET $opt output mismatch:"
            diff -u "$exp" "$out" || true
            FAIL=$((FAIL + 1))
            return
        fi
    done

    # 3. LIR interpreter differential check (-O0 and -O2) on interp-compatible tests
    case "$name" in
        01_arith_and_bits|03_procs_and_nested|06_records_and_variants|15_dialects_and_modes)
            for opt in -O0 -O2; do
                local iout="$TMP_DIR/${name}_interp_${opt#-}.out"
                if ! "$FPC_PIR" --pirc="$PIRC" --interp "$opt" "${extra_args[@]}" "$src" >"$iout" 2>"$TMP_DIR/${name}_interp_${opt#-}.err"; then
                    echo "  FAIL [$name]: --interp $opt failed:"
                    cat "$TMP_DIR/${name}_interp_${opt#-}.err"
                    FAIL=$((FAIL + 1))
                    return
                fi
                if ! cmp -s "$exp" "$iout"; then
                    echo "  FAIL [$name]: --interp $opt output mismatch:"
                    diff -u "$exp" "$iout" || true
                    FAIL=$((FAIL + 1))
                    return
                fi
            done
            ;;
    esac

    echo "  PASS [$name]"
    PASS=$((PASS + 1))
}

for src in "$ROOT"/tests/fpc/[0-9][0-9]_*.pas; do
    run_one "$src"
done

# Negative test: inline asm must be cleanly rejected
ASM_SRC="$TMP_DIR/neg_inline_asm.pas"
cat >"$ASM_SRC" <<'EOF'
program neg_inline_asm;
{$mode objfpc}
begin
  asm
    nop
  end;
end.
EOF
if "$FPC_PIR" --pirc="$PIRC" --target="$TARGET" --emit-pir -FU"$TMP_DIR" "$ASM_SRC" -o "$TMP_DIR/neg_inline_asm.pir" >"$TMP_DIR/neg_asm.log" 2>&1; then
    echo "  FAIL [neg_inline_asm]: inline asm unexpectedly succeeded"
    FAIL=$((FAIL + 1))
else
    echo "  PASS [neg_inline_asm]: inline asm rejected as expected"
    PASS=$((PASS + 1))
fi

# Cross-target PIR -> assembly lowering sanity
for xtarget in x86_64-apple-darwin riscv64-unknown-linux-gnu; do
    if ! "$FPC_PIR" --pirc="$PIRC" --target="$xtarget" -S -O2 -FU"$TMP_DIR" "$ROOT/tests/fpc/01_arith_and_bits.pas" -o "$TMP_DIR/x_${xtarget}.s" 2>"$TMP_DIR/x_${xtarget}.err"; then
        echo "  FAIL [cross-$xtarget]: -S assembly emission failed:"
        cat "$TMP_DIR/x_${xtarget}.err"
        FAIL=$((FAIL + 1))
    else
        echo "  PASS [cross-$xtarget]"
        PASS=$((PASS + 1))
    fi
done

echo ""
echo "fpc-pir tests: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
