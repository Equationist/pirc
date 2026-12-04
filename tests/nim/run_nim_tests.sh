#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause
#
# Differential test suite for frontends/nim-pir (Nim 2.2 compiler library -> PIR v1.0.0 HIR).
# Verifies every test via:
#   1. Upstream Nim 2.2 reference execution (`nim c --mm:arc`)
#   2. HIR verification (`nim-pir --emit-pir` + `pirc --verify-hir`)
#   3. Native host execution (`-O0` and `-O2`) with byte-for-byte stdout comparison vs upstream Nim
#   4. Native x86_64 macOS execution via Rosetta 2 (`-O2`, if available)
#   5. Debug `loc` directive check (`-g --emit-pir`)
#   6. Cross-target PIR -> assembly lowering sanity (`riscv64-unknown-linux-gnu`)

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PIRC="${PIRC:-$ROOT/build/pirc}"
NIM_PIR="${NIM_PIR:-$ROOT/frontends/nim-pir/bin/nim-pir}"
UPSTREAM_NIM="${UPSTREAM_NIM:-$ROOT/frontends/nim-pir/build/upstream/nim/bin/nim}"
TMP_DIR="$ROOT/frontends/nim-pir/build/test_out"
mkdir -p "$TMP_DIR"

if [ ! -x "$PIRC" ]; then
    echo "FAIL: pirc not found at $PIRC" >&2
    exit 1
fi
if [ ! -x "$NIM_PIR" ]; then
    echo "FAIL: nim-pir not found at $NIM_PIR" >&2
    exit 1
fi
if [ ! -x "$UPSTREAM_NIM" ]; then
    echo "FAIL: upstream nim not found at $UPSTREAM_NIM" >&2
    exit 1
fi

HOST_ARCH="$(uname -m)"
HOST_OS="$(uname -s)"
if [ "$HOST_OS" = "Darwin" ]; then
    if [ "$HOST_ARCH" = "arm64" ]; then
        HOST_TRIPLE="aarch64-apple-darwin"
    else
        HOST_TRIPLE="x86_64-apple-darwin"
    fi
else
    if [ "$HOST_ARCH" = "aarch64" ]; then
        HOST_TRIPLE="aarch64-unknown-linux-gnu"
    else
        HOST_TRIPLE="x86_64-unknown-linux-gnu"
    fi
fi

PASS=0
FAIL=0

