#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause
#
# End-to-end test suite for `pirboot` (declarative frontend bootstrapper).
# Tests:
#   1. Conditional directives ({$IFDEF}/{$ELSE}/{$ENDIF}), case-insensitivity,
#      nested comments, PEG+Pratt, and AST rewrites (tiny_pascal.pbl).
#   2. All 14 upstream Hare tests compiled via declarative boot/hare.pbl ->
#      pirc --verify-hir -> native ARM64 (-O0 and -O2) + cross-target riscv64.

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PIRC="${PIRC:-$ROOT/build/pirc}"
PIRBOOT="${PIRBOOT:-$ROOT/build/pirboot}"
TMP_DIR="$ROOT/build/pirboot_test_out"
mkdir -p "$TMP_DIR"

PASS=0
FAIL=0

echo "[pirboot] 1. Smoke test: tiny_pascal.pbl (conditionals, nested comments, rewrites)..."
"$PIRBOOT" "$ROOT/tests/pirboot/tiny_pascal.pbl" -D USE_FACT "$ROOT/tests/pirboot/smoke_cond.pas" -o "$TMP_DIR/smoke_fact.pir"
"$PIRC" --verify-hir "$TMP_DIR/smoke_fact.pir"
set +e
"$PIRC" --interp "$TMP_DIR/smoke_fact.pir"
RC_FACT=$?
set -e
if [ "$RC_FACT" -eq 42 ]; then
    echo "  PASS [tiny_pascal -D USE_FACT => 42]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [tiny_pascal -D USE_FACT]: expected 42, got $RC_FACT"
    FAIL=$((FAIL + 1))
fi

"$PIRBOOT" "$ROOT/tests/pirboot/tiny_pascal.pbl" "$ROOT/tests/pirboot/smoke_cond.pas" -o "$TMP_DIR/smoke_nofact.pir"
"$PIRC" --verify-hir "$TMP_DIR/smoke_nofact.pir"
set +e
"$PIRC" --interp "$TMP_DIR/smoke_nofact.pir"
RC_NOFACT=$?
set -e
if [ "$RC_NOFACT" -eq 10 ]; then
    echo "  PASS [tiny_pascal without -D USE_FACT => 10]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [tiny_pascal without -D USE_FACT]: expected 10, got $RC_NOFACT"
    FAIL=$((FAIL + 1))
fi

echo "[pirboot] 1b. Metalanguage feature suite: meta_features.pbl..."
"$PIRBOOT" "$ROOT/tests/pirboot/meta_features.pbl" -D PICK_ELIF "$ROOT/tests/pirboot/meta_features.src" "$ROOT/tests/pirboot/smoke_cond.pas" -o "$TMP_DIR/meta_features.pir"
"$PIRC" --verify-hir "$TMP_DIR/meta_features.pir"
set +e
"$PIRC" --interp "$TMP_DIR/meta_features.pir"
RC_META=$?
set -e
if [ "$RC_META" -eq 42 ]; then
    echo "  PASS [meta_features => 42]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [meta_features]: expected 42, got $RC_META"
    FAIL=$((FAIL + 1))
fi

echo "[pirboot] 2. Hare proof-of-concept: boot/hare.pbl against all 14 tests/hare/*.ha..."
HARE_RT="$ROOT/frontends/hare-pir/runtime/hare_pir_rt.c"
for f in "$ROOT"/tests/hare/[0-9][0-9]_*.ha; do
    name="$(basename "$f" .ha)"
    extra=()
    if [ "$name" = "12_init_fini_and_defines" ]; then
        extra=(-D "MAGIC_NUM:int=42")
    fi
    pir="$TMP_DIR/hare_${name}.pir"
    o0="$TMP_DIR/hare_${name}_o0.o"
    b0="$TMP_DIR/hare_${name}_o0"
    o2="$TMP_DIR/hare_${name}_o2.o"
    b2="$TMP_DIR/hare_${name}_o2"
    err="$TMP_DIR/hare_${name}.err"

    if "$PIRBOOT" "$ROOT/boot/hare.pbl" ${extra[@]+"${extra[@]}"} -I "$ROOT/tests/hare" "$f" -o "$pir" 2>"$err" \
       && "$PIRC" --verify-hir "$pir" 2>>"$err" \
       && "$PIRC" --target=aarch64-apple-darwin -O0 -c "$pir" -o "$o0" 2>>"$err" \
       && cc "$o0" "$HARE_RT" -o "$b0" 2>>"$err" \
       && "$b0" 2>>"$err" \
       && "$PIRC" --target=aarch64-apple-darwin -O2 -c "$pir" -o "$o2" 2>>"$err" \
       && cc "$o2" "$HARE_RT" -o "$b2" 2>>"$err" \
       && "$b2" 2>>"$err"; then
        echo "  PASS [hare/$name]"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [hare/$name]:"
        cat "$err"
        FAIL=$((FAIL + 1))
    fi
done

echo "[pirboot] 3. Cross-target check (boot/hare.pbl -> riscv64-unknown-linux-gnu)..."
if "$PIRBOOT" "$ROOT/boot/hare.pbl" --target=riscv64-unknown-linux-gnu "$ROOT/tests/hare/01_arith_and_bits.ha" -o "$TMP_DIR/hare_rv64.pir" \
   && "$PIRC" --verify-hir "$TMP_DIR/hare_rv64.pir" \
   && "$PIRC" --target=riscv64-unknown-linux-gnu -O2 -S "$TMP_DIR/hare_rv64.pir" -o "$TMP_DIR/hare_rv64.s"; then
    echo "  PASS [hare/cross-target riscv64]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [hare/cross-target riscv64]"
    FAIL=$((FAIL + 1))
fi

