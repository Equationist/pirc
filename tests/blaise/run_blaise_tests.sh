#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# End-to-end differential test suite for frontends/blaise-pir (Blaise -> PIR v1.0.0 HIR).
# Verifies every test via:
#   1. Upstream bootstrapped Blaise compiler reference execution (stdout + exit code oracle)
#   2. HIR verification (`pirc --verify-hir`)
#   3. LIR interpreter differential check (`blaise-pir --interp -O0` vs `-O2`, for interp-compatible tests)
#   4. Native ARM64 macOS execution (`-O0` and `-O2`) vs upstream Blaise stdout
#   5. Native x86_64 macOS execution via Rosetta 2 (`-O2`, if available) vs upstream Blaise stdout
#   6. Debug `loc` directive check (`-g --emit-pir`)
#   7. Cross-target PIR -> assembly lowering sanity (`riscv64-unknown-linux-gnu`)

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
# shellcheck source=../lib/host_env.sh
. "$ROOT/tests/lib/host_env.sh"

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
if [ ! -x "$BLAISE_UPSTREAM" ]; then
    echo "FAIL: upstream blaise not found at $BLAISE_UPSTREAM" >&2
    exit 1
fi

PASS=0
FAIL=0

run_one() {
    local src="$1"
    local name
    name="$(basename "$src" .pas)"
    local pir="$TMP_DIR/${name}.pir"
    local ref_bin="$TMP_DIR/${name}_ref"
    local ref_out="$TMP_DIR/${name}_ref.out"
    local bin_o0="$TMP_DIR/${name}_arm64_o0"
    local bin_o2="$TMP_DIR/${name}_arm64_o2"
    local bin_x64="$TMP_DIR/${name}_x64_o2"

    # 1. Upstream Blaise reference oracle
    mkdir -p "$TMP_DIR/ref_uc_${name}"
    if ! "$BLAISE_UPSTREAM" --source "$src" \
        --rtl-src "$BLAISE_RTL_SRC" \
        --unit-path "$ROOT/tests/blaise" \
        --unit-path "$BLAISE_STDLIB_SRC" \
        --unit-cache "$TMP_DIR/ref_uc_${name}" \
        --output "$ref_bin" >"$TMP_DIR/${name}_ref_build.log" 2>&1; then
        echo "  FAIL [$name]: upstream blaise compile failed:"
        cat "$TMP_DIR/${name}_ref_build.log"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$ref_bin" >"$ref_out"; then
        echo "  FAIL [$name]: upstream blaise reference execution failed"
        FAIL=$((FAIL + 1))
        return
    fi

    # 2. Emit PIR & verify HIR
    if ! "$BLAISE_PIR" --target="$TARGET" --emit-pir "$src" -o "$pir" 2>"$TMP_DIR/${name}_emit.err"; then
        echo "  FAIL [$name]: blaise-pir --emit-pir failed:"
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

    # 3. LIR interpreter (-O0 and -O2) for tests supported by minimal PIR interp runtime
    case "$name" in
        01_arith_and_bits|03_control_flow|04_procs_var_nested|06_records_and_operators|10_interfaces|11_generics|15_multi_unit)
            if ! "$BLAISE_PIR" --pirc="$PIRC" --interp -O0 "$src" >"$TMP_DIR/${name}_interp0.out" 2>"$TMP_DIR/${name}_interp0.err"; then
                echo "  FAIL [$name]: blaise-pir --interp -O0 failed:"
                cat "$TMP_DIR/${name}_interp0.err"
                FAIL=$((FAIL + 1))
                return
            fi
            if ! cmp -s "$ref_out" "$TMP_DIR/${name}_interp0.out"; then
                echo "  FAIL [$name]: --interp -O0 output mismatch vs upstream blaise:"
                diff -u "$ref_out" "$TMP_DIR/${name}_interp0.out" || true
                FAIL=$((FAIL + 1))
                return
            fi
            if ! "$BLAISE_PIR" --pirc="$PIRC" --interp -O2 "$src" >"$TMP_DIR/${name}_interp2.out" 2>"$TMP_DIR/${name}_interp2.err"; then
                echo "  FAIL [$name]: blaise-pir --interp -O2 failed:"
                cat "$TMP_DIR/${name}_interp2.err"
                FAIL=$((FAIL + 1))
                return
            fi
            if ! cmp -s "$ref_out" "$TMP_DIR/${name}_interp2.out"; then
                echo "  FAIL [$name]: --interp -O2 output mismatch vs upstream blaise:"
                diff -u "$ref_out" "$TMP_DIR/${name}_interp2.out" || true
                FAIL=$((FAIL + 1))
                return
            fi
            ;;
    esac

    # 4. Native host target (-O0 and -O2)
    if ! "$BLAISE_PIR" --pirc="$PIRC" --target="$TARGET" -O0 "$src" -o "$bin_o0" 2>"$TMP_DIR/${name}_o0.err"; then
        echo "  FAIL [$name]: native $TARGET -O0 build failed:"
        cat "$TMP_DIR/${name}_o0.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$bin_o0" >"$TMP_DIR/${name}_o0.out"; then
        echo "  FAIL [$name]: native $TARGET -O0 execution returned non-zero ($?)"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! cmp -s "$ref_out" "$TMP_DIR/${name}_o0.out"; then
        echo "  FAIL [$name]: native $TARGET -O0 output mismatch vs upstream blaise:"
        diff -u "$ref_out" "$TMP_DIR/${name}_o0.out" || true
        FAIL=$((FAIL + 1))
        return
    fi

    if ! "$BLAISE_PIR" --pirc="$PIRC" --target="$TARGET" -O2 "$src" -o "$bin_o2" 2>"$TMP_DIR/${name}_o2.err"; then
        echo "  FAIL [$name]: native $TARGET -O2 build failed:"
        cat "$TMP_DIR/${name}_o2.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$bin_o2" >"$TMP_DIR/${name}_o2.out"; then
        echo "  FAIL [$name]: native $TARGET -O2 execution returned non-zero ($?)"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! cmp -s "$ref_out" "$TMP_DIR/${name}_o2.out"; then
        echo "  FAIL [$name]: native $TARGET -O2 output mismatch vs upstream blaise:"
        diff -u "$ref_out" "$TMP_DIR/${name}_o2.out" || true
        FAIL=$((FAIL + 1))
        return
    fi

    # 5. Native x86_64 (-O2 via Rosetta 2 on Apple Silicon)
    if [ "$TARGET" = "aarch64-apple-darwin" ] && pir_has_rosetta; then
        if ! "$BLAISE_PIR" --pirc="$PIRC" --target=x86_64-apple-darwin -O2 "$src" -o "$bin_x64" 2>"$TMP_DIR/${name}_x64.err"; then
            echo "  FAIL [$name]: x86_64 -O2 build failed:"
            cat "$TMP_DIR/${name}_x64.err"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! arch -x86_64 "$bin_x64" >"$TMP_DIR/${name}_x64.out"; then
            echo "  FAIL [$name]: x86_64 -O2 execution returned non-zero ($?)"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! cmp -s "$ref_out" "$TMP_DIR/${name}_x64.out"; then
            echo "  FAIL [$name]: x86_64 -O2 output mismatch vs upstream blaise:"
            diff -u "$ref_out" "$TMP_DIR/${name}_x64.out" || true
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