run_one() {
    local src="$1"
    local name
    name="$(basename "$src" .nim)"
    local ref_bin="$TMP_DIR/${name}_ref"
    local ref_out="$TMP_DIR/${name}_ref.out"
    local pir="$TMP_DIR/${name}.pir"
    local bin_o0="$TMP_DIR/${name}_o0"
    local bin_o2="$TMP_DIR/${name}_o2"
    local bin_x64="$TMP_DIR/${name}_x64"
    local out_o0="$TMP_DIR/${name}_o0.out"
    local out_o2="$TMP_DIR/${name}_o2.out"
    local out_x64="$TMP_DIR/${name}_x64.out"

    # 1. Upstream Nim reference execution
    if ! "$UPSTREAM_NIM" c --mm:arc --hints:off --warnings:off --nimcache:"$TMP_DIR/refcache_${name}" -o:"$ref_bin" "$src" 2>"$TMP_DIR/${name}_ref.err"; then
        echo "  FAIL [$name]: upstream nim reference compile failed:"
        cat "$TMP_DIR/${name}_ref.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$ref_bin" >"$ref_out"; then
        echo "  FAIL [$name]: upstream nim reference run failed"
        FAIL=$((FAIL + 1))
        return
    fi

    # 2. Emit PIR & verify HIR
    if ! "$NIM_PIR" --target="$HOST_TRIPLE" --emit-pir "$src" -o "$pir" 2>"$TMP_DIR/${name}_emit.err"; then
        echo "  FAIL [$name]: nim-pir --emit-pir failed:"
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

    # 3. Native -O0 build & differential stdout check
    if ! "$NIM_PIR" --pirc="$PIRC" --target="$HOST_TRIPLE" -O0 "$src" -o "$bin_o0" 2>"$TMP_DIR/${name}_o0.err"; then
        echo "  FAIL [$name]: native -O0 build failed:"
        cat "$TMP_DIR/${name}_o0.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$bin_o0" >"$out_o0"; then
        echo "  FAIL [$name]: native -O0 execution returned non-zero ($?)"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! diff -u "$ref_out" "$out_o0" >"$TMP_DIR/${name}_diff0.txt"; then
        echo "  FAIL [$name]: -O0 stdout differs from upstream nim:"
        cat "$TMP_DIR/${name}_diff0.txt"
        FAIL=$((FAIL + 1))
        return
    fi

    # 4. Native -O2 build & differential stdout check
    if ! "$NIM_PIR" --pirc="$PIRC" --target="$HOST_TRIPLE" -O2 "$src" -o "$bin_o2" 2>"$TMP_DIR/${name}_o2.err"; then
        echo "  FAIL [$name]: native -O2 build failed:"
        cat "$TMP_DIR/${name}_o2.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$bin_o2" >"$out_o2"; then
        echo "  FAIL [$name]: native -O2 execution returned non-zero ($?)"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! diff -u "$ref_out" "$out_o2" >"$TMP_DIR/${name}_diff2.txt"; then
        echo "  FAIL [$name]: -O2 stdout differs from upstream nim:"
        cat "$TMP_DIR/${name}_diff2.txt"
        FAIL=$((FAIL + 1))
        return
    fi

    # 5. Native x86_64 (-O2 via Rosetta 2 on Apple Silicon)
    if [ "$HOST_TRIPLE" = "aarch64-apple-darwin" ] && arch -x86_64 /usr/bin/true 2>/dev/null; then
        if ! "$NIM_PIR" --pirc="$PIRC" --target=x86_64-apple-darwin -O2 "$src" -o "$bin_x64" 2>"$TMP_DIR/${name}_x64.err"; then
            echo "  FAIL [$name]: x86_64 -O2 build failed:"
            cat "$TMP_DIR/${name}_x64.err"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! arch -x86_64 "$bin_x64" >"$out_x64"; then
            echo "  FAIL [$name]: x86_64 -O2 execution returned non-zero ($?)"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! diff -u "$ref_out" "$out_x64" >"$TMP_DIR/${name}_diffx64.txt"; then
            echo "  FAIL [$name]: x86_64 -O2 stdout differs from upstream nim:"
            cat "$TMP_DIR/${name}_diffx64.txt"
            FAIL=$((FAIL + 1))
            return
        fi
    fi

    echo "  PASS [$name]"
    PASS=$((PASS + 1))
}

echo "[nim-pir] Running Nim 2.2 -> PIR v1.0.0 differential test suite..."
for f in "$ROOT"/tests/nim/t[0-9][0-9]_*.nim; do
    run_one "$f"
done

# 6. Debug loc directives check
echo "[nim-pir] Debug loc directives check..."
DBG_PIR="$TMP_DIR/01_debug.pir"
if "$NIM_PIR" -g --target="$HOST_TRIPLE" --emit-pir "$ROOT/tests/nim/t01_arith_and_bits.nim" -o "$DBG_PIR" \
    && grep -q "^    loc 1," "$DBG_PIR" \
    && "$PIRC" --verify-hir "$DBG_PIR"; then
    echo "  PASS [debug loc directives]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [debug loc directives]"
    FAIL=$((FAIL + 1))
fi

# 7. Cross-target PIR -> assembly check (RISC-V 64)
echo "[nim-pir] Cross-target riscv64-unknown-linux-gnu assembly check..."
RV_ASM="$TMP_DIR/04_rv64.s"
if "$NIM_PIR" --pirc="$PIRC" --target=riscv64-unknown-linux-gnu -O2 -S "$ROOT/tests/nim/t04_procs_var_and_recursion.nim" -o "$RV_ASM" \
    && [ -s "$RV_ASM" ]; then
    echo "  PASS [riscv64-unknown-linux-gnu -S]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [riscv64-unknown-linux-gnu -S]"
    FAIL=$((FAIL + 1))
fi

echo "[nim-pir] Summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