run_hare_case() {
    local label="$1"
    local src="$2"
    local expect_abort="$3"
    shift 3
    local pir="$TMP_DIR/${label}.pir"
    local o0="$TMP_DIR/${label}_o0.o"
    local b0="$TMP_DIR/${label}_o0"
    local o2="$TMP_DIR/${label}_o2.o"
    local b2="$TMP_DIR/${label}_o2"
    local err="$TMP_DIR/${label}.err"

    if ! "$PIRBOOT" "$ROOT/boot/hare.pbl" "$@" "$src" -o "$pir" 2>"$err" \
       || ! "$PIRC" --verify-hir "$pir" 2>>"$err" \
       || ! "$PIRC" -O0 -c "$pir" -o "$o0" 2>>"$err" \
       || ! cc "$o0" "$HARE_RT" -lm -o "$b0" 2>>"$err" \
       || ! "$PIRC" -O2 -c "$pir" -o "$o2" 2>>"$err" \
       || ! cc "$o2" "$HARE_RT" -lm -o "$b2" 2>>"$err"; then
        echo "  FAIL [$label] (compile):"
        cat "$err"
        FAIL=$((FAIL + 1))
        return
    fi

    if [ "$expect_abort" = "1" ]; then
        set +e
        ( "$b0" ) >/dev/null 2>&1; local rc0=$?
        ( "$b2" ) >/dev/null 2>&1; local rc2=$?
        set -e
        if [ "$rc0" -ne 0 ] && [ "$rc2" -ne 0 ]; then
            echo "  PASS [$label (expected abort)]"
            PASS=$((PASS + 1))
        else
            echo "  FAIL [$label]: expected non-zero abort, got O0=$rc0 O2=$rc2"
            FAIL=$((FAIL + 1))
        fi
    else
        if "$b0" 2>>"$err" && "$b2" 2>>"$err"; then
            echo "  PASS [$label]"
            PASS=$((PASS + 1))
        else
            echo "  FAIL [$label] (run):"
            cat "$err"
            FAIL=$((FAIL + 1))
        fi
    fi
}

HARE_RT_SHIM="$ROOT/tests/pirboot/hare_rt"
HARE_A3_DIR="$ROOT/frontends/hare-pir/tests"
if [ -d "$HARE_A3_DIR" ]; then
    echo "[pirboot] 4. Hare Track A3 regression suite (frontends/hare-pir/tests/reg_a3_*.ha)..."
    for f in "$HARE_A3_DIR"/reg_a3_*.ha; do
        [ -f "$f" ] || continue
        name="$(basename "$f" .ha)"
        exp_ab=0
        if [ "$name" = "reg_a3_append_oob" ]; then exp_ab=1; fi
        run_hare_case "hare_a3_${name}" "$f" "$exp_ab" -I "$HARE_RT_SHIM" -I "$HARE_A3_DIR"
    done
fi

UPSTREAM_HC="$ROOT/frontends/hare-pir/build/upstream/harec/tests"
UPSTREAM_TM="$ROOT/frontends/hare-pir/build/upstream/harec/testmod"
if [ -d "$UPSTREAM_HC" ]; then
    echo "[pirboot] 5. Upstream harec full test suite (39 tests, -O0 and -O2)..."
    for f in "$UPSTREAM_HC"/[0-9][0-9]-*.ha; do
        [ -f "$f" ] || continue
        name="$(basename "$f" .ha)"
        run_hare_case "harec_${name}" "$f" 0 -I "$HARE_RT_SHIM" -I "$UPSTREAM_TM" -I "$UPSTREAM_HC"
    done
fi

BLAISE_RT="$ROOT/frontends/blaise-pir/runtime/blaise_pir_rt.c"
PIR_RT="$ROOT/runtime/pir_rt.c"
BLAISE_RT_OBJ="$TMP_DIR/blaise_pir_rt.o"
PIR_RT_OBJ="$TMP_DIR/pir_rt.o"
cc -std=c99 -O2 -c "$BLAISE_RT" -o "$BLAISE_RT_OBJ"
cc -std=c99 -O2 -c "$PIR_RT" -o "$PIR_RT_OBJ"

echo "[pirboot] 6. Blaise proof-of-concept: boot/blaise.pbl against all 15 tests/blaise/*.pas..."
BLAISE_REF_DIR="$ROOT/frontends/blaise-pir/build/test_out"
for f in "$ROOT"/tests/blaise/[0-9][0-9]_*.pas; do
    name="$(basename "$f" .pas)"
    pir="$TMP_DIR/blaise_${name}.pir"
    o0="$TMP_DIR/blaise_${name}_o0.o"
    b0="$TMP_DIR/blaise_${name}_o0"
    o2="$TMP_DIR/blaise_${name}_o2.o"
    b2="$TMP_DIR/blaise_${name}_o2"
    out0="$TMP_DIR/blaise_${name}_o0.out"
    out2="$TMP_DIR/blaise_${name}_o2.out"
    err="$TMP_DIR/blaise_${name}.err"
    ref="$BLAISE_REF_DIR/${name}_ref.out"

    if "$PIRBOOT" "$ROOT/boot/blaise.pbl" -I "$ROOT/tests/blaise" "$f" -o "$pir" 2>"$err" \
       && "$PIRC" --verify-hir "$pir" 2>>"$err" \
       && "$PIRC" -O0 -c "$pir" -o "$o0" 2>>"$err" \
       && cc "$o0" "$BLAISE_RT_OBJ" "$PIR_RT_OBJ" -lm -o "$b0" 2>>"$err" \
       && "$b0" >"$out0" 2>>"$err" \
       && "$PIRC" -O2 -c "$pir" -o "$o2" 2>>"$err" \
       && cc "$o2" "$BLAISE_RT_OBJ" "$PIR_RT_OBJ" -lm -o "$b2" 2>>"$err" \
       && "$b2" >"$out2" 2>>"$err" \
       && cmp -s "$out0" "$out2" \
       && { [ ! -f "$ref" ] || cmp -s "$ref" "$out2"; }; then
        echo "  PASS [blaise/$name]"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [blaise/$name]:"
        cat "$err"
        if [ -f "$ref" ] && [ -f "$out2" ]; then
            diff -u "$ref" "$out2" | head -n 20 || true
        fi
        FAIL=$((FAIL + 1))
    fi
done

