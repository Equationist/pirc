#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT

set -eu

BIN="${1:-./build/pirc-san}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_m8.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

HOST_OS="$(uname -s)"
HOST_ARCH="$(uname -m)"
CAN_RUN_X64=0
X64_TARGET="x86_64-unknown-linux-gnu"
X64_CC_FLAGS=""
X64_RUN_PFX=""
HAVE_AVX2=0
if [ "$HOST_OS" = "Darwin" ] && [ "$HOST_ARCH" = "arm64" ]; then
    X64_TARGET="x86_64-apple-darwin"
    X64_CC_FLAGS="-arch x86_64"
    if arch -x86_64 /usr/bin/true 2>/dev/null; then
        CAN_RUN_X64=1
        X64_RUN_PFX="arch -x86_64"
        HAVE_AVX2=1
    fi
elif [ "$HOST_OS" = "Darwin" ] && [ "$HOST_ARCH" = "x86_64" ]; then
    CAN_RUN_X64=1
    X64_TARGET="x86_64-apple-darwin"
    X64_CC_FLAGS="-arch x86_64"
    if sysctl -n machdep.cpu.leaf7_features 2>/dev/null | grep -qi avx2; then HAVE_AVX2=1; fi
elif [ "$HOST_OS" = "Linux" ] && [ "$HOST_ARCH" = "x86_64" ]; then
    CAN_RUN_X64=1
    X64_TARGET="x86_64-unknown-linux-gnu"
    if grep -qE '(^|[[:space:]])avx2([[:space:]]|$)' /proc/cpuinfo 2>/dev/null; then HAVE_AVX2=1; fi
fi

PASS=0
FAIL=0

if [ -n "${PIRC_TEST_JOBS:-}" ]; then
    JOBS="$PIRC_TEST_JOBS"
elif command -v sysctl >/dev/null 2>&1 && sysctl -n hw.ncpu >/dev/null 2>&1; then
    JOBS="$(sysctl -n hw.ncpu)"
elif command -v nproc >/dev/null 2>&1; then
    JOBS="$(nproc)"
else
    JOBS=4
fi
case "$JOBS" in
    ''|*[!0-9]*|0) JOBS=1 ;;
esac

RT_OBJ="$TMP_DIR/pir_rt_x64.o"
OS_OBJ="$TMP_DIR/pir_os_posix_x64.o"
if [ "$CAN_RUN_X64" -eq 1 ]; then
    # Compile runtime/pir_rt.c and runtime/pir_os_posix.c once for x86_64 exception & PAL tests
    cc $X64_CC_FLAGS -O2 -c runtime/pir_rt.c -o "$RT_OBJ"
    cc $X64_CC_FLAGS -std=c99 -O2 -c runtime/pir_os_posix.c -o "$OS_OBJ"
fi

run_x64_one() {
    f="$1"
    link_rt="$2"
    jdir="$3"
    mkdir -p "$jdir"
    {
        base="$(basename "$f" .pir)"
        p=0
        fl=0
        set +e
        "$BIN" --interp --target="$X64_TARGET" -O0 "$f" >"$jdir/ref.out" 2>"$jdir/ref.err"
        ref_rc=$?
        set -e

        for opt in -O0 -O2; do
            asm="$jdir/${base}_${opt#-}.s"
            exe="$jdir/${base}_${opt#-}"

            if ! "$BIN" --target="$X64_TARGET" "$opt" -S "$f" -o "$asm" 2>"$jdir/cg.err"; then
                echo "FAIL: x64 codegen ($opt) failed on $f:"
                cat "$jdir/cg.err"
                fl=$((fl + 1))
                continue
            fi

            if [ "$link_rt" = "1" ]; then
                link_cmd_extra="$RT_OBJ $OS_OBJ -lpthread -lm"
            else
                link_cmd_extra="-lm"
            fi

            if ! cc $X64_CC_FLAGS "$asm" $link_cmd_extra -o "$exe" 2>"$jdir/cc.err"; then
                echo "FAIL: cc assemble/link ($opt) failed on $f:"
                cat "$jdir/cc.err"
                fl=$((fl + 1))
                continue
            fi

            set +e
            $X64_RUN_PFX "$exe" >"$jdir/nat.out" 2>"$jdir/nat.err"
            nat_rc=$?
            set -e

            if [ "$nat_rc" -ne "$ref_rc" ] || ! cmp -s "$jdir/ref.out" "$jdir/nat.out"; then
                echo "FAIL: x64 vs interp mismatch ($opt) on $f (ref_rc=$ref_rc nat_rc=$nat_rc)"
                echo "  ref_out: $(cat "$jdir/ref.out")"
                echo "  nat_out: $(cat "$jdir/nat.out")"
                fl=$((fl + 1))
            else
                p=$((p + 1))
            fi
        done
        echo "$p $fl" >"$jdir/res"
    } >"$jdir/log" 2>&1
}

