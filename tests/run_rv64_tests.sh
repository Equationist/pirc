#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# RISC-V 64-bit (RV64IMAFD / LP64D) backend verification gate:
#   1. Differential LIR interpreter oracle (riscv64-unknown-elf -O0 & -O2)
#   2. Native RV64 assembly emission, LLVM-MC assembling (.o), & ld.lld ELF linking
#   3. Bidirectional clang (-O2) <-> pirc LP64D C ABI conformance live on QEMU
#   4. Byte-identical determinism & Linux ELF vs bare-metal ELF assembly snapshots
#   5. Full QEMU bare-metal differential execution (when qemu-system-riscv64 is available)

set -eu

BIN="${1:-./build/pirc-san}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_rv64.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

PASS=0
FAIL=0

. "$(dirname "$0")/lib/host_env.sh"

# Locate RV64-capable clang assembler/compiler
RVCC="${PIRC_RV64_CC:-}"
if [ -z "$RVCC" ]; then
    for cand in /opt/homebrew/opt/llvm/bin/clang /usr/local/opt/llvm/bin/clang /usr/local/opt/llvm@17/bin/clang clang; do
        if command -v "$cand" >/dev/null 2>&1 && \
           printf '.text\nret\n' | "$cand" --target=riscv64-unknown-elf -march=rv64imafd -mabi=lp64d -x assembler -c - -o "$TMP_DIR/probe.o" 2>/dev/null; then
            RVCC="$cand"
            break
        fi
    done
fi

# Locate linker (pirld / ld.lld) for bare-metal RV64 ELF linking
RVLD="${PIRC_RV64_LD:-$(pir_find_ld || true)}"

# Locate qemu-system-riscv64 (optional live execution)
QEMU_RV64="${QEMU_RV64:-}"
if [ -z "$QEMU_RV64" ]; then
    for cand in qemu-system-riscv64 /opt/homebrew/bin/qemu-system-riscv64 /usr/local/bin/qemu-system-riscv64; do
        if command -v "$cand" >/dev/null 2>&1; then
            QEMU_RV64="$cand"
            break
        fi
    done
fi

echo "[RV64 gate] Toolchain: CC=${RVCC:-none} LD=${RVLD:-none} QEMU=${QEMU_RV64:-none}"

# Build bare-metal RV64 runtime objects if clang + ld.lld are available
RT_OBJS=""
if [ -n "$RVCC" ] && [ -n "$RVLD" ]; then
    if "$RVCC" --target=riscv64-unknown-elf -march=rv64imafd -mabi=lp64d -c runtime/pir_rt_rv64.S -o "$TMP_DIR/pir_rt_rv64_s.o" && \
       "$RVCC" --target=riscv64-unknown-elf -march=rv64imafd -mabi=lp64d -mcmodel=medany -ffreestanding -O2 -c runtime/pir_rt_rv64.c -o "$TMP_DIR/pir_rt_rv64_c.o"; then
        RT_OBJS="$TMP_DIR/pir_rt_rv64_s.o $TMP_DIR/pir_rt_rv64_c.o"
    else
        echo "FAIL: failed to compile RV64 bare-metal runtime"
        FAIL=$((FAIL + 1))
    fi
fi

