#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT

set -eu

BIN="${1:-./build/pirc-san}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_m6.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

HOST_OS="$(uname -s)"
HOST_ARCH="$(uname -m)"
CAN_RUN_ARM64=0
A64_TARGET="aarch64-unknown-linux-gnu"
if [ "$HOST_OS" = "Darwin" ] && [ "$HOST_ARCH" = "arm64" ]; then
    CAN_RUN_ARM64=1
    A64_TARGET="aarch64-apple-darwin"
elif [ "$HOST_OS" = "Linux" ] && [ "$HOST_ARCH" = "aarch64" ]; then
    CAN_RUN_ARM64=1
    A64_TARGET="aarch64-unknown-linux-gnu"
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

RT_OBJ="$TMP_DIR/pir_rt.o"
OS_OBJ="$TMP_DIR/pir_os_posix.o"
if [ "$CAN_RUN_ARM64" -eq 1 ]; then
    # Compile runtime/pir_rt.c and runtime/pir_os_posix.c once for linking exception & PAL tests
    cc -O2 -c runtime/pir_rt.c -o "$RT_OBJ"
    cc -std=c99 -O2 -c runtime/pir_os_posix.c -o "$OS_OBJ"
fi

run_native_one() {
    f="$1"
    link_rt="$2"
    jdir="$3"
    mkdir -p "$jdir"
    {
        base="$(basename "$f" .pir)"
        p=0
        fl=0
        # Reference oracle: pirc --interp --target=$A64_TARGET
        set +e
        "$BIN" --interp --target="$A64_TARGET" -O0 "$f" >"$jdir/ref.out" 2>"$jdir/ref.err"
        ref_rc=$?
        set -e

        for opt in -O0 -O2; do
            asm="$jdir/${base}_${opt#-}.s"
            exe="$jdir/${base}_${opt#-}"

            if ! "$BIN" --target="$A64_TARGET" "$opt" -S "$f" -o "$asm" 2>"$jdir/cg.err"; then
                echo "FAIL: codegen ($opt) failed on $f:"
                cat "$jdir/cg.err"
                fl=$((fl + 1))
                continue
            fi

            if [ "$link_rt" = "1" ]; then
                link_cmd_extra="$RT_OBJ $OS_OBJ -lpthread -lm"
            else
                link_cmd_extra="-lm"
            fi

            if ! cc "$asm" $link_cmd_extra -o "$exe" 2>"$jdir/cc.err"; then
                echo "FAIL: cc assemble/link ($opt) failed on $f:"
                cat "$jdir/cc.err"
                fl=$((fl + 1))
                continue
            fi

            set +e
            "$exe" >"$jdir/nat.out" 2>"$jdir/nat.err"
            nat_rc=$?
            set -e

            if [ "$nat_rc" -ne "$ref_rc" ] || ! cmp -s "$jdir/ref.out" "$jdir/nat.out"; then
                echo "FAIL: native vs interp mismatch ($opt) on $f (ref_rc=$ref_rc nat_rc=$nat_rc)"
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

collect_m6_batch() {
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

run_native_suite() {
    dir="$1"
    link_rt="$2"
    tag="$(basename "$dir")"
    echo "[M6 gate] Native $A64_TARGET differential execution: $dir/*.pir (jobs=$JOBS)..."
    idx=0
    batch_start=1
    running=0
    for f in "$dir"/*.pir; do
        idx=$((idx + 1))
        if [ "$JOBS" -le 1 ]; then
            run_native_one "$f" "$link_rt" "$TMP_DIR/${tag}_${idx}"
            collect_m6_batch "$tag" "$idx" "$idx"
        else
            run_native_one "$f" "$link_rt" "$TMP_DIR/${tag}_${idx}" &
            running=$((running + 1))
            if [ "$running" -ge "$JOBS" ]; then
                wait
                collect_m6_batch "$tag" "$batch_start" "$idx"
                batch_start=$((idx + 1))
                running=0
            fi
        fi
    done
    if [ "$running" -gt 0 ]; then
        wait
        collect_m6_batch "$tag" "$batch_start" "$idx"
    fi
}

if [ "$CAN_RUN_ARM64" -eq 1 ]; then
    run_native_suite "tests/interp_exec" 0
    run_native_suite "tests/hir_exec" 0
    run_native_suite "tests/hir_m4_exec" 1
    run_native_suite "tests/backend_stress" 0

    echo "[M6 gate] Checking -c object compilation and linking ($A64_TARGET)..."
    if "$BIN" --target="$A64_TARGET" -O2 -c tests/backend_stress/01_high_reg_pressure_gp.pir -o "$TMP_DIR/obj_test.o" && \
       cc "$TMP_DIR/obj_test.o" -o "$TMP_DIR/obj_test"; then
        set +e
        "$TMP_DIR/obj_test"
        rc=$?
        set -e
        if [ "$rc" -eq 75 ]; then
            echo "  OBJ PASS (-c -> .o -> link -> exit 75)"
            PASS=$((PASS + 1))
        else
            echo "FAIL: -c object binary exited $rc (expected 75)"
            FAIL=$((FAIL + 1))
        fi
    else
        echo "FAIL: -c object compilation failed"
        FAIL=$((FAIL + 1))
    fi

    echo "[M6 gate] Checking ARM64 NEON vector FMA auto-vectorization ($A64_TARGET)..."
    if "$BIN" --target="$A64_TARGET" -O2 -S tests/opt/46_loopvec_avx2_avx512_fma.pir -o "$TMP_DIR/lv_a64.s" && \
       grep -qE '^\s*fmla v[0-9]+\.4s,' "$TMP_DIR/lv_a64.s" && \
       "$BIN" --target="$A64_TARGET" -O2 --direct-obj -c tests/opt/46_loopvec_avx2_avx512_fma.pir -o "$TMP_DIR/lv_a64.o" && \
       cc "$TMP_DIR/lv_a64.o" "$RT_OBJ" "$OS_OBJ" -o "$TMP_DIR/lv_a64_bin" && \
       "$TMP_DIR/lv_a64_bin"; then
        echo "  ARM64 NEON VECTOR FMLA PASS"
        PASS=$((PASS + 1))
    else
        echo "FAIL: ARM64 NEON vector FMLA check failed"
        FAIL=$((FAIL + 1))
    fi
else
    echo "[M6 gate] Skipping native ARM64 execution on $HOST_OS/$HOST_ARCH (running codegen & snapshot checks)"
fi

echo "[M6 gate] Checking Linux aarch64-unknown-linux-gnu ELF assembly snapshots..."
LINUX_ASM="$TMP_DIR/linux_tls.s"
if "$BIN" --target=aarch64-unknown-linux-gnu -O2 -S tests/backend_stress/07_tls_and_pic_globals.pir -o "$LINUX_ASM"; then
    ok=1
    for pat in ".text" ".globl main" ".weak weak_helper" "TPIDR_EL0" ":tprel_hi12:t_slot" ":tprel_lo12_nc:t_slot" ".section .rodata" ".section .note.GNU-stack"; do
        if ! grep -Fq -- "$pat" "$LINUX_ASM"; then
            echo "FAIL: Linux ELF asm missing expected pattern: [$pat]"
            ok=0
        fi
    done
    for bad in "_main:" "@PAGE" "@TLVPPAGE" ".subsections_via_symbols"; do
        if grep -Fq -- "$bad" "$LINUX_ASM"; then
            echo "FAIL: Linux ELF asm contains forbidden Mach-O pattern: [$bad]"
            ok=0
        fi
    done
    if [ "$ok" -eq 1 ]; then
        echo "  LINUX ELF SNAPSHOT PASS"
        PASS=$((PASS + 1))
    else
        cat "$LINUX_ASM"
        FAIL=$((FAIL + 1))
    fi
else
    echo "FAIL: Linux aarch64-unknown-linux-gnu codegen failed"
    FAIL=$((FAIL + 1))
fi

echo "[M6 gate] Checking DWARF .file/.loc debug info ($A64_TARGET)..."
DBG_ASM="$TMP_DIR/dbg.s"
DBG_OBJ="$TMP_DIR/dbg.o"
DBG_BIN="$TMP_DIR/dbg_bin"
if "$BIN" --target="$A64_TARGET" -O0 -S tests/interp_exec/22_volatile_and_debug_locs.pir -o "$DBG_ASM" && \
   grep -Fq '.file 1 "tests/interp_exec/22_volatile_and_debug_locs.pir"' "$DBG_ASM" && \
   grep -Fq '.loc 1 8 5' "$DBG_ASM" && \
   grep -Fq '.loc 1 16 5' "$DBG_ASM" && \
   grep -Fq '.loc 1 21 5' "$DBG_ASM"; then
    dbg_ok=1
    if [ "$CAN_RUN_ARM64" -eq 1 ]; then
        if ! cc -g -c "$DBG_ASM" -o "$DBG_OBJ" || ! cc -g "$DBG_OBJ" -o "$DBG_BIN"; then
            dbg_ok=0
        fi
        if [ "$dbg_ok" -eq 1 ] && command -v dwarfdump >/dev/null 2>&1; then
            DLINE="$TMP_DIR/dwarfdump.txt"
            dwarfdump --debug-line "$DBG_OBJ" >"$DLINE" 2>/dev/null || true
            if ! grep -Fq "22_volatile_and_debug_locs.pir" "$DLINE" || \
               ! grep -Eq "[[:space:]]+8[[:space:]]+5[[:space:]]" "$DLINE" || \
               ! grep -Eq "[[:space:]]+16[[:space:]]+5[[:space:]]" "$DLINE" || \
               ! grep -Eq "[[:space:]]+21[[:space:]]+5[[:space:]]" "$DLINE"; then
                echo "FAIL: dwarfdump missing expected 22_volatile_and_debug_locs.pir line entries (8, 16, 21)"
                cat "$DLINE"
                dbg_ok=0
            fi
        fi
        if [ "$dbg_ok" -eq 1 ] && [ "$HOST_OS" = "Darwin" ] && command -v lldb >/dev/null 2>&1; then
            LLDB_OUT="$TMP_DIR/lldb.txt"
            lldb --batch -o "image dump line-table 22_volatile_and_debug_locs.pir" "$DBG_BIN" >"$LLDB_OUT" 2>&1 || true
            if ! grep -Fq "22_volatile_and_debug_locs.pir:8:5" "$LLDB_OUT" || \
               ! grep -Fq "22_volatile_and_debug_locs.pir:16:5" "$LLDB_OUT" || \
               ! grep -Fq "22_volatile_and_debug_locs.pir:21:5" "$LLDB_OUT"; then
                echo "FAIL: lldb line-table did not resolve 22_volatile_and_debug_locs.pir lines 8, 16, 21 in linked binary"
                cat "$LLDB_OUT"
                dbg_ok=0
            fi
        fi
    fi
    if [ "$dbg_ok" -eq 1 ]; then
        echo "  DWARF LINE-TABLE PASS (22_volatile_and_debug_locs.pir:8,16,21)"
        PASS=$((PASS + 1))
    else
        FAIL=$((FAIL + 1))
    fi
else
    echo "FAIL: DWARF debug loc test failed"
    FAIL=$((FAIL + 1))
fi

echo "[M6 gate] Checking byte-identical deterministic assembly emission..."
"$BIN" --target="$A64_TARGET" -O2 -S tests/backend_stress/01_high_reg_pressure_gp.pir -o "$TMP_DIR/det1.s"
"$BIN" --target="$A64_TARGET" -O2 -S tests/backend_stress/01_high_reg_pressure_gp.pir -o "$TMP_DIR/det2.s"
if cmp -s "$TMP_DIR/det1.s" "$TMP_DIR/det2.s"; then
    echo "  DETERMINISM PASS"
    PASS=$((PASS + 1))
else
    echo "FAIL: non-deterministic assembly output"
    diff -u "$TMP_DIR/det1.s" "$TMP_DIR/det2.s"
    FAIL=$((FAIL + 1))
fi

if [ "$CAN_RUN_ARM64" -eq 1 ]; then
    echo "[M6 gate] Checking --unwind=table PC-range LSDA unwinding on ARM64..."
    cc -c -O2 -fno-omit-frame-pointer runtime/pir_rt.c -o "$TMP_DIR/rt_tw.o"
    TW_OK=1
    for t in tests/hir_m4_exec/06_exc_multiframe_cleanup_resume.pir tests/hir_m4_exec/07_exc_nested_and_loop_lifo.pir tests/hir_m4_exec/08_exc_void_and_indirect_invoke.pir tests/hir_m4_exec/17_v1_m3_multiret_and_attrs.pir tests/hir_m4_exec/26_exc_table_dom_exec.pir; do
        set +e
        "$BIN" --interp --target="$A64_TARGET" "$t" >/dev/null 2>&1
        tw_exp=$?
        set -e
        "$BIN" --target="$A64_TARGET" --unwind=table -O2 -c "$t" -o "$TMP_DIR/tw.o"
        cc "$TMP_DIR/tw.o" "$TMP_DIR/rt_tw.o" -lm -o "$TMP_DIR/tw.exe"
        set +e
        "$TMP_DIR/tw.exe" >/dev/null 2>&1
        tw_got=$?
        set -e
        if [ "$tw_got" != "$tw_exp" ]; then
            echo "FAIL: --unwind=table mismatch on $t (exp=$tw_exp got=$tw_got)"
            TW_OK=0
        fi
    done
    if [ "$TW_OK" -eq 1 ]; then
        echo "  TABLE-UNWIND ARM64 PASS"
        PASS=$((PASS + 1))
    else
        FAIL=$((FAIL + 1))
    fi
fi

echo "[M6 gate] Summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
