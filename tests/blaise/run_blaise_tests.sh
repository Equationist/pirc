#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# End-to-end differential test suite for frontends/blaise-pir (Blaise -> PIR v1.0.0 HIR).
# Verifies every test via:
#   1. Reference oracle: upstream Blaise compiler (when present & compatible),
#      falling back cleanly to <test>.expected or native -O0 self-differential
#      when upstream compiler/target/blaise is absent (e.g. clean pirboot build).
#   2. HIR verification (`pirc --verify-hir`)
#   3. LIR interpreter differential check (`blaise-pir --interp -O0` vs `-O2`, for interp-compatible tests)
#   4. Native host target execution (`-O0` and `-O2`) vs reference stdout
#   5. Native x86_64 macOS execution via Rosetta 2 (`-O2`, if available) vs reference stdout
#   6. Debug `.file`/`.loc` directive check (`-g --emit-pir`)
#   7. Cross-target PIR -> assembly lowering sanity (`riscv64-unknown-linux-gnu`)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
# shellcheck source=../lib/frontend_test_lib.sh
. "$ROOT/tests/lib/frontend_test_lib.sh"

PIRC="${PIRC:-$ROOT/build/pirc}"
TARGET="${TARGET:-$PIR_HOST_TRIPLE}"
BLAISE_PIR="${BLAISE_PIR:-$ROOT/frontends/blaise-pir/bin/blaise-pir}"
BLAISE_UPSTREAM="${BLAISE_UPSTREAM:-$ROOT/frontends/blaise-pir/build/upstream/blaise/compiler/target/blaise}"
BLAISE_RTL_SRC="$ROOT/frontends/blaise-pir/build/upstream/blaise/compiler/src/main/pascal"
BLAISE_STDLIB_SRC="$ROOT/frontends/blaise-pir/build/upstream/blaise/stdlib/src/main/pascal"
TMP_DIR="$ROOT/frontends/blaise-pir/build/test_out"
mkdir -p "$TMP_DIR"

if [ ! -x "$PIRC" ]; then
    echo "FAIL: pirc not found at $PIRC" >&2
    exit 1
fi
if [ ! -x "$BLAISE_PIR" ]; then
    echo "FAIL: blaise-pir not found at $BLAISE_PIR" >&2
    exit 1
fi

HAS_UPSTREAM=0
if [ -x "$BLAISE_UPSTREAM" ]; then
    HAS_UPSTREAM=1
else
    echo "[blaise-pir] note: upstream blaise binary not present at $BLAISE_UPSTREAM; using .expected / self-differential oracle"
fi

PASS=0
FAIL=0