# 6. Debug loc directives check
echo "[blaise-pir] Debug loc directives check..."
DBG_PIR="$TMP_DIR/01_debug.pir"
if "$BLAISE_PIR" -g --target="$TARGET" --emit-pir "$ROOT/tests/blaise/01_arith_and_bits.pas" -o "$DBG_PIR" \
    && grep -q "^    \.loc 0," "$DBG_PIR" \
    && "$PIRC" --verify-hir "$DBG_PIR"; then
    echo "  PASS [debug loc directives]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [debug loc directives]"
    FAIL=$((FAIL + 1))
fi

# 7. Cross-target PIR -> assembly check (RISC-V 64)
echo "[blaise-pir] Cross-target check (riscv64-unknown-linux-gnu)..."
if "$BLAISE_PIR" --pirc="$PIRC" --target=riscv64-unknown-linux-gnu -O2 -S "$ROOT/tests/blaise/01_arith_and_bits.pas" -o "$TMP_DIR/01_rv64.s"; then
    echo "  PASS [cross-target riscv64-unknown-linux-gnu]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [cross-target riscv64-unknown-linux-gnu]"
    FAIL=$((FAIL + 1))
fi

echo "[blaise-pir] Summary: $PASS passed, $FAIL failed"
if [ "$FAIL" -ne 0 ]; then
    exit 1
fi