BLAISE_CVAR="$ROOT/frontends/blaise-pir/tests/reg_a3_cvar.pas"
if [ -f "$BLAISE_CVAR" ]; then
    pir="$TMP_DIR/blaise_reg_cvar.pir"
    o2="$TMP_DIR/blaise_reg_cvar.o"
    bin="$TMP_DIR/blaise_reg_cvar"
    out="$TMP_DIR/blaise_reg_cvar.out"
    err="$TMP_DIR/blaise_reg_cvar.err"
    if "$PIRBOOT" "$ROOT/boot/blaise.pbl" "$BLAISE_CVAR" -o "$pir" 2>"$err" \
       && "$PIRC" --verify-hir "$pir" 2>>"$err" \
       && "$PIRC" -O2 -c "$pir" -o "$o2" 2>>"$err" \
       && cc "$o2" "$BLAISE_RT_OBJ" "$PIR_RT_OBJ" -lm -o "$bin" 2>>"$err" \
       && "$bin" >"$out" 2>>"$err" \
       && grep -q "out=200 -12 -300 50000 1 1.5 2.5" "$out"; then
        echo "  PASS [blaise/reg_a3_cvar]"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [blaise/reg_a3_cvar]:"
        cat "$err"
        FAIL=$((FAIL + 1))
    fi
fi

BLAISE_COMP_DIR="$ROOT/frontends/blaise-pir/build/upstream/blaise/compiler/src/main/pascal"
BLAISE_STDLIB_DIR="$ROOT/frontends/blaise-pir/build/upstream/blaise/stdlib/src/main/pascal"
BLAISE_SRC_DIR="$ROOT/frontends/blaise-pir/src"
if [ -d "$BLAISE_COMP_DIR" ] && [ -d "$BLAISE_STDLIB_DIR" ]; then
    echo "[pirboot] 7. Full Blaise self-hosting bootstrap (Stage0 pirboot -> Stage1 -> Stage2 == Stage3)..."
    err="$TMP_DIR/blaise_boot.err"
    s1_pir="$TMP_DIR/blaise_pir_s1.pir"
    s1_o="$TMP_DIR/blaise_pir_s1.o"
    s1_bin="$TMP_DIR/blaise-pir-stage1"
    s2_pir="$TMP_DIR/blaise_pir_s2.pir"
    s2_o="$TMP_DIR/blaise_pir_s2.o"
    s2_bin="$TMP_DIR/blaise-pir-stage2"
    s3_pir="$TMP_DIR/blaise_pir_s3.pir"
    # Use release pirboot/pirc if present for the 78k-line bootstrap, falling back to $PIRBOOT/$PIRC
    BOOT_PB="$ROOT/build/pirboot"
    [ -x "$BOOT_PB" ] || BOOT_PB="$PIRBOOT"
    BOOT_PC="$ROOT/build/pirc"
    [ -x "$BOOT_PC" ] || BOOT_PC="$PIRC"
    if "$BOOT_PB" "$ROOT/boot/blaise.pbl" -D DARWIN -D CPUARM64 \
           -I "$BLAISE_SRC_DIR" -I "$BLAISE_COMP_DIR" -I "$BLAISE_STDLIB_DIR" \
           "$BLAISE_SRC_DIR/blaise_pir.pas" -o "$s1_pir" 2>"$err" \
       && "$BOOT_PC" --verify-hir "$s1_pir" 2>>"$err" \
       && "$BOOT_PC" -O0 -c "$s1_pir" -o "$s1_o" 2>>"$err" \
       && cc "$s1_o" "$BLAISE_RT_OBJ" "$PIR_RT_OBJ" -lm -o "$s1_bin" 2>>"$err" \
       && "$s1_bin" --pirc="$BOOT_PC" -O0 \
           --unit-path="$BLAISE_SRC_DIR" --unit-path="$BLAISE_COMP_DIR" --unit-path="$BLAISE_STDLIB_DIR" \
           -d DARWIN -d CPUARM64 "$BLAISE_SRC_DIR/blaise_pir.pas" --emit-pir -o "$s2_pir" 2>>"$err" \
       && "$BOOT_PC" --verify-hir "$s2_pir" 2>>"$err" \
       && "$BOOT_PC" -O0 -c "$s2_pir" -o "$s2_o" 2>>"$err" \
       && cc "$s2_o" "$BLAISE_RT_OBJ" "$PIR_RT_OBJ" -lm -o "$s2_bin" 2>>"$err" \
       && "$s2_bin" --pirc="$BOOT_PC" -O0 \
           --unit-path="$BLAISE_SRC_DIR" --unit-path="$BLAISE_COMP_DIR" --unit-path="$BLAISE_STDLIB_DIR" \
           -d DARWIN -d CPUARM64 "$BLAISE_SRC_DIR/blaise_pir.pas" --emit-pir -o "$s3_pir" 2>>"$err" \
       && cmp -s "$s2_pir" "$s3_pir"; then
        echo "  PASS [blaise/self-hosting bootstrap stage0->stage1->stage2==stage3 ($(wc -l < "$s2_pir" | tr -d ' ') PIR lines)]"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [blaise/self-hosting bootstrap]:"
        cat "$err"
        FAIL=$((FAIL + 1))
    fi
fi

echo "[pirboot] 8. C3 proof-of-concept: boot/c3.pbl against all 16 tests/c3/*.c3 (-O0 and -O2)..."
C3_REF_DIR="$ROOT/frontends/c3-pir/build/test_out"
C3_STD_SHIM="$ROOT/tests/pirboot/c3_std"
for f in "$ROOT"/tests/c3/[0-9][0-9]_*.c3; do
    name="$(basename "$f" .c3)"
    pir="$TMP_DIR/c3_${name}.pir"
    o0="$TMP_DIR/c3_${name}_o0.o"
    b0="$TMP_DIR/c3_${name}_o0"
    o2="$TMP_DIR/c3_${name}_o2.o"
    b2="$TMP_DIR/c3_${name}_o2"
    out0="$TMP_DIR/c3_${name}_o0.out"
    out2="$TMP_DIR/c3_${name}_o2.out"
    err="$TMP_DIR/c3_${name}.err"
    ref="$C3_REF_DIR/${name}_ref.out"

    if "$PIRBOOT" "$ROOT/boot/c3.pbl" -I "$ROOT/tests/c3" -I "$C3_STD_SHIM" "$f" -o "$pir" 2>"$err" \
       && "$PIRC" --verify-hir "$pir" 2>>"$err" \
       && "$PIRC" -O0 -c "$pir" -o "$o0" 2>>"$err" \
       && cc "$o0" -lm -o "$b0" 2>>"$err" \
       && "$b0" >"$out0" 2>>"$err" \
       && "$PIRC" -O2 -c "$pir" -o "$o2" 2>>"$err" \
       && cc "$o2" -lm -o "$b2" 2>>"$err" \
       && "$b2" >"$out2" 2>>"$err" \
       && cmp -s "$out0" "$out2" \
       && { [ ! -f "$ref" ] || cmp -s "$ref" "$out2"; }; then
        echo "  PASS [c3/$name]"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [c3/$name]:"
        cat "$err"
        if [ -f "$ref" ] && [ -f "$out2" ]; then
            diff -u "$ref" "$out2" | head -n 20 || true
        fi
        FAIL=$((FAIL + 1))
    fi
