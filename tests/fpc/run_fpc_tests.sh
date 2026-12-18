#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# End-to-end test suite for frontends/fpc-pir (FreePascal 3.2.4 -> PIR v1.0.0 HIR).
# Verifies every test via:
#   1. Upstream FPC version query (`-iV` == 3.2.4)
#   2. HIR verification (`fpc-pir --emit-pir` + `pirc --verify-hir`)
#   3. Native host execution at `-O0`, `-O2`, and `-O3` against exact expected output (and exit code)
#   4. LIR interpreter differential check (`fpc-pir --interp -O0` and `-O2`) on interp-compatible tests
#   5. Negative test: inline `asm ... end` cleanly rejected with non-zero exit
#   6. Cross-target PIR -> assembly lowering (`x86_64-apple-darwin`, `riscv64-unknown-linux-gnu`)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
# shellcheck source=../lib/frontend_test_lib.sh
. "$ROOT/tests/lib/frontend_test_lib.sh"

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

expected_rc_for() {
    case "$1" in
        20_exitcode) echo 7 ;;
        *)           echo 0 ;;
    esac
}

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
        17_bugfix_codegen)
            cat <<'EOF'
bbool:1 0 0 0 1
packed:170 85 1234605616436508554 48879 204
unaligned:0 0 72623859790382856
shift:2147483647 1073741824
nestedfp:57
sret:100 101 102 103 hi!
unwind:42|e1,f_inner,f_outer,i1,fl1,cont2,fl2,brk3,fl3,g_in,g_lbl,gf_in,gf_out,g_done,te_enter,caught:after_exit,fin_caught:inner_exc,outer_caught:outer_exc
metaptr:10 20
setbounds:0 1 1 0
cabi:1 3 2 10000000 7 127.0.0.1
sar:-2 -2 -1 -2
floats:TRUE TRUE TRUE
intr:5 20 20 8 2018915346 3 3221225472
EOF
            ;;
        18_bugfix_rtl)
            cat <<'EOF'
s5_assign:5:abcde:287454020:1432778632
s5_concat:5:abcde:287454020:1432778632
s5_ansi:5:12345:287454020:1432778632
s5_ins:5:aXYZ9:287454020:1432778632
s5_str:5:12345
clsname:TDog|TRUE|FALSE|TDog
clsparent:TAnimal|TObject|TRUE
dirs:TRUE TRUE TRUE TRUE FALSE
ansi_cow:hello_world|Hello_world
ustr_cow:alpha_beta|Alpha_beta
mdim:3 4 4 23 138
daops:5:10,99,88,40,50
iores:42 0
fmt:3.142|3.142|err=42:ok|XBarX_X
val:0 TRUE TRUE TRUE FALSE TRUE TRUE
EOF
            ;;
        19_interp_regressions)
            cat <<'EOF'
interp_printf:123
sstr_clamp:255 A A B B
dynarr:5 60 4 1000
obj:77
EOF
            ;;
        20_exitcode)
            cat <<'EOF'
