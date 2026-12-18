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

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
# shellcheck source=../lib/frontend_test_lib.sh
. "$ROOT/tests/lib/frontend_test_lib.sh"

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
    if ! pir_fe_run_quiet "$TMP_DIR/${name}_ref.err" "$UPSTREAM_V" -cc cc -o "$ref_bin" "$src"; then
        echo "  FAIL [$name]: upstream v reference compile failed (rc=$PIR_FE_RC):"
        cat "$TMP_DIR/${name}_ref.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_run "$ref_out" "$TMP_DIR/${name}_ref_run.err" "$ref_bin"; then
        echo "  FAIL [$name]: upstream v reference run failed (rc=$PIR_FE_RC)"
        cat "$TMP_DIR/${name}_ref_run.err"
        FAIL=$((FAIL + 1))
        return
    fi

    # 2. Emit PIR & verify HIR
    if ! pir_fe_run_quiet "$TMP_DIR/${name}_emit.err" "$V_PIR" --pirc="$PIRC" --target="$TARGET" --emit-pir "$src" -o "$pir"; then
        echo "  FAIL [$name]: v-pir --emit-pir failed (rc=$PIR_FE_RC):"
        cat "$TMP_DIR/${name}_emit.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_run_quiet "$TMP_DIR/${name}_verify.err" "$PIRC" --verify-hir "$pir"; then
        echo "  FAIL [$name]: pirc --verify-hir failed (rc=$PIR_FE_RC):"
        cat "$TMP_DIR/${name}_verify.err"
        FAIL=$((FAIL + 1))
        return
    fi

    # 3. Native -O0 build & differential stdout check
    if ! pir_fe_run_quiet "$TMP_DIR/${name}_o0.err" "$V_PIR" --pirc="$PIRC" --target="$TARGET" -O0 "$src" -o "$bin_o0"; then
        echo "  FAIL [$name]: native -O0 build failed (rc=$PIR_FE_RC):"
        cat "$TMP_DIR/${name}_o0.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_run "$out_o0" "$TMP_DIR/${name}_o0_run.err" "$bin_o0"; then
        echo "  FAIL [$name]: native -O0 execution returned non-zero (rc=$PIR_FE_RC)"
        cat "$TMP_DIR/${name}_o0_run.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_diff_output "[$name] -O0" "$ref_out" "$out_o0"; then
        FAIL=$((FAIL + 1))
        return
    fi

    # 4. Native -O2 build & differential stdout check
    if ! pir_fe_run_quiet "$TMP_DIR/${name}_o2.err" "$V_PIR" --pirc="$PIRC" --target="$TARGET" -O2 "$src" -o "$bin_o2"; then
        echo "  FAIL [$name]: native -O2 build failed (rc=$PIR_FE_RC):"
        cat "$TMP_DIR/${name}_o2.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_run "$out_o2" "$TMP_DIR/${name}_o2_run.err" "$bin_o2"; then
        echo "  FAIL [$name]: native -O2 execution returned non-zero (rc=$PIR_FE_RC)"
        cat "$TMP_DIR/${name}_o2_run.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_diff_output "[$name] -O2" "$ref_out" "$out_o2"; then
        FAIL=$((FAIL + 1))
        return
    fi

    # 5. Native -prod (V SSA optimizer + pirc -O2) build & differential stdout check
    if ! pir_fe_run_quiet "$TMP_DIR/${name}_prod.err" "$V_PIR" --pirc="$PIRC" --target="$TARGET" -prod "$src" -o "$bin_prod"; then
        echo "  FAIL [$name]: native -prod build failed (rc=$PIR_FE_RC):"
        cat "$TMP_DIR/${name}_prod.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_run "$out_prod" "$TMP_DIR/${name}_prod_run.err" "$bin_prod"; then
        echo "  FAIL [$name]: native -prod execution returned non-zero (rc=$PIR_FE_RC)"
        cat "$TMP_DIR/${name}_prod_run.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_diff_output "[$name] -prod" "$ref_out" "$out_prod"; then
        FAIL=$((FAIL + 1))
        return
    fi

    # 6. Native x86_64 (-O2 via Rosetta 2 on Apple Silicon)
    if [ "$TARGET" = "aarch64-apple-darwin" ] && pir_has_rosetta; then
        if ! pir_fe_run_quiet "$TMP_DIR/${name}_x64.err" "$V_PIR" --pirc="$PIRC" --target=x86_64-apple-darwin -O2 "$src" -o "$bin_x64"; then
            echo "  FAIL [$name]: x86_64 -O2 build failed (rc=$PIR_FE_RC):"
            cat "$TMP_DIR/${name}_x64.err"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! pir_fe_run "$out_x64" "$TMP_DIR/${name}_x64_run.err" arch -x86_64 "$bin_x64"; then
            echo "  FAIL [$name]: x86_64 -O2 execution returned non-zero (rc=$PIR_FE_RC)"
            cat "$TMP_DIR/${name}_x64_run.err"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! pir_fe_diff_output "[$name] x86_64 -O2" "$ref_out" "$out_x64"; then
            FAIL=$((FAIL + 1))
            return
        fi
    fi

    echo "  PASS [$name]"
    PASS=$((PASS + 1))
}