done

echo "[pirboot] 9. C3 regressions, cross-target (riscv64), and upstream c3c examples..."
C3_A2="$ROOT/frontends/c3-pir/tests/regression_a2_c3.c3"
if [ -f "$C3_A2" ]; then
    pir="$TMP_DIR/c3_reg_a2.pir"
    o0="$TMP_DIR/c3_reg_a2_o0.o"
    b0="$TMP_DIR/c3_reg_a2_o0"
    o2="$TMP_DIR/c3_reg_a2_o2.o"
    b2="$TMP_DIR/c3_reg_a2_o2"
    err="$TMP_DIR/c3_reg_a2.err"
    if "$PIRBOOT" "$ROOT/boot/c3.pbl" "$C3_A2" -o "$pir" 2>"$err" \
       && "$PIRC" --verify-hir "$pir" 2>>"$err" \
       && "$PIRC" -O0 -c "$pir" -o "$o0" 2>>"$err" \
       && cc "$o0" -lm -o "$b0" 2>>"$err" \
       && "$b0" 2>>"$err" \
       && "$PIRC" -O2 -c "$pir" -o "$o2" 2>>"$err" \
       && cc "$o2" -lm -o "$b2" 2>>"$err" \
       && "$b2" 2>>"$err"; then
        echo "  PASS [c3/regression_a2_c3]"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [c3/regression_a2_c3]:"
        cat "$err"
        FAIL=$((FAIL + 1))
    fi
fi

if "$PIRBOOT" "$ROOT/boot/c3.pbl" --target=riscv64-unknown-linux-gnu "$ROOT/tests/c3/01_arith_and_bits.c3" -o "$TMP_DIR/c3_rv64.pir" \
   && "$PIRC" --verify-hir "$TMP_DIR/c3_rv64.pir" \
   && "$PIRC" --target=riscv64-unknown-linux-gnu -O2 -S "$TMP_DIR/c3_rv64.pir" -o "$TMP_DIR/c3_rv64.s"; then
    echo "  PASS [c3/cross-target riscv64]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [c3/cross-target riscv64]"
    FAIL=$((FAIL + 1))
fi

C3_EX_DIR="$ROOT/frontends/c3-pir/build/upstream/c3c/resources/examples"
if [ -d "$C3_EX_DIR" ]; then
    if "$PIRBOOT" "$ROOT/boot/c3.pbl" "$C3_EX_DIR/factorial_macro.c3" -o "$TMP_DIR/c3_ex_fm.pir" \
       && "$PIRC" --verify-hir "$TMP_DIR/c3_ex_fm.pir" \
       && "$PIRC" -O2 -c "$TMP_DIR/c3_ex_fm.pir" -o "$TMP_DIR/c3_ex_fm.o" \
       && cc "$TMP_DIR/c3_ex_fm.o" -lm -o "$TMP_DIR/c3_ex_fm" \
       && [ "$("$TMP_DIR/c3_ex_fm")" = "12! = 479001600" ]; then
        echo "  PASS [c3/upstream factorial_macro]"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [c3/upstream factorial_macro]"
        FAIL=$((FAIL + 1))
    fi
    if "$PIRBOOT" "$ROOT/boot/c3.pbl" -I "$C3_STD_SHIM" "$C3_EX_DIR/swap.c3" -o "$TMP_DIR/c3_ex_sw.pir" \
       && "$PIRC" --verify-hir "$TMP_DIR/c3_ex_sw.pir" \
       && "$PIRC" -O2 -c "$TMP_DIR/c3_ex_sw.pir" -o "$TMP_DIR/c3_ex_sw.o" \
       && cc "$TMP_DIR/c3_ex_sw.o" -lm -o "$TMP_DIR/c3_ex_sw" \
       && [ "$("$TMP_DIR/c3_ex_sw")" = "x: 456 y: 123" ]; then
        echo "  PASS [c3/upstream swap]"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [c3/upstream swap]"
        FAIL=$((FAIL + 1))
    fi
    if "$PIRBOOT" "$ROOT/boot/c3.pbl" "$C3_EX_DIR/mandelbrot.c3" -o "$TMP_DIR/c3_ex_mb.pir" \
       && "$PIRC" --verify-hir "$TMP_DIR/c3_ex_mb.pir" \
       && "$PIRC" -O2 -c "$TMP_DIR/c3_ex_mb.pir" -o "$TMP_DIR/c3_ex_mb.o" \
       && cc "$TMP_DIR/c3_ex_mb.o" -lm -o "$TMP_DIR/c3_ex_mb" \
       && "$TMP_DIR/c3_ex_mb" 64 >"$TMP_DIR/c3_ex_mb.pbm" \
       && [ "$(wc -c < "$TMP_DIR/c3_ex_mb.pbm" | tr -d ' ')" = "521" ]; then
        echo "  PASS [c3/upstream mandelbrot]"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [c3/upstream mandelbrot]"
        FAIL=$((FAIL + 1))
    fi
fi

ADA_RT="$ROOT/tests/pirboot/ada_boot_rt.c"
PIR_OS="$ROOT/runtime/pir_os_posix.c"
ADA_RT_OBJ="$TMP_DIR/ada_boot_rt.o"
PIR_OS_OBJ="$TMP_DIR/pir_os_posix.o"
cc -std=c99 -Wall -Wextra -Werror -O2 -c "$ADA_RT" -o "$ADA_RT_OBJ"
cc -std=c99 -O2 -c "$PIR_OS" -o "$PIR_OS_OBJ"