collect_m8_batch() {
    prefix="$1"
    start_i="$2"
    end_i="$3"
    i="$start_i"
    while [ "$i" -le "$end_i" ]; do
        jdir="$TMP_DIR/${prefix}_${i}"
        [ -s "$jdir/log" ] && cat "$jdir/log"
        if [ -r "$jdir/res" ]; then
            read -r p fl <"$jdir/res"
            PASS=$((PASS + p))
            FAIL=$((FAIL + fl))
        else
            echo "FAIL: internal test runner error (missing result for ${prefix}_${i})"
            FAIL=$((FAIL + 1))
        fi
        i=$((i + 1))
    done
}

run_x64_suite() {
    dir="$1"
    link_rt="$2"
    tag="$(basename "$dir")"
    echo "[M8 gate] x86_64 ($X64_TARGET) differential execution: $dir/*.pir (jobs=$JOBS)..."
    idx=0
    batch_start=1
    running=0
    for f in "$dir"/*.pir; do
        idx=$((idx + 1))
        if [ "$JOBS" -le 1 ]; then
            run_x64_one "$f" "$link_rt" "$TMP_DIR/${tag}_${idx}"
            collect_m8_batch "$tag" "$idx" "$idx"
        else
            run_x64_one "$f" "$link_rt" "$TMP_DIR/${tag}_${idx}" &
            running=$((running + 1))
            if [ "$running" -ge "$JOBS" ]; then
                wait
                collect_m8_batch "$tag" "$batch_start" "$idx"
                batch_start=$((idx + 1))
                running=0
            fi
        fi
    done
    if [ "$running" -gt 0 ]; then
        wait
        collect_m8_batch "$tag" "$batch_start" "$idx"
    fi
}

if [ "$CAN_RUN_X64" -eq 1 ]; then
    run_x64_suite "tests/interp_exec" 0
    run_x64_suite "tests/hir_exec" 0
    run_x64_suite "tests/hir_m4_exec" 1
    run_x64_suite "tests/backend_stress" 0

    echo "[M8 gate] Checking -c object compilation and linking for $X64_TARGET..."
    if "$BIN" --target="$X64_TARGET" -O2 -c tests/backend_stress/01_high_reg_pressure_gp.pir -o "$TMP_DIR/obj_test_x64.o" && \
       cc $X64_CC_FLAGS "$TMP_DIR/obj_test_x64.o" -o "$TMP_DIR/obj_test_x64"; then
        set +e
        $X64_RUN_PFX "$TMP_DIR/obj_test_x64"
        rc=$?
        set -e
        if [ "$rc" -eq 75 ]; then
            echo "  OBJ PASS (-c x86_64 -> .o -> link -> exit 75)"
            PASS=$((PASS + 1))
        else
            echo "FAIL: -c x86_64 object binary exited $rc (expected 75)"
            FAIL=$((FAIL + 1))
        fi
    else
        echo "FAIL: -c x86_64 object compilation failed"
        FAIL=$((FAIL + 1))
    fi
else
    echo "[M8 gate] Skipping native x86_64 execution on $HOST_OS/$HOST_ARCH (running codegen & snapshot checks)"
fi

echo "[M8 gate] Checking Linux x86_64-unknown-linux-gnu ELF assembly snapshots & assembly..."
LINUX_ASM="$TMP_DIR/linux_x64_tls.s"
LINUX_OBJ="$TMP_DIR/linux_x64_tls.o"
if "$BIN" --target=x86_64-unknown-linux-gnu -O2 -S tests/backend_stress/07_tls_and_pic_globals.pir -o "$LINUX_ASM"; then
    ok=1
    for pat in ".text" ".intel_syntax noprefix" ".globl main" ".weak weak_helper" "fs:[0]" "t_slot@TPOFF" ".section .rodata" ".section .note.GNU-stack"; do
        if ! grep -Fq -- "$pat" "$LINUX_ASM"; then
            echo "FAIL: Linux x86_64 ELF asm missing expected pattern: [$pat]"
            ok=0
        fi
    done
    for bad in "_main:" "@TLVP" ".subsections_via_symbols"; do
        if grep -Fq -- "$bad" "$LINUX_ASM"; then
            echo "FAIL: Linux x86_64 ELF asm contains forbidden Mach-O pattern: [$bad]"
            ok=0
        fi
    done
    if [ "$ok" -eq 1 ]; then
        if [ "$HOST_OS" = "Linux" ] && [ "$HOST_ARCH" = "x86_64" ]; then
            if ! cc -c "$LINUX_ASM" -o "$LINUX_OBJ" 2>"$TMP_DIR/elf_as.err"; then
                echo "FAIL: cc -c failed to assemble Linux x86_64 ELF asm:"
                cat "$TMP_DIR/elf_as.err"
                ok=0
            fi
        elif command -v clang >/dev/null 2>&1; then
            if ! clang --target=x86_64-unknown-linux-gnu -c "$LINUX_ASM" -o "$LINUX_OBJ" 2>"$TMP_DIR/elf_as.err"; then
                echo "FAIL: clang --target=x86_64-unknown-linux-gnu -c failed to assemble ELF asm:"
                cat "$TMP_DIR/elf_as.err"
                ok=0
            fi
        fi
    fi
    if [ "$ok" -eq 1 ]; then
        echo "  LINUX x86_64 ELF SNAPSHOT & ASSEMBLE PASS"
        PASS=$((PASS + 1))
    else
        cat "$LINUX_ASM"
        FAIL=$((FAIL + 1))
    fi
else
    echo "FAIL: Linux x86_64-unknown-linux-gnu codegen failed"
    FAIL=$((FAIL + 1))
fi

echo "[M8 gate] Checking DWARF .file/.loc debug info on $X64_TARGET..."
DBG_ASM="$TMP_DIR/dbg_x64.s"
DBG_OBJ="$TMP_DIR/dbg_x64.o"
DBG_BIN="$TMP_DIR/dbg_x64_bin"
if "$BIN" --target="$X64_TARGET" -O0 -S tests/interp_exec/22_volatile_and_debug_locs.pir -o "$DBG_ASM" && \
   grep -Fq '.file 1 "tests/interp_exec/22_volatile_and_debug_locs.pir"' "$DBG_ASM" && \
   grep -Fq '.loc 1 8 5' "$DBG_ASM" && \
   grep -Fq '.loc 1 16 5' "$DBG_ASM" && \
   grep -Fq '.loc 1 21 5' "$DBG_ASM"; then
    dbg_ok=1
    if [ "$CAN_RUN_X64" -eq 1 ]; then
        if ! cc $X64_CC_FLAGS -g -c "$DBG_ASM" -o "$DBG_OBJ" || ! cc $X64_CC_FLAGS -g "$DBG_OBJ" -o "$DBG_BIN"; then
            dbg_ok=0
        fi
        if [ "$dbg_ok" -eq 1 ] && command -v dwarfdump >/dev/null 2>&1; then
            DLINE="$TMP_DIR/dwarfdump_x64.txt"
            dwarfdump --debug-line "$DBG_OBJ" >"$DLINE" 2>/dev/null || true
            if ! grep -Fq "22_volatile_and_debug_locs.pir" "$DLINE" || \
               ! grep -Eq "[[:space:]]+8[[:space:]]+5[[:space:]]" "$DLINE" || \
               ! grep -Eq "[[:space:]]+16[[:space:]]+5[[:space:]]" "$DLINE" || \
               ! grep -Eq "[[:space:]]+21[[:space:]]+5[[:space:]]" "$DLINE"; then
                echo "FAIL: dwarfdump missing expected x86_64 line entries (8, 16, 21)"
                cat "$DLINE"
                dbg_ok=0
            fi
        fi
    fi
    if [ "$dbg_ok" -eq 1 ]; then
        echo "  DWARF x86_64 LINE-TABLE PASS"
        PASS=$((PASS + 1))
    else
        FAIL=$((FAIL + 1))
    fi
else
    echo "FAIL: DWARF x86_64 debug loc test failed"
    FAIL=$((FAIL + 1))
fi

echo "[M8 gate] Checking byte-identical deterministic x86_64 assembly emission..."
"$BIN" --target="$X64_TARGET" -O2 -S tests/backend_stress/01_high_reg_pressure_gp.pir -o "$TMP_DIR/det1.s"
"$BIN" --target="$X64_TARGET" -O2 -S tests/backend_stress/01_high_reg_pressure_gp.pir -o "$TMP_DIR/det2.s"
if cmp -s "$TMP_DIR/det1.s" "$TMP_DIR/det2.s"; then
    echo "  DETERMINISM PASS"
    PASS=$((PASS + 1))
else
    echo "FAIL: non-deterministic x86_64 assembly output"
    diff -u "$TMP_DIR/det1.s" "$TMP_DIR/det2.s"
    FAIL=$((FAIL + 1))
fi

if [ "$CAN_RUN_X64" -eq 1 ]; then
    echo "[M8 gate] Running bidirectional C ABI conformance suite on $X64_TARGET..."
    if PIRC="$BIN" TARGET="$X64_TARGET" bash tests/c_abi_conformance/run_c_abi.sh; then
        PASS=$((PASS + 1))
    else
        echo "FAIL: C ABI conformance suite failed on $X64_TARGET"
        FAIL=$((FAIL + 1))
    fi

    echo "[M8 gate] Checking --unwind=table & --caps=avx2 (YMM v256) on $X64_TARGET..."
    cc $X64_CC_FLAGS -c -O2 -fno-omit-frame-pointer runtime/pir_rt.c -o "$TMP_DIR/rt_tw_x64.o"
    "$BIN" --target="$X64_TARGET" --unwind=table -O2 -c tests/hir_m4_exec/08_exc_void_and_indirect_invoke.pir -o "$TMP_DIR/tw_x64.o"
    cc $X64_CC_FLAGS "$TMP_DIR/tw_x64.o" "$TMP_DIR/rt_tw_x64.o" -lm -o "$TMP_DIR/tw_x64.exe"
    set +e
    $X64_RUN_PFX "$TMP_DIR/tw_x64.exe" >/dev/null 2>&1
    tw_x64_rc=$?
    set -e
    if [ "$tw_x64_rc" -eq 37 ]; then
        echo "  TABLE-UNWIND x86_64 PASS (exit=37)"
        PASS=$((PASS + 1))
    else
        echo "FAIL: --unwind=table x86_64 expected 37 got $tw_x64_rc"
        FAIL=$((FAIL + 1))
    fi

    if [ "$HAVE_AVX2" -eq 1 ]; then
        "$BIN" --target="$X64_TARGET" --caps=avx2 -O2 -c tests/hir_exec/32_v1_m7_avx2_v256_exec.pir -o "$TMP_DIR/avx2.o"
        cc $X64_CC_FLAGS "$TMP_DIR/avx2.o" -o "$TMP_DIR/avx2.exe"
        if $X64_RUN_PFX "$TMP_DIR/avx2.exe"; then
            echo "  AVX2 v256 x86_64 PASS (exit=0)"
            PASS=$((PASS + 1))
        else
            echo "FAIL: AVX2 v256 x86_64 execution failed"
            FAIL=$((FAIL + 1))
        fi

        cc $X64_CC_FLAGS -mavx2 -O2 -c tests/c_abi_conformance/09_avx2_stack_arg_align/c_side.c -o "$TMP_DIR/avx2_align_c.o"
        for opt in -O0 -O2; do
            "$BIN" --target="$X64_TARGET" --caps=avx2 "$opt" -S \
                tests/c_abi_conformance/09_avx2_stack_arg_align/pir_side.pir -o "$TMP_DIR/avx2_align_${opt#-}.s"
            cc $X64_CC_FLAGS -mavx2 -O2 "$TMP_DIR/avx2_align_${opt#-}.s" "$TMP_DIR/avx2_align_c.o" -o "$TMP_DIR/avx2_align_${opt#-}.exe"
            if $X64_RUN_PFX "$TMP_DIR/avx2_align_${opt#-}.exe"; then
                echo "  AVX2 v256 stack arg 32B align ($opt) PASS (exit=0)"
                PASS=$((PASS + 1))
            else
                echo "FAIL: AVX2 v256 stack arg 32B align ($opt) failed"
                FAIL=$((FAIL + 1))
            fi
        done

        # Live execution of AVX2 + FMA3 + BMI2 (--caps=x86-64-v3) & 256-bit auto-vectorization
        for pf in tests/hir_exec/42_x64_avx512_fma_bmi2.pir tests/opt/46_loopvec_avx2_avx512_fma.pir tests/opt/opt_phase7d_stencil_vec_and_bitmask.pir tests/opt/opt_phase7d_x64_v3_vex_fma3.pir tests/interp_exec/34_x64_fma_fneg_load_fold.pir; do
            pb="$(basename "$pf" .pir)"
            for opt in -O0 -O2 -O3; do
                "$BIN" --target="$X64_TARGET" --caps=x86-64-v3 "$opt" -c "$pf" -o "$TMP_DIR/${pb}_v3_${opt#-}.o"
                cc $X64_CC_FLAGS "$TMP_DIR/${pb}_v3_${opt#-}.o" -lm -o "$TMP_DIR/${pb}_v3_${opt#-}.exe"
                if $X64_RUN_PFX "$TMP_DIR/${pb}_v3_${opt#-}.exe"; then
                    PASS=$((PASS + 1))
                else
                    echo "FAIL: x86-64-v3 (AVX2+FMA+BMI2) live $pb ($opt) failed"
                    FAIL=$((FAIL + 1))
                fi
            done
            echo "  x86-64-v3 (AVX2+FMA+BMI2) live $pb PASS (exit=0)"
        done
        # Verify Phase 7D x86-64-v3 codegen: 3-op VEX, all 4 FMA3 signs, 231, mem-fold, bt
        "$BIN" --target="$X64_TARGET" --caps=x86-64-v3 -O3 -S tests/opt/opt_phase7d_x64_v3_vex_fma3.pir -o "$TMP_DIR/p7d_v3.s"
        if grep -q 'vaddpd ymm[0-9]*, ymm[0-9]*, ymm[0-9]*' "$TMP_DIR/p7d_v3.s" && \
           grep -q 'vfmadd231' "$TMP_DIR/p7d_v3.s" && \
           grep -q 'vfmsub231' "$TMP_DIR/p7d_v3.s" && \
           grep -q 'vfnmadd231' "$TMP_DIR/p7d_v3.s" && \
           grep -q 'vfnmsub231' "$TMP_DIR/p7d_v3.s" && \
           grep -q 'vfmadd231pd ymm.*ymmword ptr \[' "$TMP_DIR/p7d_v3.s" && \
           grep -q '^[[:space:]]bt ' "$TMP_DIR/p7d_v3.s"; then
            echo "  Phase 7D x86-64-v3 3-op VEX + FMA3 all-4 + 231 + mem-fold + bt PASS"
            PASS=$((PASS + 1))
        else
            echo "FAIL: Phase 7D x86-64-v3 asm missing expected VEX/FMA3/bt patterns"
            FAIL=$((FAIL + 1))
        fi
    fi

    # Verify AVX-512 + FMA + BMI2 (--caps=avx512) assembly, auto-vectorizer, and zero legacy SSE
    "$BIN" --target="$X64_TARGET" --caps=avx512 -O3 -S tests/opt/46_loopvec_avx2_avx512_fma.pir -o "$TMP_DIR/lv512.s"
    "$BIN" --target="$X64_TARGET" --caps=x86-64-v3 -O3 -S tests/hir_exec/42_x64_avx512_fma_bmi2.pir -o "$TMP_DIR/v3_noleg.s"
    leg_pat='^[[:space:]]+(movss|movsd|movaps|movups|addss|addsd|subss|subsd|mulss|mulsd|divss|divsd|sqrtss|sqrtsd|ucomiss|ucomisd|xorps|andps|movd|movq|cvtsi2|cvtt|cvtss2|cvtsd2|padd|psub|pmul|pand|por|pxor|pcmp|pshuf|punpck|addps|addpd|subps|subpd|mulps|mulpd|divps|divpd|minps|minpd|maxps|maxpd|cmpps|cmppd|packss|psraw|psrad|psll|psrl)'
    if grep -q 'zmm0' "$TMP_DIR/lv512.s" && \
       grep -q 'vfmadd213ps zmm' "$TMP_DIR/lv512.s" && \
       grep -q 'vshufi64x2' "$TMP_DIR/lv512.s" && \
       grep -q 'vzeroupper' "$TMP_DIR/lv512.s" && \
       ! grep -Eq "$leg_pat" "$TMP_DIR/lv512.s" && \
       ! grep -Eq "$leg_pat" "$TMP_DIR/v3_noleg.s"; then
        echo "  AVX-512 auto-vectorizer + FMA contraction + zero legacy SSE PASS"
        PASS=$((PASS + 1))
    else
        echo "FAIL: AVX-512/VEX codegen missing expected ops or emitted legacy SSE"
        grep -E "$leg_pat" "$TMP_DIR/lv512.s" "$TMP_DIR/v3_noleg.s" | head -n 20 || true
        FAIL=$((FAIL + 1))
    fi
fi

echo "[M8 gate] Summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