run_one() {
    local src="$1"
    local name
    name="$(basename "$src" .pas)"
    local exp_file="$ROOT/tests/blaise/${name}.expected"
    local pir="$TMP_DIR/${name}.pir"
    local ref_bin="$TMP_DIR/${name}_ref"
    local ref_out="$TMP_DIR/${name}_ref.out"
    local bin_o0="$TMP_DIR/${name}_host_o0"
    local bin_o2="$TMP_DIR/${name}_host_o2"
    local bin_x64="$TMP_DIR/${name}_x64_o2"
    local have_ref=0

    # 1. Reference oracle: checked-in .expected golden file if present, else
    #    upstream Blaise binary if present, else native -O0 self-differential.
    if [ -f "$exp_file" ]; then
        cp "$exp_file" "$ref_out"
        have_ref=1
    elif [ "$HAS_UPSTREAM" -eq 1 ]; then
        mkdir -p "$TMP_DIR/ref_uc_${name}"
        if pir_fe_run "$TMP_DIR/${name}_ref_build.log" "$TMP_DIR/${name}_ref_build.err" \
            "$BLAISE_UPSTREAM" --source "$src" \
            --rtl-src "$BLAISE_RTL_SRC" \
            --unit-path "$ROOT/tests/blaise" \
            --unit-path "$BLAISE_STDLIB_SRC" \
            --unit-cache "$TMP_DIR/ref_uc_${name}" \
            --output "$ref_bin"; then
            if ! pir_fe_run "$ref_out" "$TMP_DIR/${name}_ref_run.err" "$ref_bin"; then
                echo "  FAIL [$name]: upstream blaise reference execution returned $PIR_FE_RC"
                cat "$TMP_DIR/${name}_ref_run.err"
                FAIL=$((FAIL + 1))
                return
            fi
            have_ref=1
        else
            echo "  FAIL [$name]: upstream blaise compile failed (rc=$PIR_FE_RC):"
            cat "$TMP_DIR/${name}_ref_build.log" "$TMP_DIR/${name}_ref_build.err"
            FAIL=$((FAIL + 1))
            return
        fi
    fi

    # 2. Emit PIR & verify HIR
    if ! pir_fe_run_quiet "$TMP_DIR/${name}_emit.err" \
        "$BLAISE_PIR" --pirc="$PIRC" --target="$TARGET" --emit-pir "$src" -o "$pir"; then
        echo "  FAIL [$name]: blaise-pir --emit-pir failed (rc=$PIR_FE_RC):"
        cat "$TMP_DIR/${name}_emit.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_run_quiet "$TMP_DIR/${name}_verify.err" \
        "$PIRC" --verify-hir "$pir"; then
        echo "  FAIL [$name]: pirc --verify-hir failed (rc=$PIR_FE_RC):"
        cat "$TMP_DIR/${name}_verify.err"
        FAIL=$((FAIL + 1))
        return
    fi

    # 3. Native host target (-O0 and -O2)
    if ! pir_fe_run_quiet "$TMP_DIR/${name}_o0.err" \
        "$BLAISE_PIR" --pirc="$PIRC" --target="$TARGET" -O0 "$src" -o "$bin_o0"; then
        echo "  FAIL [$name]: native $TARGET -O0 build failed (rc=$PIR_FE_RC):"
        cat "$TMP_DIR/${name}_o0.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_run "$TMP_DIR/${name}_o0.out" "$TMP_DIR/${name}_o0_run.err" "$bin_o0"; then
        echo "  FAIL [$name]: native $TARGET -O0 execution returned non-zero ($PIR_FE_RC)"
        cat "$TMP_DIR/${name}_o0_run.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if [ "$have_ref" -eq 0 ]; then
        cp "$TMP_DIR/${name}_o0.out" "$ref_out"
        have_ref=1
    elif ! pir_fe_diff_output "[$name] native $TARGET -O0" "$ref_out" "$TMP_DIR/${name}_o0.out"; then
        FAIL=$((FAIL + 1))
        return
    fi

    if ! pir_fe_run_quiet "$TMP_DIR/${name}_o2.err" \
        "$BLAISE_PIR" --pirc="$PIRC" --target="$TARGET" -O2 "$src" -o "$bin_o2"; then
        echo "  FAIL [$name]: native $TARGET -O2 build failed (rc=$PIR_FE_RC):"
        cat "$TMP_DIR/${name}_o2.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_run "$TMP_DIR/${name}_o2.out" "$TMP_DIR/${name}_o2_run.err" "$bin_o2"; then
        echo "  FAIL [$name]: native $TARGET -O2 execution returned non-zero ($PIR_FE_RC)"
        cat "$TMP_DIR/${name}_o2_run.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_diff_output "[$name] native $TARGET -O2" "$ref_out" "$TMP_DIR/${name}_o2.out"; then
        FAIL=$((FAIL + 1))
        return
    fi

    # 4. LIR interpreter (-O0 and -O2) for tests supported by minimal PIR interp runtime
    case "$name" in
        01_arith_and_bits|03_control_flow|04_procs_var_nested|06_records_and_operators|10_interfaces|11_generics|15_multi_unit|18_interp_regressions)
            if ! pir_fe_run "$TMP_DIR/${name}_interp0.out" "$TMP_DIR/${name}_interp0.err" \
                "$BLAISE_PIR" --pirc="$PIRC" --interp -O0 "$src"; then
                echo "  FAIL [$name]: blaise-pir --interp -O0 failed (rc=$PIR_FE_RC):"
                cat "$TMP_DIR/${name}_interp0.err"
                FAIL=$((FAIL + 1))
                return
            fi
            if ! pir_fe_diff_output "[$name] --interp -O0" "$ref_out" "$TMP_DIR/${name}_interp0.out"; then
                FAIL=$((FAIL + 1))
                return
            fi
            if ! pir_fe_run "$TMP_DIR/${name}_interp2.out" "$TMP_DIR/${name}_interp2.err" \
                "$BLAISE_PIR" --pirc="$PIRC" --interp -O2 "$src"; then
                echo "  FAIL [$name]: blaise-pir --interp -O2 failed (rc=$PIR_FE_RC):"
                cat "$TMP_DIR/${name}_interp2.err"
                FAIL=$((FAIL + 1))
                return
            fi
            if ! pir_fe_diff_output "[$name] --interp -O2" "$ref_out" "$TMP_DIR/${name}_interp2.out"; then
                FAIL=$((FAIL + 1))
                return
            fi
            ;;
    esac

    # 5. Native x86_64 (-O2 via Rosetta 2 on Apple Silicon)
    if [ "$TARGET" = "aarch64-apple-darwin" ] && pir_has_rosetta; then
        if ! pir_fe_run_quiet "$TMP_DIR/${name}_x64.err" \
            "$BLAISE_PIR" --pirc="$PIRC" --target=x86_64-apple-darwin -O2 "$src" -o "$bin_x64"; then
            echo "  FAIL [$name]: x86_64 -O2 build failed (rc=$PIR_FE_RC):"
            cat "$TMP_DIR/${name}_x64.err"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! pir_fe_run "$TMP_DIR/${name}_x64.out" "$TMP_DIR/${name}_x64_run.err" arch -x86_64 "$bin_x64"; then
            echo "  FAIL [$name]: x86_64 -O2 execution returned non-zero ($PIR_FE_RC)"
            cat "$TMP_DIR/${name}_x64_run.err"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! pir_fe_diff_output "[$name] x86_64 -O2" "$ref_out" "$TMP_DIR/${name}_x64.out"; then
            FAIL=$((FAIL + 1))
            return
        fi
    fi

    echo "  PASS [$name]"
    PASS=$((PASS + 1))
}

