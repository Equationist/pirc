#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause
#
# End-to-end test suite for frontends/odin-pir (Odin checked-AST -> PIR v1.0.0 HIR).
# Verifies every test via:
#   1. HIR verification (`pirc --verify-hir`)
#   2. LIR interpreter differential check (`pirc --interp -O0` and `-O2`, where host-libc-free)
#   3. Native ARM64 macOS execution (`-O0` and `-O2`)
#   4. Native x86_64 macOS execution via Rosetta 2 (`-O2`, if available)
#   5. Multi-file package compilation (`15_multi_file_pkg/`)
#   6. Debug `loc` directive check (`-g --emit-pir`)
#   7. Cross-target PIR -> assembly lowering sanity (`riscv64-unknown-linux-gnu`)

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PIRC="${PIRC:-$ROOT/build/pirc}"
ODIN_PIR="${ODIN_PIR:-$ROOT/frontends/odin-pir/bin/odin-pir}"
TMP_DIR="$ROOT/frontends/odin-pir/build/test_out"
mkdir -p "$TMP_DIR"

if [ ! -x "$PIRC" ]; then
    echo "FAIL: pirc not found at $PIRC" >&2
    exit 1
fi
if [ ! -x "$ODIN_PIR" ]; then
    echo "FAIL: odin-pir not found at $ODIN_PIR" >&2
    exit 1
fi

PASS=0
FAIL=0

run_one() {
    local src="$1"
    local name
    name="$(basename "$src" .odin)"
    local pir="$TMP_DIR/${name}.pir"
    local bin_o0="$TMP_DIR/${name}_arm64_o0"
    local bin_o2="$TMP_DIR/${name}_arm64_o2"
    local bin_x64="$TMP_DIR/${name}_x64_o2"

    local extra_flags=()
    if [ "$name" = "11_generics_when_config" ]; then
        extra_flags+=(-D "MAGIC_NUM=42")
    fi

    # 1. Emit PIR & verify HIR
    if ! "$ODIN_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin ${extra_flags[@]+"${extra_flags[@]}"} --emit-pir "$src" -o "$pir" 2>"$TMP_DIR/${name}_emit.err"; then
        echo "  FAIL [$name]: odin-pir --emit-pir failed:"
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

    # 2. LIR interpreter (-O0 and -O2) for tests without host libc callbacks / Darwin heap syscalls
    case "$name" in
        05_arrays_slices_dynarrays|12_globals_tls_init_fini|14_c_ffi_and_abi)
            ;;
        *)
            if ! "$PIRC" --interp -O0 "$pir" 2>"$TMP_DIR/${name}_interp0.err"; then
                echo "  FAIL [$name]: pirc --interp -O0 failed:"
                cat "$TMP_DIR/${name}_interp0.err"
                FAIL=$((FAIL + 1))
                return
            fi
            if ! "$PIRC" --interp -O2 "$pir" 2>"$TMP_DIR/${name}_interp2.err"; then
                echo "  FAIL [$name]: pirc --interp -O2 failed:"
                cat "$TMP_DIR/${name}_interp2.err"
                FAIL=$((FAIL + 1))
                return
            fi
            ;;
    esac

    # 3. Native ARM64 (-O0 and -O2)
    if ! "$ODIN_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin ${extra_flags[@]+"${extra_flags[@]}"} -O0 "$src" -o "$bin_o0" 2>"$TMP_DIR/${name}_o0.err"; then
        echo "  FAIL [$name]: native arm64 -O0 build failed:"
        cat "$TMP_DIR/${name}_o0.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$bin_o0"; then
        echo "  FAIL [$name]: native arm64 -O0 execution returned non-zero ($?)"
        FAIL=$((FAIL + 1))
        return
    fi

    if ! "$ODIN_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin ${extra_flags[@]+"${extra_flags[@]}"} -O2 "$src" -o "$bin_o2" 2>"$TMP_DIR/${name}_o2.err"; then
        echo "  FAIL [$name]: native arm64 -O2 build failed:"
        cat "$TMP_DIR/${name}_o2.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$bin_o2"; then
        echo "  FAIL [$name]: native arm64 -O2 execution returned non-zero ($?)"
        FAIL=$((FAIL + 1))
        return
    fi

    # 4. Native x86_64 (-O2 via Rosetta 2 on Apple Silicon)
    if arch -x86_64 /usr/bin/true 2>/dev/null; then
        if ! "$ODIN_PIR" --pirc="$PIRC" --target=x86_64-apple-darwin ${extra_flags[@]+"${extra_flags[@]}"} -O2 "$src" -o "$bin_x64" 2>"$TMP_DIR/${name}_x64.err"; then
            echo "  FAIL [$name]: x86_64 -O2 build failed:"
            cat "$TMP_DIR/${name}_x64.err"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! arch -x86_64 "$bin_x64"; then
            echo "  FAIL [$name]: x86_64 -O2 execution returned non-zero ($?)"
            FAIL=$((FAIL + 1))
            return
        fi
    fi

    echo "  PASS [$name]"
    PASS=$((PASS + 1))
}

echo "[odin-pir] Running Odin checked-AST -> PIR v1.0.0 test suite..."
for f in "$ROOT"/tests/odin/[0-9][0-9]_*.odin; do
    run_one "$f"
done

# 5. Multi-file package test
echo "[odin-pir] Multi-file package check (15_multi_file_pkg/)..."
PKG_BIN="$TMP_DIR/15_multi_file_pkg_arm64"
if "$ODIN_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin -O2 "$ROOT/tests/odin/15_multi_file_pkg" -o "$PKG_BIN" 2>"$TMP_DIR/pkg.err" \
    && "$PKG_BIN"; then
    echo "  PASS [15_multi_file_pkg]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [15_multi_file_pkg]:"
    cat "$TMP_DIR/pkg.err"
    FAIL=$((FAIL + 1))
fi

# 6. Debug loc directives check
echo "[odin-pir] Debug loc directives check..."
DBG_PIR="$TMP_DIR/01_debug.pir"
if "$ODIN_PIR" --pirc="$PIRC" -g --target=aarch64-apple-darwin --emit-pir "$ROOT/tests/odin/01_arith_and_bits.odin" -o "$DBG_PIR" 2>"$TMP_DIR/dbg.err" \
    && grep -q "^    loc " "$DBG_PIR" \
    && "$PIRC" --verify-hir "$DBG_PIR" 2>>"$TMP_DIR/dbg.err"; then
    echo "  PASS [debug loc directives]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [debug loc directives]:"
    cat "$TMP_DIR/dbg.err"
    FAIL=$((FAIL + 1))
fi

# 7. Cross-target PIR -> assembly check (RISC-V 64)
echo "[odin-pir] Cross-target check (riscv64-unknown-linux-gnu)..."
if "$ODIN_PIR" --pirc="$PIRC" --target=riscv64-unknown-linux-gnu -O2 -S "$ROOT/tests/odin/01_arith_and_bits.odin" -o "$TMP_DIR/01_rv64.s" 2>"$TMP_DIR/rv64.err"; then
    echo "  PASS [cross-target riscv64-unknown-linux-gnu]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [cross-target riscv64-unknown-linux-gnu]:"
    cat "$TMP_DIR/rv64.err"
    FAIL=$((FAIL + 1))
fi

echo "[odin-pir] Summary: $PASS passed, $FAIL failed"
if [ "$FAIL" -ne 0 ]; then
    exit 1
fi