echo "[pirboot] 10. Ada 83 & Ada 95 direct tests: boot/ada.pbl (-O0 and -O2)..."
for f in \
    "$ROOT"/tests/ada83/01_checked_arith_and_exceptions.ada \
    "$ROOT"/tests/ada83/02_nested_subprograms_static_link.ada \
    "$ROOT"/tests/ada83/03_arrays_slices_and_bounds.ada \
    "$ROOT"/tests/ada83/04_records_variants_and_access.ada \
    "$ROOT"/tests/ada83/05_generics_and_control_flow.ada \
    "$ROOT"/tests/ada83/06_use_math.ada \
    "$ROOT"/tests/ada83/07_strings_and_fixed.ada \
    "$ROOT"/tests/ada95/01_scalars_modular_decimal.ada \
    "$ROOT"/tests/ada95/02_arrays_slices_strings.ada \
    "$ROOT"/tests/ada95/03_records_variants_discrims.ada; do
    [ -f "$f" ] || continue
    suite="$(basename "$(dirname "$f")")"
    name="$(basename "$f" .ada)"
    pir="$TMP_DIR/${suite}_${name}.pir"
    o0="$TMP_DIR/${suite}_${name}_o0.o"
    b0="$TMP_DIR/${suite}_${name}_o0"
    o2="$TMP_DIR/${suite}_${name}_o2.o"
    b2="$TMP_DIR/${suite}_${name}_o2"
    out0="$TMP_DIR/${suite}_${name}_o0.out"
    out2="$TMP_DIR/${suite}_${name}_o2.out"
    err="$TMP_DIR/${suite}_${name}.err"
    if "$PIRBOOT" "$ROOT/boot/ada.pbl" -I "$(dirname "$f")" "$f" -o "$pir" 2>"$err" \
       && "$PIRC" --verify-hir "$pir" 2>>"$err" \
       && "$PIRC" -O0 -c "$pir" -o "$o0" 2>>"$err" \
       && cc "$o0" "$ADA_RT_OBJ" "$PIR_RT_OBJ" "$PIR_OS_OBJ" -lm -o "$b0" 2>>"$err" \
       && "$b0" >"$out0" 2>>"$err" \
       && "$PIRC" -O2 -c "$pir" -o "$o2" 2>>"$err" \
       && cc "$o2" "$ADA_RT_OBJ" "$PIR_RT_OBJ" "$PIR_OS_OBJ" -lm -o "$b2" 2>>"$err" \
       && "$b2" >"$out2" 2>>"$err" \
       && cmp -s "$out0" "$out2"; then
        echo "  PASS [${suite}/${name}]"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [${suite}/${name}]:"
        cat "$err"
        FAIL=$((FAIL + 1))
    fi
done

BOOT_PB="$ROOT/build/pirboot"
[ -x "$BOOT_PB" ] || BOOT_PB="$PIRBOOT"
BOOT_PC="$ROOT/build/pirc"
[ -x "$BOOT_PC" ] || BOOT_PC="$PIRC"
HOST_ARCH="$(uname -m)"
HOST_OS="$(uname -s)"
HOST_TARGET="aarch64-apple-darwin"
if [ "$HOST_OS" = "Linux" ]; then
    if [ "$HOST_ARCH" = "x86_64" ]; then HOST_TARGET="x86_64-unknown-linux-gnu"
    else HOST_TARGET="aarch64-unknown-linux-gnu"; fi
elif [ "$HOST_ARCH" = "x86_64" ]; then
    HOST_TARGET="x86_64-apple-darwin"
fi

ADA83_SRC="$ROOT/frontends/ada83-pir/src"
DIANA_SRC="$ROOT/frontends/diana/source"
if [ -f "$ADA83_SRC/diana2pir.adb" ] && [ -d "$DIANA_SRC" ]; then
    echo "[pirboot] 11. Ada 83 compiler bootstrap (diana2pir + ada83_bind via boot/ada.pbl)..."
    err="$TMP_DIR/ada83_boot.err"
    d2p_pir="$TMP_DIR/diana2pir_s1.pir"
    d2p_o="$TMP_DIR/diana2pir_s1.o"
    d2p_bin="$TMP_DIR/diana2pir_s1"
    b83_pir="$TMP_DIR/ada83_bind_s1.pir"
    b83_o="$TMP_DIR/ada83_bind_s1.o"
    b83_bin="$TMP_DIR/ada83_bind_s1"
    if "$BOOT_PB" "$ROOT/boot/ada.pbl" -I "$ADA83_SRC" -I "$DIANA_SRC" \
           "$ADA83_SRC/diana2pir.adb" -o "$d2p_pir" 2>"$err" \
       && "$BOOT_PC" --verify-hir "$d2p_pir" 2>>"$err" \
       && "$BOOT_PC" -O0 -c "$d2p_pir" -o "$d2p_o" 2>>"$err" \
       && cc "$d2p_o" "$ADA_RT_OBJ" "$PIR_RT_OBJ" "$PIR_OS_OBJ" -lm -o "$d2p_bin" 2>>"$err" \
       && "$BOOT_PB" "$ROOT/boot/ada.pbl" -I "$ADA83_SRC" -I "$DIANA_SRC" \
           "$ADA83_SRC/ada83_bind.adb" -o "$b83_pir" 2>>"$err" \
       && "$BOOT_PC" --verify-hir "$b83_pir" 2>>"$err" \
       && "$BOOT_PC" -O0 -c "$b83_pir" -o "$b83_o" 2>>"$err" \
       && cc "$b83_o" "$ADA_RT_OBJ" "$PIR_RT_OBJ" "$PIR_OS_OBJ" -lm -o "$b83_bin" 2>>"$err"; then
        a83_ok=1
        a83_n=0
        if [ -x "$ROOT/frontends/ada83-pir/ada83-pir" ] && [ -x "$ROOT/frontends/ada83-pir/bin/diana2pir" ]; then
            for tf in \
                "$ROOT"/tests/ada83/01_checked_arith_and_exceptions.ada \
                "$ROOT"/tests/ada83/02_nested_subprograms_static_link.ada \
                "$ROOT"/tests/ada83/03_arrays_slices_and_bounds.ada \
                "$ROOT"/tests/ada83/04_records_variants_and_access.ada \
                "$ROOT"/tests/ada83/05_generics_and_control_flow.ada \
                "$ROOT"/tests/ada83/07_strings_and_fixed.ada \
                "$ROOT"/tests/ada83/08_non_c_semantics_stress.ada \
                "$ROOT"/tests/ada83/09_returned_arrays_and_lifetimes.ada; do
                [ -f "$tf" ] || continue
                tb="$(basename "$tf" .ada)"
                if "$ROOT/frontends/ada83-pir/ada83-pir" --emit-pir "$tf" -o "$TMP_DIR/a83_ref_${tb}.pir" 2>>"$err" \
                   && DIANA2PIR="$d2p_bin" ADA83_BIND="$b83_bin" \
                      "$ROOT/frontends/ada83-pir/ada83-pir" --emit-pir "$tf" -o "$TMP_DIR/a83_s1_${tb}.pir" 2>>"$err" \
                   && cmp -s "$TMP_DIR/a83_ref_${tb}.pir" "$TMP_DIR/a83_s1_${tb}.pir"; then
                    a83_n=$((a83_n + 1))
                else
                    echo "  FAIL [ada83/bootstrap $tb]: PIR mismatch"
                    a83_ok=0
                fi
            done
            # Multi-unit compile + bind via bootstrapped diana2pir + ada83_bind
            a83_lib="$TMP_DIR/a83_multi_lib"
            mkdir -p "$a83_lib"
            if DIANA2PIR="$d2p_bin" ADA83_BIND="$b83_bin" \
                   "$ROOT/frontends/ada83-pir/ada83-pir" --lib "$a83_lib" -c "$ROOT/tests/ada83/math_pkg.ads" 2>>"$err" \
               && DIANA2PIR="$d2p_bin" ADA83_BIND="$b83_bin" \
                   "$ROOT/frontends/ada83-pir/ada83-pir" --lib "$a83_lib" -c "$ROOT/tests/ada83/math_pkg.adb" 2>>"$err" \
               && DIANA2PIR="$d2p_bin" ADA83_BIND="$b83_bin" \
                   "$ROOT/frontends/ada83-pir/ada83-pir" --lib "$a83_lib" -c "$ROOT/tests/ada83/06_use_math.ada" 2>>"$err" \
               && DIANA2PIR="$d2p_bin" ADA83_BIND="$b83_bin" \
                   "$ROOT/frontends/ada83-pir/ada83-pir" --lib "$a83_lib" --bind USE_MATH -o "$TMP_DIR/a83_use_math" 2>>"$err" \
               && "$TMP_DIR/a83_use_math" | grep -q "doti=56"; then
                a83_n=$((a83_n + 1))
            else
                echo "  FAIL [ada83/bootstrap multi-unit USE_MATH]"
                a83_ok=0
            fi
        fi
        if [ "$a83_ok" -eq 1 ]; then
            echo "  PASS [ada83/bootstrap diana2pir + ada83_bind ($(wc -l < "$d2p_pir" | tr -d ' ') PIR lines, ${a83_n} bit-identical/multi-unit checks)]"
            PASS=$((PASS + 1))
        else
            cat "$err" | tail -n 30
            FAIL=$((FAIL + 1))
        fi
    else
        echo "  FAIL [ada83/bootstrap build]:"
        cat "$err" | tail -n 30
        FAIL=$((FAIL + 1))
    fi