run_rv64_suite() {
    dir="$1"
    echo "[RV64 gate] Compiling & verifying $dir/*.pir..."
    for f in "$dir"/*.pir; do
        base="$(basename "$f" .pir)"
        if [ "$base" = "c_abi_check" ]; then
            continue
        fi

        # Reference interpreter run on riscv64 target (-O0)
        set +e
        "$BIN" --interp --target=riscv64-unknown-elf -O0 "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
        ref_rc=$?
        set -e

        for opt in -O0 -O2; do
            # Check -O2 interpreter parity against -O0
            if [ "$opt" = "-O2" ]; then
                set +e
                "$BIN" --interp --target=riscv64-unknown-elf -O2 "$f" >"$TMP_DIR/o2.out" 2>"$TMP_DIR/o2.err"
                o2_rc=$?
                set -e
                if [ "$o2_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/o2.out"; then
                    echo "FAIL: RV64 interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$o2_rc)"
                    FAIL=$((FAIL + 1))
                    continue
                fi
            fi

            asm="$TMP_DIR/${base}_${opt#-}.s"
            obj="$TMP_DIR/${base}_${opt#-}.o"
            elf="$TMP_DIR/${base}_${opt#-}.elf"

            if ! "$BIN" --target=riscv64-unknown-elf "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: RV64 codegen ($opt) failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            if [ -n "$RVCC" ]; then
                if ! "$RVCC" --target=riscv64-unknown-elf -march=rv64imafd -mabi=lp64d -c "$asm" -o "$obj" 2>"$TMP_DIR/as.err"; then
                    echo "FAIL: RV64 assemble ($opt) failed on $f:"
                    cat "$TMP_DIR/as.err"
                    FAIL=$((FAIL + 1))
                    continue
                fi
                if [ -n "$RT_OBJS" ] && [ "$base" != "16_pal_os_abi" ]; then
                    if ! "$RVLD" -m elf64lriscv -T runtime/rv64_virt.ld $RT_OBJS "$obj" -o "$elf" 2>"$TMP_DIR/ld.err"; then
                        echo "FAIL: RV64 link ($opt) failed on $f:"
                        cat "$TMP_DIR/ld.err"
                        FAIL=$((FAIL + 1))
                        continue
                    fi
                    if [ -n "$QEMU_RV64" ]; then
                        set +e
                        "$QEMU_RV64" -machine virt -nographic -monitor none -bios none \
                            -semihosting-config enable=on,target=native \
                            -kernel "$elf" >"$TMP_DIR/qemu.out" 2>"$TMP_DIR/qemu.err"
                        q_rc=$?
                        set -e
                        if [ "$q_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/qemu.out"; then
                            echo "FAIL: QEMU RV64 vs interp mismatch ($opt) on $f (ref=$ref_rc qemu=$q_rc)"
                            echo "  ref_out: $(cat "$TMP_DIR/ref.out")"
                            echo "  qemu_out: $(cat "$TMP_DIR/qemu.out")"
                            FAIL=$((FAIL + 1))
                            continue
                        fi
                    fi
                fi
            fi
            PASS=$((PASS + 1))
        done
    done
}

run_rv64_suite "tests/rv64_exec"
run_rv64_suite "tests/interp_exec"
run_rv64_suite "tests/hir_exec"
run_rv64_suite "tests/hir_m4_exec"

# Bidirectional clang (-O2) <-> pirc LP64D C ABI conformance
if [ -n "$RVCC" ] && [ -n "$RT_OBJS" ]; then
    echo "[RV64 gate] Checking bidirectional clang (-O2) <-> pirc LP64D C ABI conformance..."
    if "$RVCC" --target=riscv64-unknown-elf -march=rv64imafd -mabi=lp64d -mcmodel=medany -ffreestanding -O2 \
           -c tests/rv64_exec/c_abi_check.c -o "$TMP_DIR/c_abi_c.o" 2>"$TMP_DIR/cabi_c.err"; then
        for opt in -O0 -O2; do
            casm="$TMP_DIR/c_abi_${opt#-}.s"
            cobj="$TMP_DIR/c_abi_${opt#-}.o"
            celf="$TMP_DIR/c_abi_${opt#-}.elf"
            if ! "$BIN" --target=riscv64-unknown-elf "$opt" -S tests/rv64_exec/c_abi_check.pir -o "$casm" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: RV64 C ABI codegen ($opt) failed:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi
            if ! "$RVCC" --target=riscv64-unknown-elf -march=rv64imafd -mabi=lp64d -c "$casm" -o "$cobj" 2>"$TMP_DIR/as.err"; then
                echo "FAIL: RV64 C ABI assemble ($opt) failed:"
                cat "$TMP_DIR/as.err"
                FAIL=$((FAIL + 1))
                continue
            fi
            if ! "$RVLD" -m elf64lriscv -T runtime/rv64_virt.ld $RT_OBJS "$TMP_DIR/c_abi_c.o" "$cobj" -o "$celf" 2>"$TMP_DIR/ld.err"; then
                echo "FAIL: RV64 C ABI link ($opt) failed:"
                cat "$TMP_DIR/ld.err"
                FAIL=$((FAIL + 1))
                continue
            fi
            if [ -n "$QEMU_RV64" ]; then
                set +e
                "$QEMU_RV64" -machine virt -nographic -monitor none -bios none \
                    -semihosting-config enable=on,target=native \
                    -kernel "$celf" >"$TMP_DIR/cabi.out" 2>"$TMP_DIR/cabi.err"
                c_rc=$?
                set -e
                if [ "$c_rc" -ne 0 ]; then
                    echo "FAIL: RV64 C ABI ($opt) QEMU exited with $c_rc"
                    FAIL=$((FAIL + 1))
                    continue
                fi
                echo "  LP64D C ABI ($opt) PASS"
            fi
            PASS=$((PASS + 1))
        done
    else
        echo "FAIL: failed to compile tests/rv64_exec/c_abi_check.c:"
        cat "$TMP_DIR/cabi_c.err"
        FAIL=$((FAIL + 1))
    fi
fi

# Backend stress tests (compile+assemble+link+QEMU where runnable)
echo "[RV64 gate] Compiling & assembling tests/backend_stress/*.pir..."
for f in tests/backend_stress/*.pir; do
    base="$(basename "$f" .pir)"
    for opt in -O0 -O2; do
        asm="$TMP_DIR/bs_${base}_${opt#-}.s"
        obj="$TMP_DIR/bs_${base}_${opt#-}.o"
        if ! "$BIN" --target=riscv64-unknown-elf "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
            echo "FAIL: RV64 codegen ($opt) failed on $f:"
            cat "$TMP_DIR/cg.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if [ -n "$RVCC" ]; then
            if ! "$RVCC" --target=riscv64-unknown-elf -march=rv64imafd -mabi=lp64d -c "$asm" -o "$obj" 2>"$TMP_DIR/as.err"; then
                echo "FAIL: RV64 assemble ($opt) failed on $f:"
                cat "$TMP_DIR/as.err"
                FAIL=$((FAIL + 1))
                continue
            fi
        fi
        PASS=$((PASS + 1))
    done
done

# Check -c direct object compilation & Linux ELF snapshot
if [ -n "$RVCC" ]; then
    echo "[RV64 gate] Checking -c object compilation & Linux riscv64-unknown-linux-gnu ELF snapshot..."
    if PIRC_RV64_CC="$RVCC" "$BIN" --target=riscv64-unknown-elf -O2 -c tests/rv64_exec/01_rv64_lp64d_comprehensive.pir -o "$TMP_DIR/direct.o"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL: -c direct object compilation for riscv64-unknown-elf failed"
        FAIL=$((FAIL + 1))
    fi

    LIN_ASM="$TMP_DIR/rv64_linux.s"
    LIN_OBJ="$TMP_DIR/rv64_linux.o"
    if "$BIN" --target=riscv64-unknown-linux-gnu -O2 -S tests/backend_stress/07_tls_and_pic_globals.pir -o "$LIN_ASM" && \
       grep -Fq ".globl main" "$LIN_ASM" && \
       grep -Fq "%tprel_hi(" "$LIN_ASM" && \
       grep -Fq ".section .note.GNU-stack" "$LIN_ASM" && \
       "$RVCC" --target=riscv64-unknown-linux-gnu -march=rv64imafd -mabi=lp64d -c "$LIN_ASM" -o "$LIN_OBJ"; then
        echo "  LINUX RV64 ELF SNAPSHOT & ASSEMBLE PASS"
        PASS=$((PASS + 1))
    else
        echo "FAIL: Linux RV64 ELF snapshot/assemble failed"
        FAIL=$((FAIL + 1))
    fi

    # RVV 1.0 (128-bit rvv, 256-bit rvv256, 512-bit rvv512) + vector FMA + Phase 7C strided/vwmacc/min-max live QEMU verification
    echo "[RV64 gate] Checking RVV 128/256/512-bit (--caps=rvv/rvv256/rvv512) & FMA/strided/vwmacc..."
    for vf in tests/hir_exec/42_x64_avx512_fma_bmi2.pir tests/opt/46_loopvec_avx2_avx512_fma.pir tests/opt/53_stride2_interleave_and_f77_vec.pir tests/opt/opt_phase7c_rvv_strided_wmacc_select.pir tests/opt/opt_phase7c_wide256_slp_and_stride2.pir; do
        [ -f "$vf" ] || continue
        vbase="$(basename "$vf" .pir)"
        for cap in rvv rvv256 rvv512; do
            for opt in -O0 -O2 -O3; do
                if [ "$opt" = "-O3" ] && [ "$vbase" != "opt_phase7c_rvv_strided_wmacc_select" ] && [ "$vbase" != "opt_phase7c_wide256_slp_and_stride2" ]; then
                    continue
                fi
                vasm="$TMP_DIR/${vbase}_${cap}_${opt#-}.s"
                vobj="$TMP_DIR/${vbase}_${cap}_${opt#-}_s.o"
                velf="$TMP_DIR/${vbase}_${cap}_${opt#-}_s.elf"
                dobj="$TMP_DIR/${vbase}_${cap}_${opt#-}_d.o"
                delf="$TMP_DIR/${vbase}_${cap}_${opt#-}_d.elf"
                if ! "$BIN" --target=riscv64-unknown-elf --caps="$cap" "$opt" -S "$vf" -o "$vasm" 2>"$TMP_DIR/cg.err"; then
                    echo "FAIL: RV64 --caps=$cap ($opt) codegen failed on $vf"
                    cat "$TMP_DIR/cg.err"
                    FAIL=$((FAIL + 1))
                    continue
                fi
                if ! "$RVCC" --target=riscv64-unknown-elf -march=rv64gcv_zvl512b -mabi=lp64d -c "$vasm" -o "$vobj" 2>"$TMP_DIR/as.err"; then
                    echo "FAIL: RV64 --caps=$cap ($opt) assemble failed on $vf"
                    cat "$TMP_DIR/as.err"
                    FAIL=$((FAIL + 1))
                    continue
                fi
                if ! "$BIN" --target=riscv64-unknown-elf --caps="$cap" "$opt" --direct-obj -c "$vf" -o "$dobj" 2>"$TMP_DIR/cg.err"; then
                    echo "FAIL: RV64 --caps=$cap ($opt) direct-obj failed on $vf"
                    cat "$TMP_DIR/cg.err"
                    FAIL=$((FAIL + 1))
                    continue
                fi
                if [ -n "$RT_OBJS" ] && [ -n "$QEMU_RV64" ]; then
                    if "$RVLD" -m elf64lriscv -T runtime/rv64_virt.ld $RT_OBJS "$vobj" -o "$velf" 2>"$TMP_DIR/ld.err" && \
                       "$RVLD" -m elf64lriscv -T runtime/rv64_virt.ld $RT_OBJS "$dobj" -o "$delf" 2>"$TMP_DIR/ld.err" && \
                       "$QEMU_RV64" -machine virt -cpu rv64,v=true,vlen=512 -nographic -monitor none -bios none \
                           -semihosting-config enable=on,target=native -kernel "$velf" >/dev/null 2>&1 && \
                       "$QEMU_RV64" -machine virt -cpu rv64,v=true,vlen=512 -nographic -monitor none -bios none \
                           -semihosting-config enable=on,target=native -kernel "$delf" >/dev/null 2>&1; then
                        PASS=$((PASS + 1))
                    else
                        echo "FAIL: RV64 --caps=$cap ($opt) QEMU VLEN=512 execution failed on $vf"
                        FAIL=$((FAIL + 1))
                        continue
                    fi
                else
                    PASS=$((PASS + 1))
                fi
            done
        done
    done
    if grep -q 'vfmacc\.vv' "$TMP_DIR/46_loopvec_avx2_avx512_fma_rvv512_O2.s" && \
       grep -q 'vsetvli' "$TMP_DIR/46_loopvec_avx2_avx512_fma_rvv512_O2.s"; then
        echo "  RVV 128/256/512-bit + FMA (QEMU VLEN=512 & direct-obj) PASS"
        PASS=$((PASS + 1))
    else
        echo "FAIL: RV64 --caps=rvv512 -O2 did not emit expected 512-bit RVV vfmacc.vv / vsetvli"
        FAIL=$((FAIL + 1))
    fi
    if grep -q 'vlse8\.v' "$TMP_DIR/opt_phase7c_rvv_strided_wmacc_select_rvv_O3.s" && \
       grep -q 'vwmacc\.vx' "$TMP_DIR/opt_phase7c_rvv_strided_wmacc_select_rvv_O3.s" && \
       grep -qE 'vmin\.v[vx]' "$TMP_DIR/opt_phase7c_rvv_strided_wmacc_select_rvv_O3.s" && \
       grep -qE 'vmax\.v[vx]' "$TMP_DIR/opt_phase7c_rvv_strided_wmacc_select_rvv_O3.s" && \
       grep -qE 'CMOV|blt .*, \.L' "$TMP_DIR/opt_phase7c_rvv_strided_wmacc_select_rvv_O3.s"; then
        echo "  RVV Phase 7C (vlse8.v / vwmacc.vx / vmin.vv / vmax.vv / CMOV or cold-clamp) PASS"
        PASS=$((PASS + 1))
    else
        echo "FAIL: RV64 --caps=rvv -O3 missing expected Phase 7C RVV instructions"
        FAIL=$((FAIL + 1))
    fi
fi

# Byte-identical determinism check
echo "[RV64 gate] Checking byte-identical deterministic RV64 assembly emission..."
"$BIN" --target=riscv64-unknown-elf -O2 -S tests/rv64_exec/01_rv64_lp64d_comprehensive.pir -o "$TMP_DIR/det1.s"
"$BIN" --target=riscv64-unknown-elf -O2 -S tests/rv64_exec/01_rv64_lp64d_comprehensive.pir -o "$TMP_DIR/det2.s"
if cmp -s "$TMP_DIR/det1.s" "$TMP_DIR/det2.s"; then
    echo "  DETERMINISM PASS"
    PASS=$((PASS + 1))
else
    echo "FAIL: non-deterministic RV64 assembly output"
    diff -u "$TMP_DIR/det1.s" "$TMP_DIR/det2.s"
    FAIL=$((FAIL + 1))
fi

echo "[RV64 gate] Summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
