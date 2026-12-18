#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# End-to-end test suite for frontends/zig-pir (Zig AIR -> PIR v1.0.0 HIR).
# Verifies every test via:
#   1. HIR verification (`pirc --verify-hir`)
#   2. LIR interpreter differential check (`pirc --interp -O0` vs `-O2`, where no libc extern)
#   3. Native host execution (`-O0` and `-O2`)
#   4. Native x86_64 execution via Rosetta 2 (`-O2`, if available on Apple Silicon)
#   5. Debug-mode safety checks & `.file`/`.loc` directives
#   6. PIR-level structural regression checks (`tailcall`, `[volatile]`, `: @Sig`, packed C ABI)
#   7. Cross-target `extern "c"` & assembly lowering checks (Linux x86_64, FreeBSD ARM64, Windows x86_64, RISC-V 64)

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
# shellcheck source=../lib/frontend_test_lib.sh
. "$ROOT/tests/lib/frontend_test_lib.sh"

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
    local bin_o0="$TMP_DIR/${name}_host_o0"
    local bin_o2="$TMP_DIR/${name}_host_o2"
    local bin_x64="$TMP_DIR/${name}_x64_o2"
    local out_f="$TMP_DIR/${name}.out"
    local err_f="$TMP_DIR/${name}.err"

    # 1. Emit PIR & verify HIR
    if ! "$ZIG_PIR" --pirc="$PIRC" --target="$TARGET" --emit-pir "$src" -o "$pir"; then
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
    if [ "$name" != "03_floats_and_math" ] && [ "$name" != "13_c_abi_and_extern" ] && [ "$name" != "16_c_varargs" ] && [ "$name" != "20_cabi_float_mod_and_extern" ]; then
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
    if ! pir_fe_run "$out_f" "$err_f" "$bin_o0"; then
        echo "  FAIL [$name]: native $TARGET -O0 execution returned non-zero ($PIR_FE_RC)"
        FAIL=$((FAIL + 1))
        return
    fi

    if ! "$ZIG_PIR" --pirc="$PIRC" --target="$TARGET" -O2 "$src" -o "$bin_o2"; then
        echo "  FAIL [$name]: native $TARGET -O2 build failed"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_run "$out_f" "$err_f" "$bin_o2"; then
        echo "  FAIL [$name]: native $TARGET -O2 execution returned non-zero ($PIR_FE_RC)"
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
        if ! pir_fe_run "$out_f" "$err_f" arch -x86_64 "$bin_x64"; then
            echo "  FAIL [$name]: x86_64 -O2 execution returned non-zero ($PIR_FE_RC)"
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

# 5. Debug-mode safety checks & `.file`/`.loc` debug directives test
echo "[zig-pir] Debug-mode safety & loc directives check..."
DBG_PIR="$TMP_DIR/17_debug.pir"
DBG_BIN="$TMP_DIR/17_debug_host"
if "$ZIG_PIR" --pirc="$PIRC" --zig-mode=Debug --target="$TARGET" --emit-pir "$ROOT/tests/zig/17_safety_debug_mode.zig" -o "$DBG_PIR" \
    && pir_fe_check_debug_pir "$PIRC" "$DBG_PIR" "zig-mode=Debug" \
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

# 6. PIR structural regression assertions (tailcall, volatile mem ops, packed C ABI, alternate extern sig)
echo "[zig-pir] PIR structural regression checks..."
REG19_PIR="$TMP_DIR/19_core_semantics_regressions.pir"
REG20_PIR="$TMP_DIR/20_cabi_float_mod_and_extern.pir"
if grep -q "    tailcall @" "$REG19_PIR" \
    && grep -q "    tailcall_indirect @" "$REG19_PIR" \
    && grep -q "    memcpy .* \[volatile\]" "$REG19_PIR" \
    && grep -q "    memmove .* \[volatile\]" "$REG19_PIR" \
    && grep -q "    memset .* \[volatile\]" "$REG19_PIR" \
    && grep -q "    store\.i32 .* \[volatile\]" "$REG19_PIR" \
    && grep -q '\.proc export @cPackedU32 (%p0: i32 zeroext) : i32, cc "c", zeroext' "$REG19_PIR" \
    && grep -q '\.proc export @cPackedI16 (%p0: i16 signext, %p1: i16 signext) : i16, cc "c", signext' "$REG19_PIR" \
    && grep -q 'call @memcmp : @S_' "$REG20_PIR" \
    && grep -q 'call @dual_target : @S_' "$REG20_PIR"; then
    echo "  PASS [PIR structural checks: tailcall, volatile, packed C ABI, extern : @Sig]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [PIR structural checks: tailcall, volatile, packed C ABI, extern : @Sig]"
    FAIL=$((FAIL + 1))