fi

ADA95_SRC="$ROOT/frontends/ada95-pir/src"
if [ -f "$ADA95_SRC/tools/ada95c.adb" ] && [ -f "$ADA95_SRC/tools/ada95_bind.adb" ]; then
    echo "[pirboot] 12. Ada 95 compiler bootstrap (ada95c + ada95_bind via boot/ada.pbl)..."
    err="$TMP_DIR/ada95_boot.err"
    a95_pir="$TMP_DIR/ada95c_s1.pir"
    a95_o="$TMP_DIR/ada95c_s1.o"
    a95_bin="$TMP_DIR/ada95c_s1"
    b95_pir="$TMP_DIR/ada95_bind_s1.pir"
    b95_o="$TMP_DIR/ada95_bind_s1.o"
    b95_bin="$TMP_DIR/ada95_bind_s1"
    A95_INC="-I $ADA95_SRC/asis -I $ADA95_SRC/frontend -I $ADA95_SRC/sem -I $ADA95_SRC/codegen -I $ADA95_SRC/support -I $ADA95_SRC/tools"
    if "$BOOT_PB" "$ROOT/boot/ada.pbl" $A95_INC \
           "$ADA95_SRC/tools/ada95c.adb" -o "$a95_pir" 2>"$err" \
       && "$BOOT_PC" --verify-hir "$a95_pir" 2>>"$err" \
       && "$BOOT_PC" -O0 -c "$a95_pir" -o "$a95_o" 2>>"$err" \
       && cc "$a95_o" "$ADA_RT_OBJ" "$PIR_RT_OBJ" "$PIR_OS_OBJ" -lm -o "$a95_bin" 2>>"$err" \
       && "$BOOT_PB" "$ROOT/boot/ada.pbl" $A95_INC \
           "$ADA95_SRC/tools/ada95_bind.adb" -o "$b95_pir" 2>>"$err" \
       && "$BOOT_PC" --verify-hir "$b95_pir" 2>>"$err" \
       && "$BOOT_PC" -O0 -c "$b95_pir" -o "$b95_o" 2>>"$err" \
       && cc "$b95_o" "$ADA_RT_OBJ" "$PIR_RT_OBJ" "$PIR_OS_OBJ" -lm -o "$b95_bin" 2>>"$err"; then
        a95_ok=1
        a95_n=0
        A95_RTL="$ROOT/frontends/ada95-pir/rtl"
        A95_REF="$ROOT/frontends/ada95-pir/bin/ada95c"
        A95_BREF="$ROOT/frontends/ada95-pir/bin/ada95_bind"
        for tf in \
            "$ROOT"/tests/ada95/01_scalars_modular_decimal.ada \
            "$ROOT"/tests/ada95/02_arrays_slices_strings.ada \
            "$ROOT"/tests/ada95/04_tagged_oop_dispatch.ada \
            "$ROOT"/tests/ada95/08_generics_ada95.ada \
            "$ROOT"/tests/ada95/09_protected_and_tasks.ada \
            "$ROOT"/tests/ada95/14_rep_clauses_and_c_interop.ada \
            "$ROOT"/tests/ada95/15_ch23_scalars_discrims_access.ada \
            "$ROOT"/tests/ada95/16_ch4_exprs_aggs_attrs.ada \
            "$ROOT"/tests/ada95/20_ch13_rep_stdlib_interop.ada \
            "$ROOT"/tests/ada95/24_audit_a4_reg.ada; do
            [ -f "$tf" ] || continue
            tb="$(basename "$tf" .ada)"
            if "$a95_bin" --target="$HOST_TARGET" --rtl="$A95_RTL" --main -o "$TMP_DIR/a95_s1_${tb}.pir" "$tf" 2>>"$err" \
               && "$BOOT_PC" --verify-hir "$TMP_DIR/a95_s1_${tb}.pir" 2>>"$err"; then
                if [ -x "$A95_REF" ]; then
                    if "$A95_REF" --target="$HOST_TARGET" --rtl="$A95_RTL" --main -o "$TMP_DIR/a95_ref_${tb}.pir" "$tf" 2>>"$err" \
                       && diff -q -B "$TMP_DIR/a95_ref_${tb}.pir" "$TMP_DIR/a95_s1_${tb}.pir" >/dev/null 2>&1; then
                        a95_n=$((a95_n + 1))
                    else
                        echo "  FAIL [ada95/bootstrap $tb]: PIR mismatch vs GNAT"
                        a95_ok=0
                    fi
                else
                    a95_n=$((a95_n + 1))
                fi
            else
                echo "  FAIL [ada95/bootstrap $tb]"
                a95_ok=0
            fi
        done
        # Multi-unit compile + bind via bootstrapped ada95c + ada95_bind
        a95_lib="$TMP_DIR/a95_multi_lib"
        a95_rlib="$TMP_DIR/a95_multi_rlib"
        mkdir -p "$a95_lib" "$a95_rlib"
        m95_ok=1
        for mu in geometry.ads geometry.adb geometry-scaled.ads geometry-scaled.adb multi_child_main.adb; do
            "$a95_bin" --target="$HOST_TARGET" --rtl="$A95_RTL" --lib="$a95_lib" \
                --record-obj="$a95_lib/${mu}.o" -o "$a95_lib/${mu}.pir" "$ROOT/tests/ada95/multi/${mu}" 2>>"$err" \
                || m95_ok=0
            if [ -x "$A95_REF" ]; then
                "$A95_REF" --target="$HOST_TARGET" --rtl="$A95_RTL" --lib="$a95_rlib" \
                    --record-obj="$a95_rlib/${mu}.o" -o "$a95_rlib/${mu}.pir" "$ROOT/tests/ada95/multi/${mu}" 2>>"$err" \
                    && diff -q -B "$a95_rlib/${mu}.pir" "$a95_lib/${mu}.pir" >/dev/null 2>&1 \
                    || m95_ok=0
            fi
        done
        if [ "$m95_ok" -eq 1 ] \
           && "$b95_bin" --target="$HOST_TARGET" --lib="$a95_lib" --main=Multi_Child_Main --emit-pir="$a95_lib/bind.pir" 2>>"$err" \
           && "$BOOT_PC" --verify-hir "$a95_lib/bind.pir" 2>>"$err"; then
            if [ -x "$A95_BREF" ]; then
                if "$A95_BREF" --target="$HOST_TARGET" --lib="$a95_rlib" --main=Multi_Child_Main --emit-pir="$a95_rlib/bind.pir" 2>>"$err" \
                   && diff -q -B "$a95_rlib/bind.pir" "$a95_lib/bind.pir" >/dev/null 2>&1; then
                    a95_n=$((a95_n + 1))
                else
                    echo "  FAIL [ada95/bootstrap multi-unit bind]: PIR mismatch vs GNAT"
                    a95_ok=0
                fi
            else
                a95_n=$((a95_n + 1))
            fi
        else
            echo "  FAIL [ada95/bootstrap multi-unit]"
            a95_ok=0
        fi
        if [ "$a95_ok" -eq 1 ]; then
            echo "  PASS [ada95/bootstrap ada95c + ada95_bind ($(wc -l < "$a95_pir" | tr -d ' ') PIR lines, ${a95_n} identical/multi-unit checks)]"
            PASS=$((PASS + 1))
        else
            cat "$err" | tail -n 30
            FAIL=$((FAIL + 1))
        fi
    else
        echo "  FAIL [ada95/bootstrap build]:"
        cat "$err" | tail -n 30
        FAIL=$((FAIL + 1))
    fi
