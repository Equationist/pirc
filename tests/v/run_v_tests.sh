#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Differential test suite for frontends/v-pir (V 0.5.3 SSA -> PIR v1.0.0 HIR).
# Verifies every test via:
#   1. Upstream V 0.5.3 reference execution (`v -cc cc`)
#   2. HIR verification (`v-pir --emit-pir` + `pirc --verify-hir`)
#   3. Native host execution (`-O0` and `-O2`) with byte-for-byte stdout comparison vs upstream V
#   4. Native host `-prod` (upstream V SSA optimizer + `pirc -O2`) stdout check
#   5. Native x86_64 macOS execution via Rosetta 2 (`-O2`, if available)
#   6. Freestanding `--no-builtin` LIR interpreter differential check (`pirc --interp -O0` vs `-O2`)
#   7. Debug `loc` directive check (`-g --emit-pir`)
#   8. Cross-target PIR -> assembly lowering sanity (`riscv64-unknown-linux-gnu`)

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
# shellcheck source=../lib/host_env.sh
. "$ROOT/tests/lib/host_env.sh"

PIRC="${PIRC:-$ROOT/build/pirc}"
TARGET="${TARGET:-$PIR_HOST_TRIPLE}"
V_PIR="${V_PIR:-$ROOT/frontends/v-pir/bin/v-pir}"
UPSTREAM_V="${UPSTREAM_V:-$ROOT/frontends/v-pir/build/upstream/v/v}"
TMP_DIR="$ROOT/frontends/v-pir/build/test_out"
mkdir -p "$TMP_DIR"

if [ ! -x "$PIRC" ]; then
    echo "FAIL: pirc not found at $PIRC" >&2
    exit 1
fi
if [ ! -x "$V_PIR" ]; then
    echo "FAIL: v-pir not found at $V_PIR" >&2
    exit 1
fi
if [ ! -x "$UPSTREAM_V" ]; then
    echo "FAIL: upstream v not found at $UPSTREAM_V" >&2
    exit 1
fi

PASS=0
FAIL=0

run_one() {
    local src="$1"
    local name
    name="$(basename "$src" .v)"
    local ref_bin="$TMP_DIR/${name}_ref"
    local ref_out="$TMP_DIR/${name}_ref.out"
    local pir="$TMP_DIR/${name}.pir"
    local bin_o0="$TMP_DIR/${name}_o0"
    local bin_o2="$TMP_DIR/${name}_o2"
    local bin_prod="$TMP_DIR/${name}_prod"
    local bin_x64="$TMP_DIR/${name}_x64"
    local out_o0="$TMP_DIR/${name}_o0.out"
    local out_o2="$TMP_DIR/${name}_o2.out"
    local out_prod="$TMP_DIR/${name}_prod.out"
    local out_x64="$TMP_DIR/${name}_x64.out"

    # 1. Upstream V reference execution
    if ! "$UPSTREAM_V" -cc cc -o "$ref_bin" "$src" 2>"$TMP_DIR/${name}_ref.err"; then
        echo "  FAIL [$name]: upstream v reference compile failed:"
        cat "$TMP_DIR/${name}_ref.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$ref_bin" >"$ref_out"; then
        echo "  FAIL [$name]: upstream v reference run failed"
        FAIL=$((FAIL + 1))
        return
    fi

    # 2. Emit PIR & verify HIR
    if ! "$V_PIR" --target="$TARGET" --emit-pir "$src" -o "$pir" 2>"$TMP_DIR/${name}_emit.err"; then
        echo "  FAIL [$name]: v-pir --emit-pir failed:"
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
    if ! "$V_PIR" --pirc="$PIRC" --target="$TARGET" -O0 "$src" -o "$bin_o0" 2>"$TMP_DIR/${name}_o0.err"; then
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
        echo "  FAIL [$name]: -O0 stdout differs from upstream v:"
        cat "$TMP_DIR/${name}_diff0.txt"
        FAIL=$((FAIL + 1))
        return
    fi

    # 4. Native -O2 build & differential stdout check
    if ! "$V_PIR" --pirc="$PIRC" --target="$TARGET" -O2 "$src" -o "$bin_o2" 2>"$TMP_DIR/${name}_o2.err"; then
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
        echo "  FAIL [$name]: -O2 stdout differs from upstream v:"
        cat "$TMP_DIR/${name}_diff2.txt"
        FAIL=$((FAIL + 1))
        return
    fi

    # 5. Native -prod (V SSA optimizer + pirc -O2) build & differential stdout check
    if ! "$V_PIR" --pirc="$PIRC" --target="$TARGET" -prod "$src" -o "$bin_prod" 2>"$TMP_DIR/${name}_prod.err"; then
        echo "  FAIL [$name]: native -prod build failed:"
        cat "$TMP_DIR/${name}_prod.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$bin_prod" >"$out_prod"; then
        echo "  FAIL [$name]: native -prod execution returned non-zero ($?)"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! diff -u "$ref_out" "$out_prod" >"$TMP_DIR/${name}_diffprod.txt"; then
        echo "  FAIL [$name]: -prod stdout differs from upstream v:"
        cat "$TMP_DIR/${name}_diffprod.txt"
        FAIL=$((FAIL + 1))
        return
    fi

    # 6. Native x86_64 (-O2 via Rosetta 2 on Apple Silicon)
    if [ "$TARGET" = "aarch64-apple-darwin" ] && pir_has_rosetta; then
        if ! "$V_PIR" --pirc="$PIRC" --target=x86_64-apple-darwin -O2 "$src" -o "$bin_x64" 2>"$TMP_DIR/${name}_x64.err"; then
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
            echo "  FAIL [$name]: x86_64 -O2 stdout differs from upstream v:"
            cat "$TMP_DIR/${name}_diffx64.txt"
            FAIL=$((FAIL + 1))
            return
        fi
    fi

    echo "  PASS [$name]"
    PASS=$((PASS + 1))
}