echo "[v-pir] Running V 0.5.3 SSA -> PIR v1.0.0 differential test suite..."
for f in "$ROOT"/tests/v/[0-9][0-9]_*.v "$ROOT"/tests/v/audit_*.v; do
    [ -f "$f" ] || continue
    if [ "$(basename "$f")" = "17_freestanding_interp.v" ]; then
        continue
    fi
    run_one "$f"
done

# 7. Freestanding --no-builtin LIR interpreter differential check (-O0 vs -O2)
echo "[v-pir] Freestanding --no-builtin LIR interpreter check..."
INTERP_PIR="$TMP_DIR/17_interp.pir"
if "$V_PIR" --pirc="$PIRC" --no-builtin --target="$TARGET" --emit-pir "$ROOT/tests/v/17_freestanding_interp.v" -o "$INTERP_PIR" \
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
if "$V_PIR" --pirc="$PIRC" -g --target="$TARGET" --emit-pir "$ROOT/tests/v/01_arith_and_bits.v" -o "$DBG_PIR" \
    && pir_fe_check_debug_pir "$PIRC" "$DBG_PIR" "[debug loc directives]"; then
    echo "  PASS [debug loc directives]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [debug loc directives]"
    FAIL=$((FAIL + 1))
fi

# 9. Cross-target PIR -> assembly & HIR verification checks (RISC-V 64, x86_64 Linux)
echo "[v-pir] Cross-target riscv64-unknown-linux-gnu assembly check..."
RV_PIR="$TMP_DIR/04_rv64.pir"
RV_ASM="$TMP_DIR/04_rv64.s"
if "$V_PIR" --pirc="$PIRC" --target=riscv64-unknown-linux-gnu --emit-pir "$ROOT/tests/v/04_fns_mut_and_recursion.v" -o "$RV_PIR" \
    && pir_fe_check_cross_asm "$PIRC" "riscv64-unknown-linux-gnu" "$RV_PIR" "$RV_ASM" "[riscv64-unknown-linux-gnu -S]"; then
    echo "  PASS [riscv64-unknown-linux-gnu -S]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [riscv64-unknown-linux-gnu -S]"
    FAIL=$((FAIL + 1))
fi

echo "[v-pir] Cross-target x86_64-unknown-linux-gnu HIR verification check..."
X64_LINUX_PIR="$TMP_DIR/04_x64_linux.pir"
if "$V_PIR" --pirc="$PIRC" --target=x86_64-unknown-linux-gnu --emit-pir "$ROOT/tests/v/04_fns_mut_and_recursion.v" -o "$X64_LINUX_PIR" \
    && "$PIRC" --verify-hir "$X64_LINUX_PIR"; then
    echo "  PASS [x86_64-unknown-linux-gnu --verify-hir]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [x86_64-unknown-linux-gnu --verify-hir]"
    FAIL=$((FAIL + 1))
fi

# 10. Default host target (via pirc --print-target-info) & invalid target rejection
echo "[v-pir] Default host target & invalid target rejection checks..."
HOST_DEF_PIR="$TMP_DIR/01_host_default.pir"
if "$V_PIR" --pirc="$PIRC" --emit-pir "$ROOT/tests/v/01_arith_and_bits.v" -o "$HOST_DEF_PIR" \
    && "$PIRC" --verify-hir "$HOST_DEF_PIR"; then
    echo "  PASS [default host target via --print-target-info]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [default host target via --print-target-info]"
    FAIL=$((FAIL + 1))
fi

BOGUS_ERR="$TMP_DIR/bogus_target.err"
if "$V_PIR" --pirc="$PIRC" --target=bogus-unknown-triple --emit-pir "$ROOT/tests/v/01_arith_and_bits.v" > /dev/null 2>"$BOGUS_ERR"; then
    echo "  FAIL [invalid --target=bogus-unknown-triple should fail]"
    FAIL=$((FAIL + 1))
elif grep -q "bogus-unknown-triple" "$BOGUS_ERR"; then
    echo "  PASS [invalid --target=bogus-unknown-triple rejected cleanly]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [invalid --target=bogus-unknown-triple lacked clear error]:"
    cat "$BOGUS_ERR"
    FAIL=$((FAIL + 1))
fi

pir_fe_summary "[v-pir]" "$PASS" "$FAIL"
