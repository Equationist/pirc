#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# End-to-end test suite for frontends/hare-pir (Hare checked-AST -> PIR v1.0.0 HIR).
# Verifies every test via:
#   1. HIR verification (`pirc --verify-hir`)
#   2. LIR interpreter differential check (`hare-pir --interp -O0` and `-O2`, where no host libc callbacks)
#   3. Native ARM64 macOS execution (`-O0` and `-O2`)
#   4. Native x86_64 macOS execution via Rosetta 2 (`-O2`, if available)
#   5. Multi-module compilation (`-c -t` `.td` typedefs + `HARE_TD_*`)
#   6. Debug `loc` directive check (`-g --emit-pir`)
#   7. Cross-target PIR -> assembly lowering sanity (`riscv64-unknown-linux-gnu`)

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
# shellcheck source=../lib/frontend_test_lib.sh
. "$ROOT/tests/lib/frontend_test_lib.sh"

PIRC="${PIRC:-$ROOT/build/pirc}"
TARGET="${TARGET:-$PIR_HOST_TRIPLE}"
HARE_PIR="${HARE_PIR:-$ROOT/frontends/hare-pir/bin/hare-pir}"
TMP_DIR="$ROOT/frontends/hare-pir/build/test_out"
mkdir -p "$TMP_DIR"

if [ ! -x "$PIRC" ]; then
    echo "FAIL: pirc not found at $PIRC" >&2
    exit 1
fi
if [ ! -x "$HARE_PIR" ]; then
    echo "FAIL: hare-pir not found at $HARE_PIR" >&2
    exit 1
fi

PASS=0
FAIL=0

run_one() {
    local src="$1"
    local name
    name="$(basename "$src" .ha)"
    local pir="$TMP_DIR/${name}.pir"
    local bin_o0="$TMP_DIR/${name}_arm64_o0"
    local bin_o2="$TMP_DIR/${name}_arm64_o2"
    local bin_x64="$TMP_DIR/${name}_x64_o2"

    local extra_flags=()
    if [ "$name" = "12_init_fini_and_defines" ]; then
        extra_flags+=(-D "MAGIC_NUM:int=42")
    fi

    # 1. Emit PIR & verify HIR
    if ! pir_fe_run_quiet "$TMP_DIR/${name}_emit.err" "$HARE_PIR" --target="$TARGET" ${extra_flags[@]+"${extra_flags[@]}"} --emit-pir "$src" -o "$pir"; then
        echo "  FAIL [$name]: hare-pir --emit-pir failed (rc=$PIR_FE_RC):"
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

    # 2. LIR interpreter (-O0 and -O2) for tests without host libc qsort/snprintf
    if [ "$name" != "13_c_ffi_and_abi" ]; then
        if ! pir_fe_run_quiet "$TMP_DIR/${name}_interp0.err" "$HARE_PIR" --pirc="$PIRC" ${extra_flags[@]+"${extra_flags[@]}"} --interp -O0 "$src"; then
            echo "  FAIL [$name]: hare-pir --interp -O0 failed (rc=$PIR_FE_RC):"
            cat "$TMP_DIR/${name}_interp0.err"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! pir_fe_run_quiet "$TMP_DIR/${name}_interp2.err" "$HARE_PIR" --pirc="$PIRC" ${extra_flags[@]+"${extra_flags[@]}"} --interp -O2 "$src"; then
            echo "  FAIL [$name]: hare-pir --interp -O2 failed (rc=$PIR_FE_RC):"
            cat "$TMP_DIR/${name}_interp2.err"
            FAIL=$((FAIL + 1))
            return
        fi
    fi

    # 3. Native host target (-O0 and -O2)
    if ! pir_fe_run_quiet "$TMP_DIR/${name}_o0.err" "$HARE_PIR" --pirc="$PIRC" --target="$TARGET" ${extra_flags[@]+"${extra_flags[@]}"} -O0 "$src" -o "$bin_o0"; then
        echo "  FAIL [$name]: native $TARGET -O0 build failed (rc=$PIR_FE_RC):"
        cat "$TMP_DIR/${name}_o0.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_run "$TMP_DIR/${name}_o0.out" "$TMP_DIR/${name}_o0.run.err" "$bin_o0"; then
        echo "  FAIL [$name]: native $TARGET -O0 execution returned non-zero ($PIR_FE_RC)"
        cat "$TMP_DIR/${name}_o0.run.err"
        FAIL=$((FAIL + 1))
        return
    fi

    if ! pir_fe_run_quiet "$TMP_DIR/${name}_o2.err" "$HARE_PIR" --pirc="$PIRC" --target="$TARGET" ${extra_flags[@]+"${extra_flags[@]}"} -O2 "$src" -o "$bin_o2"; then
        echo "  FAIL [$name]: native $TARGET -O2 build failed (rc=$PIR_FE_RC):"
        cat "$TMP_DIR/${name}_o2.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_run "$TMP_DIR/${name}_o2.out" "$TMP_DIR/${name}_o2.run.err" "$bin_o2"; then
        echo "  FAIL [$name]: native $TARGET -O2 execution returned non-zero ($PIR_FE_RC)"
        cat "$TMP_DIR/${name}_o2.run.err"
        FAIL=$((FAIL + 1))
        return
    fi

    # 4. Native x86_64 (-O2 via Rosetta 2 on Apple Silicon)
    if [ "$TARGET" = "aarch64-apple-darwin" ] && pir_has_rosetta; then
        if ! pir_fe_run_quiet "$TMP_DIR/${name}_x64.err" "$HARE_PIR" --pirc="$PIRC" --target=x86_64-apple-darwin ${extra_flags[@]+"${extra_flags[@]}"} -O2 "$src" -o "$bin_x64"; then
            echo "  FAIL [$name]: x86_64 -O2 build failed (rc=$PIR_FE_RC):"
            cat "$TMP_DIR/${name}_x64.err"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! pir_fe_run "$TMP_DIR/${name}_x64.out" "$TMP_DIR/${name}_x64.run.err" arch -x86_64 "$bin_x64"; then
            echo "  FAIL [$name]: x86_64 -O2 execution returned non-zero ($PIR_FE_RC)"
            cat "$TMP_DIR/${name}_x64.run.err"
            FAIL=$((FAIL + 1))
            return
        fi
    fi

    echo "  PASS [$name]"
    PASS=$((PASS + 1))
}