fi

echo "[pirboot] 13. Nim bootstrap: boot/nim.pbl against all 15 tests/nim/t*.nim..."
NIM_RT="$ROOT/frontends/nim-pir/runtime/nim_pir_rt.c"
NIM_RT_OBJ="$TMP_DIR/nim_pir_rt.o"
NIM_REF_DIR="$ROOT/frontends/nim-pir/build/test_out"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -c "$NIM_RT" -o "$NIM_RT_OBJ"
for f in "$ROOT"/tests/nim/t[0-9][0-9]_*.nim; do
    [ -f "$f" ] || continue
    name="$(basename "$f" .nim)"
    pir="$TMP_DIR/nim_${name}.pir"
    o0="$TMP_DIR/nim_${name}_o0.o"
    b0="$TMP_DIR/nim_${name}_o0"
    o2="$TMP_DIR/nim_${name}_o2.o"
    b2="$TMP_DIR/nim_${name}_o2"
    out0="$TMP_DIR/nim_${name}_o0.out"
    out2="$TMP_DIR/nim_${name}_o2.out"
    err="$TMP_DIR/nim_${name}.err"
    ref="$NIM_REF_DIR/${name}_ref.out"

    if "$PIRBOOT" "$ROOT/boot/nim.pbl" -I "$ROOT/tests/nim" "$f" -o "$pir" 2>"$err" \
       && "$PIRC" --verify-hir "$pir" 2>>"$err" \
       && "$PIRC" -O0 -c "$pir" -o "$o0" 2>>"$err" \
       && cc "$o0" "$NIM_RT_OBJ" "$PIR_RT_OBJ" -lm -o "$b0" 2>>"$err" \
       && "$b0" >"$out0" 2>>"$err" \
       && "$PIRC" -O2 -c "$pir" -o "$o2" 2>>"$err" \
       && cc "$o2" "$NIM_RT_OBJ" "$PIR_RT_OBJ" -lm -o "$b2" 2>>"$err" \
       && "$b2" >"$out2" 2>>"$err" \
       && cmp -s "$out0" "$out2" \
       && { [ ! -f "$ref" ] || cmp -s "$ref" "$out2"; }; then
        echo "  PASS [nim/$name]"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [nim/$name]:"
        cat "$err"
        if [ -f "$ref" ] && [ -f "$out2" ]; then
            diff -u "$ref" "$out2" | head -n 20 || true
        fi
        FAIL=$((FAIL + 1))
    fi
