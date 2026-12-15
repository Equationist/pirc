#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# TI MSP430 (16-bit Von Neumann, msp430-unknown-elf) Verification & Live Differential Gate:
#   1. Differential LIR interpreter oracle (msp430-unknown-elf -O0 vs -O2)
#   2. Native MSP430 assembly emission, LLVM-MC assembling (.o), & ld.lld ELF linking
#   3. Live ELF32 execution via exact C99 MSP430 CPU simulator (tests/msp430_exec/msp430_sim.c)
#   4. Bidirectional clang (-O2) <-> pirc TI MSP430 EABI conformance
#   5. -c direct object compilation & byte-identical determinism

set -eu

BIN="${1:-./build/pirc-san}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_msp430.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

PASS=0
FAIL=0

MSP_CC="${PIRC_MSP430_CC:-}"
if [ -z "$MSP_CC" ]; then
    for cand in /opt/homebrew/opt/llvm/bin/clang /usr/local/opt/llvm/bin/clang clang; do
        if command -v "$cand" >/dev/null 2>&1 && \
           printf '.text\nret\n' | "$cand" --target=msp430-unknown-elf -x assembler -c - -o "$TMP_DIR/probe.o" 2>/dev/null; then
            MSP_CC="$cand"
            break
        fi
    done
fi

MSP_LD="${PIRC_MSP430_LD:-}"
if [ -z "$MSP_LD" ]; then
    for cand in /opt/homebrew/opt/lld/bin/ld.lld /opt/homebrew/opt/llvm/bin/ld.lld /usr/local/opt/llvm@17/bin/ld.lld /usr/local/opt/llvm/bin/ld.lld ld.lld; do
        if command -v "$cand" >/dev/null 2>&1; then
            MSP_LD="$cand"
            break
        fi
    done
fi

# Compile exact C99 MSP430 ELF32 CPU simulator
SIM="$TMP_DIR/msp430_sim"
cc -std=c99 -O2 -Wall -Wextra -Werror tests/msp430_exec/msp430_sim.c -o "$SIM"

echo "[MSP430 gate] Toolchain: CC=${MSP_CC:-none} LD=${MSP_LD:-none} SIM=msp430_sim"

# Build bare-metal MSP430 runtime objects
RT_OK=0
if [ -n "$MSP_CC" ] && [ -n "$MSP_LD" ]; then
    if "$MSP_CC" --target=msp430-unknown-elf -c runtime/pir_rt_msp430.S -o "$TMP_DIR/rt_s_norm.o" && \
       "$MSP_CC" --target=msp430-unknown-elf -DPIR_MSP430_MAIN_I32_SRET -c runtime/pir_rt_msp430.S -o "$TMP_DIR/rt_s_sret.o" && \
       "$MSP_CC" --target=msp430-unknown-elf -ffreestanding -fno-builtin -Os -ffunction-sections -fdata-sections -c runtime/pir_rt_msp430.c -o "$TMP_DIR/rt_c.o"; then
        RT_OK=1
    else
        echo "FAIL: failed to compile MSP430 bare-metal runtime"
        exit 1
    fi
fi

select_rt_start() {
    src_file="$1"
    if grep -qE '^[[:space:]]*\.proc[[:space:]]+.*@main[[:space:]]*\([^)]*\)[[:space:]]*:[[:space:]]*i32.*cc[[:space:]]+"c"' "$src_file"; then
        echo "$TMP_DIR/rt_s_norm.o"
    elif grep -qE '^[[:space:]]*\.proc[[:space:]]+.*@main[[:space:]]*\([^)]*\)[[:space:]]*:[[:space:]]*i32' "$src_file"; then
        echo "$TMP_DIR/rt_s_sret.o"
    else
        echo "$TMP_DIR/rt_s_norm.o"
    fi
}