echo "[v-pir] Running V 0.5.3 SSA -> PIR v1.0.0 differential test suite..."
for f in "$ROOT"/tests/v/[0-9][0-9]_*.v; do
    if [ "$(basename "$f")" = "17_freestanding_interp.v" ]; then
        continue
    fi
    run_one "$f"
done

# 7. Freestanding --no-builtin LIR interpreter differential check (-O0 vs -O2)
echo "[v-pir] Freestanding --no-builtin LIR interpreter check..."
INTERP_PIR="$TMP_DIR/17_interp.pir"
if "$V_PIR" --no-builtin --target="$TARGET" --emit-pir "$ROOT/tests/v/17_freestanding_interp.v" -o "$INTERP_PIR" \
    && "$PIRC" --verify-hir "$INTERP_PIR" \
    && "$PIRC" --interp -O0 "$INTERP_PIR" \
    && "$PIRC" --interp -O2 "$INTERP_PIR"; then
    echo "  PASS [17_freestanding_interp --interp -O0/-O2]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [17_freestanding_interp --interp -O0/-O2]"
    FAIL=$((FAIL + 1))
fi

# 8. Debug loc directives check
echo "[v-pir] Debug loc directives check..."
DBG_PIR="$TMP_DIR/01_debug.pir"
if "$V_PIR" -g --target="$TARGET" --emit-pir "$ROOT/tests/v/01_arith_and_bits.v" -o "$DBG_PIR" \
    && grep -q "^    \.loc " "$DBG_PIR" \
    && "$PIRC" --verify-hir "$DBG_PIR"; then
    echo "  PASS [debug loc directives]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [debug loc directives]"
    FAIL=$((FAIL + 1))
fi

# 9. Cross-target PIR -> assembly check (RISC-V 64)
echo "[v-pir] Cross-target riscv64-unknown-linux-gnu assembly check..."
RV_ASM="$TMP_DIR/04_rv64.s"
if "$V_PIR" --pirc="$PIRC" --target=riscv64-unknown-linux-gnu -O2 -S "$ROOT/tests/v/04_fns_mut_and_recursion.v" -o "$RV_ASM" \
    && [ -s "$RV_ASM" ]; then
    echo "  PASS [riscv64-unknown-linux-gnu -S]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [riscv64-unknown-linux-gnu -S]"
    FAIL=$((FAIL + 1))
fi

echo "[v-pir] Summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
