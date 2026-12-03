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

echo "[pirboot] Summary: $PASS passed, $FAIL failed"
if [ "$FAIL" -ne 0 ]; then
    exit 1
fi