done

# Cross-target check for boot/nim.pbl (RISC-V 64)
NIM_RV_PIR="$TMP_DIR/nim_rv64.pir"
NIM_RV_ASM="$TMP_DIR/nim_rv64.s"
NIM_RV_ERR="$TMP_DIR/nim_rv64.err"
if "$PIRBOOT" "$ROOT/boot/nim.pbl" --target=riscv64-unknown-linux-gnu "$ROOT/tests/nim/t04_procs_var_and_recursion.nim" -o "$NIM_RV_PIR" 2>"$NIM_RV_ERR" \
   && "$PIRC" --verify-hir "$NIM_RV_PIR" 2>>"$NIM_RV_ERR" \
   && "$PIRC" --target=riscv64-unknown-linux-gnu -O2 -S "$NIM_RV_PIR" -o "$NIM_RV_ASM" 2>>"$NIM_RV_ERR" \
   && [ -s "$NIM_RV_ASM" ]; then
    echo "  PASS [nim/riscv64-unknown-linux-gnu -S]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [nim/riscv64-unknown-linux-gnu -S]:"
    cat "$NIM_RV_ERR"
    FAIL=$((FAIL + 1))
fi

echo "[pirboot] 14. Odin bootstrap: boot/odin.pbl against all 14 tests/odin/*.odin + multi-file pkg (-O0 and -O2)..."
for f in "$ROOT"/tests/odin/[0-9][0-9]_*.odin; do
    [ -f "$f" ] || continue
    name="$(basename "$f" .odin)"
    pir="$TMP_DIR/odin_${name}.pir"
    o0="$TMP_DIR/odin_${name}_o0.o"
    b0="$TMP_DIR/odin_${name}_o0"
    o2="$TMP_DIR/odin_${name}_o2.o"
    b2="$TMP_DIR/odin_${name}_o2"
    err="$TMP_DIR/odin_${name}.err"
    extra_defs=""
    if [ "$name" = "11_generics_when_config" ]; then
        extra_defs="-DMAGIC_NUM=42"
    fi

    if "$PIRBOOT" $extra_defs "$ROOT/boot/odin.pbl" "$f" -o "$pir" 2>"$err" \
       && "$PIRC" --verify-hir "$pir" 2>>"$err" \
       && "$PIRC" -O0 -c "$pir" -o "$o0" 2>>"$err" \
       && cc "$o0" -lm -o "$b0" 2>>"$err" \
       && "$b0" 2>>"$err" \
       && "$PIRC" -O2 -c "$pir" -o "$o2" 2>>"$err" \
       && cc "$o2" -lm -o "$b2" 2>>"$err" \
       && "$b2" 2>>"$err"; then
        echo "  PASS [odin/$name]"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [odin/$name]:"
        cat "$err"
        FAIL=$((FAIL + 1))
    fi
done

# Multi-file package test for boot/odin.pbl
ODIN_MF_PIR="$TMP_DIR/odin_15_multi.pir"
ODIN_MF_O0="$TMP_DIR/odin_15_multi_o0.o"
ODIN_MF_B0="$TMP_DIR/odin_15_multi_o0"
ODIN_MF_O2="$TMP_DIR/odin_15_multi_o2.o"
ODIN_MF_B2="$TMP_DIR/odin_15_multi_o2"
ODIN_MF_ERR="$TMP_DIR/odin_15_multi.err"
if "$PIRBOOT" "$ROOT/boot/odin.pbl" \
       "$ROOT/tests/odin/15_multi_file_pkg/main.odin" \
       "$ROOT/tests/odin/15_multi_file_pkg/helper.odin" \
       -o "$ODIN_MF_PIR" 2>"$ODIN_MF_ERR" \
   && "$PIRC" --verify-hir "$ODIN_MF_PIR" 2>>"$ODIN_MF_ERR" \
   && "$PIRC" -O0 -c "$ODIN_MF_PIR" -o "$ODIN_MF_O0" 2>>"$ODIN_MF_ERR" \
   && cc "$ODIN_MF_O0" -lm -o "$ODIN_MF_B0" 2>>"$ODIN_MF_ERR" \
   && "$ODIN_MF_B0" 2>>"$ODIN_MF_ERR" \
   && "$PIRC" -O2 -c "$ODIN_MF_PIR" -o "$ODIN_MF_O2" 2>>"$ODIN_MF_ERR" \
   && cc "$ODIN_MF_O2" -lm -o "$ODIN_MF_B2" 2>>"$ODIN_MF_ERR" \
   && "$ODIN_MF_B2" 2>>"$ODIN_MF_ERR"; then
    echo "  PASS [odin/15_multi_file_pkg]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [odin/15_multi_file_pkg]:"
    cat "$ODIN_MF_ERR"
    FAIL=$((FAIL + 1))
fi

# Cross-target check for boot/odin.pbl (RISC-V 64)
ODIN_RV_PIR="$TMP_DIR/odin_rv64.pir"
ODIN_RV_ASM="$TMP_DIR/odin_rv64.s"
ODIN_RV_ERR="$TMP_DIR/odin_rv64.err"
if "$PIRBOOT" "$ROOT/boot/odin.pbl" --target=riscv64-unknown-linux-gnu "$ROOT/tests/odin/01_arith_and_bits.odin" -o "$ODIN_RV_PIR" 2>"$ODIN_RV_ERR" \
   && "$PIRC" --verify-hir "$ODIN_RV_PIR" 2>>"$ODIN_RV_ERR" \
   && "$PIRC" --target=riscv64-unknown-linux-gnu -O2 -S "$ODIN_RV_PIR" -o "$ODIN_RV_ASM" 2>>"$ODIN_RV_ERR" \
   && [ -s "$ODIN_RV_ASM" ]; then
    echo "  PASS [odin/riscv64-unknown-linux-gnu -S]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [odin/riscv64-unknown-linux-gnu -S]:"
    cat "$ODIN_RV_ERR"
    FAIL=$((FAIL + 1))
fi

echo "[pirboot] Summary: $PASS passed, $FAIL failed"
if [ "$FAIL" -ne 0 ]; then
    exit 1
fi
