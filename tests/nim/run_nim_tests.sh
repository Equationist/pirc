#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Differential test suite for frontends/nim-pir (Nim 2.4 compiler library -> PIR v1.0.0 HIR).
# Verifies every test via:
#   1. Upstream Nim 2.4 reference execution (`nim c --mm:arc`)
#   2. HIR verification (`nim-pir --emit-pir` + `pirc --verify-hir`)
#   3. Native host execution (`-O0` and `-O2`) with byte-for-byte stdout comparison vs upstream Nim
#   4. Native x86_64 macOS execution via Rosetta 2 (`-O2`, if available)
#   5. Debug `loc` directive check (`-g --emit-pir`)
#   6. Cross-target PIR -> assembly lowering sanity (`riscv64-unknown-linux-gnu`)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
# shellcheck source=../lib/frontend_test_lib.sh
. "$ROOT/tests/lib/frontend_test_lib.sh"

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

HOST_TRIPLE="$PIR_HOST_TRIPLE"
HAS_ROSETTA=0
if pir_has_rosetta; then
    HAS_ROSETTA=1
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
    if ! pir_fe_run_quiet "$TMP_DIR/${name}_ref.err" \
            "$UPSTREAM_NIM" c --mm:arc --hints:off --warnings:off \
            --nimcache:"$TMP_DIR/refcache_${name}" -o:"$ref_bin" "$src"; then
        echo "  FAIL [$name]: upstream nim reference compile failed (rc=$PIR_FE_RC):"
        cat "$TMP_DIR/${name}_ref.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_run "$ref_out" "$TMP_DIR/${name}_ref_run.err" "$ref_bin"; then
        echo "  FAIL [$name]: upstream nim reference run failed (rc=$PIR_FE_RC)"
        cat "$TMP_DIR/${name}_ref_run.err"
        FAIL=$((FAIL + 1))
        return
    fi

    # 2. Emit PIR & verify HIR
    if ! pir_fe_run_quiet "$TMP_DIR/${name}_emit.err" \
            "$NIM_PIR" --pirc="$PIRC" --target="$HOST_TRIPLE" --emit-pir "$src" -o "$pir"; then
        echo "  FAIL [$name]: nim-pir --emit-pir failed (rc=$PIR_FE_RC):"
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
    if ! pir_fe_run_quiet "$TMP_DIR/${name}_o0.err" \
            "$NIM_PIR" --pirc="$PIRC" --target="$HOST_TRIPLE" -O0 "$src" -o "$bin_o0"; then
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
    if ! pir_fe_run_quiet "$TMP_DIR/${name}_o2.err" \
            "$NIM_PIR" --pirc="$PIRC" --target="$HOST_TRIPLE" -O2 "$src" -o "$bin_o2"; then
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

    # 5. Native x86_64 (-O2 via Rosetta 2 on Apple Silicon)
    if [ "$HAS_ROSETTA" -eq 1 ]; then
        if ! pir_fe_run_quiet "$TMP_DIR/${name}_x64.err" \
                "$NIM_PIR" --pirc="$PIRC" --target=x86_64-apple-darwin -O2 "$src" -o "$bin_x64"; then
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

echo "[nim-pir] Running Nim 2.4 -> PIR v1.0.0 differential test suite..."
for f in "$ROOT"/tests/nim/t[0-9][0-9]_*.nim; do
    [ -f "$f" ] && run_one "$f"
done
if [ -f "$ROOT/tests/nim/audit_pre_rel_nim.nim" ]; then
    run_one "$ROOT/tests/nim/audit_pre_rel_nim.nim"
fi

# 6. Debug loc directives check
echo "[nim-pir] Debug loc directives check..."
DBG_PIR="$TMP_DIR/01_debug.pir"
if "$NIM_PIR" --pirc="$PIRC" -g --target="$HOST_TRIPLE" --emit-pir "$ROOT/tests/nim/t01_arith_and_bits.nim" -o "$DBG_PIR" \
    && pir_fe_check_debug_pir "$PIRC" "$DBG_PIR" "[debug loc directives]"; then
    echo "  PASS [debug loc directives]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [debug loc directives]"
    FAIL=$((FAIL + 1))
fi

# 7. Cross-target PIR -> verify-hir & assembly checks (Linux x86_64, Windows x86_64 MSVC, RISC-V 64)
for XTARGET in x86_64-unknown-linux-gnu x86_64-pc-windows-msvc; do
    echo "[nim-pir] Cross-target ${XTARGET} HIR verification check..."
    X_PIR="$TMP_DIR/04_${XTARGET}.pir"
    if "$NIM_PIR" --pirc="$PIRC" --target="$XTARGET" --emit-pir "$ROOT/tests/nim/t04_procs_var_and_recursion.nim" -o "$X_PIR" \
        && "$PIRC" --verify-hir "$X_PIR"; then
        echo "  PASS [${XTARGET} --verify-hir]"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [${XTARGET} --verify-hir]"
        FAIL=$((FAIL + 1))
    fi
done

echo "[nim-pir] Cross-target riscv64-unknown-linux-gnu assembly check..."
RV_PIR="$TMP_DIR/04_rv64.pir"
RV_ASM="$TMP_DIR/04_rv64.s"
if "$NIM_PIR" --pirc="$PIRC" --target=riscv64-unknown-linux-gnu --emit-pir "$ROOT/tests/nim/t04_procs_var_and_recursion.nim" -o "$RV_PIR" \
    && pir_fe_check_cross_asm "$PIRC" "riscv64-unknown-linux-gnu" "$RV_PIR" "$RV_ASM" "[riscv64-unknown-linux-gnu -S]"; then
    echo "  PASS [riscv64-unknown-linux-gnu -S]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [riscv64-unknown-linux-gnu -S]"
    FAIL=$((FAIL + 1))
fi

pir_fe_summary "nim-pir" "$PASS" "$FAIL"
