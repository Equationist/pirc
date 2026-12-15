#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# End-to-end test suite for frontends/zig-pir (Zig AIR -> PIR v0.3.0 HIR).
# Verifies every test via:
#   1. HIR verification (`pirc --verify-hir`)
#   2. LIR interpreter differential check (`pirc --interp -O0` vs `-O2`, where no libc extern)
#   3. Native ARM64 macOS execution (`-O0` and `-O2`)
#   4. Native x86_64 macOS execution via Rosetta 2 (`-O2`, if available)
#   5. Cross-target PIR -> assembly lowering sanity (`riscv64-unknown-linux-gnu`)

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
# shellcheck source=../lib/host_env.sh
. "$ROOT/tests/lib/host_env.sh"

PIRC="${PIRC:-$ROOT/build/pirc}"
TARGET="${TARGET:-$PIR_HOST_TRIPLE}"
ZIG_PIR="${ZIG_PIR:-$ROOT/frontends/zig-pir/bin/zig-pir}"
TMP_DIR="$ROOT/frontends/zig-pir/build/test_out"
mkdir -p "$TMP_DIR"

if [ ! -x "$PIRC" ]; then
    echo "FAIL: pirc not found at $PIRC" >&2
    exit 1
fi
if [ ! -x "$ZIG_PIR" ]; then
    echo "FAIL: zig-pir not found at $ZIG_PIR" >&2
    exit 1
fi

PASS=0
FAIL=0

run_one() {
    local src="$1"
    local name
    name="$(basename "$src" .zig)"
    local pir="$TMP_DIR/${name}.pir"
    local bin_o0="$TMP_DIR/${name}_arm64_o0"
    local bin_o2="$TMP_DIR/${name}_arm64_o2"
    local bin_x64="$TMP_DIR/${name}_x64_o2"

    # 1. Emit PIR & verify HIR
    if ! "$ZIG_PIR" --target="$TARGET" --emit-pir "$src" -o "$pir"; then
        echo "  FAIL [$name]: zig-pir --emit-pir failed"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$PIRC" --verify-hir "$pir"; then
        echo "  FAIL [$name]: pirc --verify-hir failed"
        FAIL=$((FAIL + 1))
        return
    fi

    # 2. LIR interpreter (-O0 and -O2) for tests without external C callbacks/qsort/libm/varargs
    if [ "$name" != "03_floats_and_math" ] && [ "$name" != "13_c_abi_and_extern" ] && [ "$name" != "16_c_varargs" ]; then
        if ! "$PIRC" --interp -O0 "$pir"; then
            echo "  FAIL [$name]: pirc --interp -O0 failed"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! "$PIRC" --interp -O2 "$pir"; then
            echo "  FAIL [$name]: pirc --interp -O2 failed"
            FAIL=$((FAIL + 1))
            return
        fi
    fi

    # 3. Native host target (-O0 and -O2)
    if ! "$ZIG_PIR" --pirc="$PIRC" --target="$TARGET" -O0 "$src" -o "$bin_o0"; then
        echo "  FAIL [$name]: native $TARGET -O0 build failed"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$bin_o0"; then
        echo "  FAIL [$name]: native $TARGET -O0 execution returned non-zero ($?)"
        FAIL=$((FAIL + 1))
        return
    fi

    if ! "$ZIG_PIR" --pirc="$PIRC" --target="$TARGET" -O2 "$src" -o "$bin_o2"; then
        echo "  FAIL [$name]: native $TARGET -O2 build failed"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$bin_o2"; then
        echo "  FAIL [$name]: native $TARGET -O2 execution returned non-zero ($?)"
        FAIL=$((FAIL + 1))
        return
    fi

    # 4. Native x86_64 (-O2 via Rosetta 2 on Apple Silicon)
    if [ "$TARGET" = "aarch64-apple-darwin" ] && pir_has_rosetta; then
        if ! "$ZIG_PIR" --pirc="$PIRC" --target=x86_64-apple-darwin -O2 "$src" -o "$bin_x64"; then
            echo "  FAIL [$name]: x86_64 -O2 build failed"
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

echo "[zig-pir] Running Zig AIR -> PIR test suite..."
for f in "$ROOT"/tests/zig/[0-9][0-9]_*.zig; do
    run_one "$f"
done

# 5. Debug-mode safety checks & `loc` debug directives test
echo "[zig-pir] Debug-mode safety & loc directives check..."
DBG_PIR="$TMP_DIR/17_debug.pir"
DBG_BIN="$TMP_DIR/17_debug_arm64"
if "$ZIG_PIR" --zig-mode=Debug --target="$TARGET" --emit-pir "$ROOT/tests/zig/17_safety_debug_mode.zig" -o "$DBG_PIR" \
    && grep -q "^    \.loc " "$DBG_PIR" \
    && "$PIRC" --verify-hir "$DBG_PIR" \
    && "$PIRC" --interp -O0 "$DBG_PIR" \
    && "$PIRC" --interp -O2 "$DBG_PIR" \
    && "$ZIG_PIR" --pirc="$PIRC" --zig-mode=Debug --target="$TARGET" -O2 "$ROOT/tests/zig/17_safety_debug_mode.zig" -o "$DBG_BIN" \
    && "$DBG_BIN"; then
    echo "  PASS [zig-mode=Debug safety & loc]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [zig-mode=Debug safety & loc]"
    FAIL=$((FAIL + 1))
fi

# 6. Cross-target PIR -> assembly check (RISC-V 64)
echo "[zig-pir] Cross-target check (riscv64-unknown-linux-gnu)..."
if "$ZIG_PIR" --pirc="$PIRC" --target=riscv64-unknown-linux-gnu -O2 -S "$ROOT/tests/zig/01_arith_and_bits.zig" -o "$TMP_DIR/01_rv64.s"; then
    echo "  PASS [cross-target riscv64-unknown-linux-gnu]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [cross-target riscv64-unknown-linux-gnu]"
    FAIL=$((FAIL + 1))
fi

echo "[zig-pir] Summary: $PASS passed, $FAIL failed"
if [ "$FAIL" -ne 0 ]; then
    exit 1
fi