exitcode=7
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
    local exp_rc
    exp_rc="$(expected_rc_for "$name")"
    local pir="$TMP_DIR/${name}.pir"
    local udir="$TMP_DIR/u_${name}"
    mkdir -p "$udir"
    expected_for "$name" >"$exp"

    local extra_args=(-Fu"$ROOT/tests/fpc" -FU"$udir")

    # 1. Emit PIR & verify HIR
    if ! pir_fe_run "$TMP_DIR/${name}_emit.out" "$TMP_DIR/${name}_emit.err" \
            "$FPC_PIR" --pirc="$PIRC" --target="$TARGET" --emit-pir "${extra_args[@]}" "$src" -o "$pir"; then
        echo "  FAIL [$name]: fpc-pir --emit-pir failed (rc=$PIR_FE_RC):"
        cat "$TMP_DIR/${name}_emit.out" "$TMP_DIR/${name}_emit.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_run_quiet "$TMP_DIR/${name}_verify.err" "$PIRC" --verify-hir "$pir"; then
        echo "  FAIL [$name]: pirc --verify-hir failed (rc=$PIR_FE_RC):"
        cat "$TMP_DIR/${name}_verify.err"
        FAIL=$((FAIL + 1))
        return
    fi

    # 2. Native host build & execution at -O0, -O2, -O3
    for opt in -O0 -O2 -O3; do
        local bin="$TMP_DIR/${name}_${opt#-}"
        local out="$TMP_DIR/${name}_${opt#-}.out"
        local err="$TMP_DIR/${name}_${opt#-}.run.err"
        if ! pir_fe_run_quiet "$TMP_DIR/${name}_${opt#-}.err" \
                "$FPC_PIR" --pirc="$PIRC" --target="$TARGET" "$opt" "${extra_args[@]}" "$src" -o "$bin"; then
            echo "  FAIL [$name]: native $TARGET $opt build failed (rc=$PIR_FE_RC):"
            cat "$TMP_DIR/${name}_${opt#-}.err"
            FAIL=$((FAIL + 1))
            return
        fi
        pir_fe_run "$out" "$err" "$bin" || true
        if [ "$PIR_FE_RC" -ne "$exp_rc" ]; then
            echo "  FAIL [$name]: native $TARGET $opt exited with $PIR_FE_RC (expected $exp_rc)"
            if [ -s "$err" ]; then cat "$err"; fi
            FAIL=$((FAIL + 1))
            return
        fi
        if ! pir_fe_diff_output "[$name] native $TARGET $opt" "$exp" "$out"; then
            FAIL=$((FAIL + 1))
            return
        fi
    done

    # 3. LIR interpreter differential check (-O0 and -O2) on interp-compatible tests
    case "$name" in
        01_arith_and_bits|03_procs_and_nested|06_records_and_variants|15_dialects_and_modes|19_interp_regressions|20_exitcode)
            for opt in -O0 -O2; do
                local iout="$TMP_DIR/${name}_interp_${opt#-}.out"
                local ierr="$TMP_DIR/${name}_interp_${opt#-}.err"
                pir_fe_run "$iout" "$ierr" \
                    "$FPC_PIR" --pirc="$PIRC" --interp "$opt" "${extra_args[@]}" "$src" || true
                if [ "$PIR_FE_RC" -ne "$exp_rc" ]; then
                    echo "  FAIL [$name]: --interp $opt exited with $PIR_FE_RC (expected $exp_rc):"
                    cat "$ierr"
                    FAIL=$((FAIL + 1))
                    return
                fi
                if ! pir_fe_diff_output "[$name] --interp $opt" "$exp" "$iout"; then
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
if pir_fe_run "$TMP_DIR/neg_asm.out" "$TMP_DIR/neg_asm.err" \
        "$FPC_PIR" --pirc="$PIRC" --target="$TARGET" --emit-pir -FU"$TMP_DIR" "$ASM_SRC" -o "$TMP_DIR/neg_inline_asm.pir"; then
    echo "  FAIL [neg_inline_asm]: inline asm unexpectedly succeeded"
    FAIL=$((FAIL + 1))
else
    echo "  PASS [neg_inline_asm]: inline asm rejected as expected (rc=$PIR_FE_RC)"
    PASS=$((PASS + 1))
fi

# Cross-target PIR -> assembly lowering sanity
for xtarget in x86_64-apple-darwin riscv64-unknown-linux-gnu; do
    if ! pir_fe_check_cross_asm "$PIRC" "$xtarget" \
            "$TMP_DIR/01_arith_and_bits.pir" "$TMP_DIR/x_${xtarget}.s" "cross-$xtarget"; then
        FAIL=$((FAIL + 1))
    else
        echo "  PASS [cross-$xtarget]"
        PASS=$((PASS + 1))
    fi
done

pir_fe_summary "fpc-pir" "$PASS" "$FAIL"