echo "[hare-pir] Running Hare checked-AST -> PIR v1.0.0 test suite..."
for f in "$ROOT"/tests/hare/[0-9][0-9]_*.ha; do
    base="$(basename "$f" .ha)"
    if [ "$base" = "14_multi_module" ]; then
        continue
    fi
    run_one "$f"
done

# 5. Multi-module test (typedef .td emission + cross-module linking)
echo "[hare-pir] Multi-module check (m_helper.ha + 14_multi_module.ha)..."
MOD_TD="$TMP_DIR/m_helper.td"
MOD_O="$TMP_DIR/m_helper_arm64.o"
MOD_BIN="$TMP_DIR/14_multi_module_arm64"
if "$HARE_PIR" --pirc="$PIRC" --target="$TARGET" -N m_helper -t "$MOD_TD" -O2 -c "$ROOT/tests/hare/m_helper.ha" -o "$MOD_O" \
    && HARE_TD_m_helper="$MOD_TD" "$HARE_PIR" --pirc="$PIRC" --target="$TARGET" -O2 "$ROOT/tests/hare/14_multi_module.ha" "$MOD_O" -o "$MOD_BIN" \
    && "$MOD_BIN"; then
    echo "  PASS [14_multi_module]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [14_multi_module]"
    FAIL=$((FAIL + 1))
fi

# 6. Debug loc directives check
echo "[hare-pir] Debug loc directives check..."
DBG_PIR="$TMP_DIR/01_debug.pir"
if "$HARE_PIR" -g --target="$TARGET" --emit-pir "$ROOT/tests/hare/01_arith_and_bits.ha" -o "$DBG_PIR" \
    && pir_fe_check_debug_pir "$PIRC" "$DBG_PIR" "debug loc directives"; then
    echo "  PASS [debug loc directives]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [debug loc directives]"
    FAIL=$((FAIL + 1))
fi

# 7. Cross-target PIR -> assembly check (RISC-V 64)
echo "[hare-pir] Cross-target check (riscv64-unknown-linux-gnu)..."
if "$HARE_PIR" --pirc="$PIRC" --target=riscv64-unknown-linux-gnu -O2 -S "$ROOT/tests/hare/01_arith_and_bits.ha" -o "$TMP_DIR/01_rv64.s"; then
    echo "  PASS [cross-target riscv64-unknown-linux-gnu]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [cross-target riscv64-unknown-linux-gnu]"
    FAIL=$((FAIL + 1))
fi

# 8. CLI validation: empty -D "" must be rejected cleanly with EXIT_USER (1), not fmemopen crash (255)
echo "[hare-pir] CLI validation check (-D \"\")..."
pir_fe_run_quiet "$TMP_DIR/empty_def.err" "$HARE_PIR" -D "" --emit-pir "$ROOT/tests/hare/01_arith_and_bits.ha" || true
if [ "$PIR_FE_RC" -eq 1 ]; then
    echo "  PASS [cli empty -D rejected cleanly]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [cli empty -D]: expected exit 1, got $PIR_FE_RC"
    cat "$TMP_DIR/empty_def.err"
    FAIL=$((FAIL + 1))
fi

pir_fe_summary "hare-pir" "$PASS" "$FAIL"