run_msp_suite() {
    dir="$1"
    echo "[MSP430 gate] Compiling & verifying $dir/*.pir..."
    for f in "$dir"/*.pir; do
        base="$(basename "$f" .pir)"
        if [ "$base" = "c_abi_check" ]; then
            continue
        fi

        set +e
        "$BIN" --interp --target=msp430-unknown-elf -O0 "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
        ref_rc=$?
        set -e

        rt_start="$(select_rt_start "$f")"

        for opt in -O0 -O2; do
            if [ "$opt" = "-O2" ]; then
                set +e
                "$BIN" --interp --target=msp430-unknown-elf -O2 "$f" >"$TMP_DIR/o2.out" 2>"$TMP_DIR/o2.err"
                o2_rc=$?
                set -e
                if [ "$o2_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/o2.out"; then
                    echo "FAIL: MSP430 interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$o2_rc)"
                    FAIL=$((FAIL + 1))
                    continue
                fi
            fi

            asm="$TMP_DIR/${base}_${opt#-}.s"
            obj="$TMP_DIR/${base}_${opt#-}.o"
            elf="$TMP_DIR/${base}_${opt#-}.elf"

            if ! "$BIN" --target=msp430-unknown-elf "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: MSP430 codegen ($opt) failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            if [ -n "$MSP_CC" ]; then
                if ! "$MSP_CC" --target=msp430-unknown-elf -c "$asm" -o "$obj" 2>"$TMP_DIR/as.err"; then
                    echo "FAIL: MSP430 assemble ($opt) failed on $f:"
                    cat "$TMP_DIR/as.err"
                    FAIL=$((FAIL + 1))
                    continue
                fi
                # Unoptimized -O0 of 13_optional_ops_ovf_bitops exceeds MSP430's 64 KiB 16-bit address space;
                # 21_heap_libc_shims and 22_mem_and_str_shims declare 64-bit i64 size_t vs 16-bit MSP430 size_t.
                if [ "$RT_OK" -eq 1 ] && \
                   ! { [ "$base" = "13_optional_ops_ovf_bitops" ] && [ "$opt" = "-O0" ]; } && \
                   ! { [ "$base" = "42_x64_avx512_fma_bmi2" ] && [ "$opt" = "-O0" ]; } && \
                   [ "$base" != "21_heap_libc_shims" ] && [ "$base" != "22_mem_and_str_shims" ] && \
                   [ "$base" != "16_pal_os_abi" ]; then
                    if ! "$MSP_LD" --gc-sections -T runtime/msp430.ld "$rt_start" "$TMP_DIR/rt_c.o" "$obj" -o "$elf" 2>"$TMP_DIR/ld.err"; then
                        echo "FAIL: MSP430 link ($opt) failed on $f:"
                        cat "$TMP_DIR/ld.err"
                        FAIL=$((FAIL + 1))
                        continue
                    fi
                    set +e
                    "$SIM" "$elf" >"$TMP_DIR/sim.out" 2>"$TMP_DIR/sim.err"
                    s_rc=$?
                    set -e
                    if [ "$s_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/sim.out"; then
                        echo "FAIL: MSP430 sim vs interp mismatch ($opt) on $f (ref=$ref_rc sim=$s_rc)"
                        echo "  ref_out: $(cat "$TMP_DIR/ref.out")"
                        echo "  sim_out: $(cat "$TMP_DIR/sim.out" 2>/dev/null || true)"
                        FAIL=$((FAIL + 1))
                        continue
                    fi
                fi
            fi
            PASS=$((PASS + 1))
        done
    done
}

run_msp_suite "tests/msp430_exec"
run_msp_suite "tests/interp_exec"
run_msp_suite "tests/hir_exec"
run_msp_suite "tests/hir_m4_exec"

# Bidirectional clang (-O2) <-> pirc TI MSP430 EABI conformance
if [ "$RT_OK" -eq 1 ]; then
    echo "[MSP430 gate] Checking bidirectional clang (-O2) <-> pirc MSP430 EABI conformance..."
    if "$MSP_CC" --target=msp430-unknown-elf -ffreestanding -fno-builtin -O2 \
           -c tests/msp430_exec/c_abi_check.c -o "$TMP_DIR/c_abi_c.o" 2>"$TMP_DIR/cabi_c.err"; then
        for opt in -O0 -O2; do
            casm="$TMP_DIR/c_abi_${opt#-}.s"
            cobj="$TMP_DIR/c_abi_${opt#-}.o"
            celf="$TMP_DIR/c_abi_${opt#-}.elf"
            if ! "$BIN" --target=msp430-unknown-elf "$opt" -S tests/msp430_exec/c_abi_check.pir -o "$casm" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: MSP430 C ABI codegen ($opt) failed:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi
            if ! "$MSP_CC" --target=msp430-unknown-elf -c "$casm" -o "$cobj" 2>"$TMP_DIR/as.err"; then
                echo "FAIL: MSP430 C ABI assemble ($opt) failed:"
                cat "$TMP_DIR/as.err"
                FAIL=$((FAIL + 1))
                continue
            fi
            if ! "$MSP_LD" --gc-sections -T runtime/msp430.ld "$TMP_DIR/rt_s_norm.o" "$TMP_DIR/rt_c.o" "$TMP_DIR/c_abi_c.o" "$cobj" -o "$celf" 2>"$TMP_DIR/ld.err"; then
                echo "FAIL: MSP430 C ABI link ($opt) failed:"
                cat "$TMP_DIR/ld.err"
                FAIL=$((FAIL + 1))
                continue
            fi
            set +e
            "$SIM" "$celf" >"$TMP_DIR/cabi.out" 2>"$TMP_DIR/cabi.err"
            c_rc=$?
            set -e
            if [ "$c_rc" -ne 0 ]; then
                echo "FAIL: MSP430 C ABI ($opt) exited with $c_rc"
                FAIL=$((FAIL + 1))
                continue
            fi
            echo "  TI MSP430 EABI C<->PIR ($opt) PASS"
            PASS=$((PASS + 1))
        done
    else
        echo "FAIL: failed to compile tests/msp430_exec/c_abi_check.c:"
        cat "$TMP_DIR/cabi_c.err"
        FAIL=$((FAIL + 1))
    fi
fi

# Backend stress tests (compile + assemble all)
echo "[MSP430 gate] Compiling & assembling tests/backend_stress/*.pir..."
for f in tests/backend_stress/*.pir; do
    base="$(basename "$f" .pir)"
    if [ "$base" = "22_audit_g2_x64_rv_ra" ]; then
        continue
    fi
    for opt in -O0 -O2; do
        asm="$TMP_DIR/bs_${base}_${opt#-}.s"
        obj="$TMP_DIR/bs_${base}_${opt#-}.o"
        if ! "$BIN" --target=msp430-unknown-elf "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
            echo "FAIL: MSP430 stress codegen ($opt) failed on $f:"
            cat "$TMP_DIR/cg.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if [ -n "$MSP_CC" ]; then
            if ! "$MSP_CC" --target=msp430-unknown-elf -c "$asm" -o "$obj" 2>"$TMP_DIR/as.err"; then
                echo "FAIL: MSP430 stress assemble ($opt) failed on $f:"
                cat "$TMP_DIR/as.err"
                FAIL=$((FAIL + 1))
                continue
            fi
        fi
        PASS=$((PASS + 1))
    done
done

# -c direct object compilation
if [ -n "$MSP_CC" ]; then
    echo "[MSP430 gate] Checking -c direct object compilation..."
    if PIRC_MSP430_CC="$MSP_CC" "$BIN" --target=msp430-unknown-elf -O2 -c tests/msp430_exec/01_msp430_comprehensive.pir -o "$TMP_DIR/direct.o"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL: -c direct object compilation for msp430-unknown-elf failed"
        FAIL=$((FAIL + 1))
    fi
fi

# Byte-identical determinism check
echo "[MSP430 gate] Checking byte-identical deterministic MSP430 assembly emission..."
"$BIN" --target=msp430-unknown-elf -O2 -S tests/msp430_exec/01_msp430_comprehensive.pir -o "$TMP_DIR/det1.s"
"$BIN" --target=msp430-unknown-elf -O2 -S tests/msp430_exec/01_msp430_comprehensive.pir -o "$TMP_DIR/det2.s"
if cmp -s "$TMP_DIR/det1.s" "$TMP_DIR/det2.s"; then
    echo "  DETERMINISM PASS"
    PASS=$((PASS + 1))
else
    echo "FAIL: non-deterministic MSP430 assembly output"
    diff -u "$TMP_DIR/det1.s" "$TMP_DIR/det2.s"
    FAIL=$((FAIL + 1))
fi

echo "[MSP430 gate] Summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