echo "[blaise-pir] Running Blaise ICodeGen -> PIR differential test suite..."
for f in "$ROOT"/tests/blaise/[0-9][0-9]_*.pas; do
    run_one "$f"
done

# 6. Debug .file / .loc directives check
echo "[blaise-pir] Debug loc directives check..."
DBG_PIR="$TMP_DIR/01_debug.pir"
if pir_fe_run_quiet "$TMP_DIR/01_debug.err" \
    "$BLAISE_PIR" --pirc="$PIRC" -g --target="$TARGET" --emit-pir "$ROOT/tests/blaise/01_arith_and_bits.pas" -o "$DBG_PIR" \
    && pir_fe_check_debug_pir "$PIRC" "$DBG_PIR" "[debug loc directives]"; then
    echo "  PASS [debug loc directives]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [debug loc directives]"
    [ -s "$TMP_DIR/01_debug.err" ] && cat "$TMP_DIR/01_debug.err"
    FAIL=$((FAIL + 1))
fi

# 7. Cross-target PIR -> assembly check (RISC-V 64)
echo "[blaise-pir] Cross-target check (riscv64-unknown-linux-gnu)..."
RV64_PIR="$TMP_DIR/01_rv64.pir"
if pir_fe_run_quiet "$TMP_DIR/01_rv64_emit.err" \
    "$BLAISE_PIR" --pirc="$PIRC" --target=riscv64-unknown-linux-gnu --emit-pir "$ROOT/tests/blaise/01_arith_and_bits.pas" -o "$RV64_PIR" \
    && pir_fe_check_cross_asm "$PIRC" "riscv64-unknown-linux-gnu" "$RV64_PIR" "$TMP_DIR/01_rv64.s" "[cross-target riscv64-unknown-linux-gnu]"; then
    echo "  PASS [cross-target riscv64-unknown-linux-gnu]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [cross-target riscv64-unknown-linux-gnu]"
    [ -s "$TMP_DIR/01_rv64_emit.err" ] && cat "$TMP_DIR/01_rv64_emit.err"
    FAIL=$((FAIL + 1))
fi

pir_fe_summary "blaise-pir" "$PASS" "$FAIL"