fi

# 7. Cross-target checks: RISC-V 64 + Linux/FreeBSD/Windows extern "c"
echo "[zig-pir] Cross-target checks..."
RV64_PIR="$TMP_DIR/01_rv64.pir"
if "$ZIG_PIR" --pirc="$PIRC" --target=riscv64-unknown-linux-gnu --emit-pir "$ROOT/tests/zig/01_arith_and_bits.zig" -o "$RV64_PIR" \
    && pir_fe_check_cross_asm "$PIRC" "riscv64-unknown-linux-gnu" "$RV64_PIR" "$TMP_DIR/01_rv64.s" "cross riscv64"; then
    echo "  PASS [cross-target riscv64-unknown-linux-gnu]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [cross-target riscv64-unknown-linux-gnu]"
    FAIL=$((FAIL + 1))
fi

LINUX_CABI_PIR="$TMP_DIR/13_linux_x64.pir"
if "$ZIG_PIR" --pirc="$PIRC" --target=x86_64-unknown-linux-gnu --emit-pir "$ROOT/tests/zig/13_c_abi_and_extern.zig" -o "$LINUX_CABI_PIR" \
    && pir_fe_check_cross_asm "$PIRC" "x86_64-unknown-linux-gnu" "$LINUX_CABI_PIR" "$TMP_DIR/13_linux_x64.s" "cross linux x86_64 extern c"; then
    echo "  PASS [cross-target x86_64-unknown-linux-gnu extern \"c\"]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [cross-target x86_64-unknown-linux-gnu extern \"c\"]"
    FAIL=$((FAIL + 1))
fi

LINUX_REG20_PIR="$TMP_DIR/20_linux_x64.pir"
if "$ZIG_PIR" --pirc="$PIRC" --target=x86_64-unknown-linux-gnu --emit-pir "$ROOT/tests/zig/20_cabi_float_mod_and_extern.zig" -o "$LINUX_REG20_PIR" \
    && pir_fe_check_cross_asm "$PIRC" "x86_64-unknown-linux-gnu" "$LINUX_REG20_PIR" "$TMP_DIR/20_linux_x64.s" "cross linux x86_64 reg20"; then
    echo "  PASS [cross-target x86_64-unknown-linux-gnu reg20]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [cross-target x86_64-unknown-linux-gnu reg20]"
    FAIL=$((FAIL + 1))
fi

FBSD_CABI_PIR="$TMP_DIR/13_freebsd_arm64.pir"
if "$ZIG_PIR" --pirc="$PIRC" --target=aarch64-unknown-freebsd --emit-pir "$ROOT/tests/zig/13_c_abi_and_extern.zig" -o "$FBSD_CABI_PIR" \
    && "$PIRC" --verify-hir "$FBSD_CABI_PIR"; then
    echo "  PASS [cross-target aarch64-unknown-freebsd extern \"c\"]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [cross-target aarch64-unknown-freebsd extern \"c\"]"
    FAIL=$((FAIL + 1))
fi

WIN_CABI_PIR="$TMP_DIR/13_windows_x64.pir"
if "$ZIG_PIR" --pirc="$PIRC" --target=x86_64-pc-windows-msvc --emit-pir "$ROOT/tests/zig/13_c_abi_and_extern.zig" -o "$WIN_CABI_PIR" \
    && "$PIRC" --verify-hir "$WIN_CABI_PIR"; then
    echo "  PASS [cross-target x86_64-pc-windows-msvc extern \"c\"]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [cross-target x86_64-pc-windows-msvc extern \"c\"]"
    FAIL=$((FAIL + 1))
fi

pir_fe_summary "zig-pir" "$PASS" "$FAIL"
