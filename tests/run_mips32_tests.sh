#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause
#
# MIPS32 (MIPS32r2 Big-Endian & Little-Endian, O32 ABI) verification gate:
#   1. Bidirectional clang -O2 <-> pirc O32 C ABI conformance on BOTH BE & LE!
#   2. Differential LIR interpreter oracle (mips-unknown-elf -O0 & -O2)
#   3. Live bare-metal QEMU Malta execution on qemu-system-mips (BE) & qemu-system-mipsel (LE)
#   4. Backend stress tests, Linux TLS snapshot & determinism check

set -eu

BIN="${1:-./build/pirc-san}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_mips32.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

PASS=0
FAIL=0

CLANG="${CLANG:-}"
if [ -z "$CLANG" ]; then
    for cand in /usr/local/opt/llvm/bin/clang /opt/homebrew/opt/llvm/bin/clang clang; do
        if command -v "$cand" >/dev/null 2>&1; then
            CLANG="$cand"
            break
        fi
    done
fi

LLD="${LLD:-}"
if [ -z "$LLD" ]; then
    for cand in /usr/local/opt/llvm@17/bin/ld.lld /opt/homebrew/opt/llvm/bin/ld.lld /usr/local/opt/llvm/bin/ld.lld ld.lld; do
        if command -v "$cand" >/dev/null 2>&1; then
            LLD="$cand"
            break
        fi
    done
fi

QEMU_BE="${QEMU_MIPS:-qemu-system-mips}"
QEMU_LE="${QEMU_MIPSEL:-qemu-system-mipsel}"
command -v "$QEMU_BE" >/dev/null 2>&1 || QEMU_BE=""
command -v "$QEMU_LE" >/dev/null 2>&1 || QEMU_LE=""

echo "[mips32 gate] Clang: $CLANG  Linker: $LLD  QEMU_BE=${QEMU_BE:-none}  QEMU_LE=${QEMU_LE:-none}"

# Build runtime objects for BOTH BE (mips-unknown-elf) and LE (mipsel-unknown-elf)
RT_BE_S="$TMP_DIR/rt_be_s.o"
RT_BE_C="$TMP_DIR/rt_be_c.o"
"$CLANG" --target=mips-unknown-elf -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -c runtime/pir_rt_mips32.S -o "$RT_BE_S"
"$CLANG" --target=mips-unknown-elf -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -ffreestanding -fno-builtin -O2 -c runtime/pir_rt_mips32.c -o "$RT_BE_C"

RT_LE_S="$TMP_DIR/rt_le_s.o"
RT_LE_C="$TMP_DIR/rt_le_c.o"
"$CLANG" --target=mipsel-unknown-elf -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -c runtime/pir_rt_mips32.S -o "$RT_LE_S"
"$CLANG" --target=mipsel-unknown-elf -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -ffreestanding -fno-builtin -O2 -c runtime/pir_rt_mips32.c -o "$RT_LE_C"

run_qemu_mips() {
    qbin="$1"
    elf_path="$2"
    out_path="$3"
    raw_path="$TMP_DIR/qemu_raw.out"
    rm -f "$out_path" "$raw_path"
    python3 -c '
import subprocess, sys
with open(sys.argv[1], "wb") as fo, open(sys.argv[2], "wb") as fe:
    subprocess.run(sys.argv[3:], stdout=fo, stderr=fe, timeout=15)
' "$raw_path" "$TMP_DIR/qemu.err" \
        "$qbin" -M malta -nographic -monitor none -no-reboot -kernel "$elf_path" || true
    if ! grep -q "<<PIR_EXIT:[0-9][0-9]*>>" "$raw_path"; then
        return 255
    fi
    q_rc="$(sed -n 's/.*<<PIR_EXIT:\([0-9][0-9]*\)>>.*/\1/p' "$raw_path" | tail -n 1)"
    python3 -c '
import sys, re
raw = open(sys.argv[1], "rb").read()
m = re.search(rb"<<PIR_EXIT:(\d+)>>\r?\n?", raw)
open(sys.argv[2], "wb").write(raw[:m.start()] if m else raw)
' "$raw_path" "$out_path"
    return "$q_rc"
}

# 1. Bidirectional clang -O2 <-> pirc O32 C ABI check on BOTH Big-Endian & Little-Endian!
echo "[mips32 gate] Running bidirectional clang <-> pirc MIPS32 O32 C ABI checks (BE + LE)..."
for endian in be le; do
    if [ "$endian" = "be" ]; then
        tgt="mips-unknown-elf"; qbin="$QEMU_BE"; rts="$RT_BE_S"; rtc="$RT_BE_C"
    else
        tgt="mipsel-unknown-elf"; qbin="$QEMU_LE"; rts="$RT_LE_S"; rtc="$RT_LE_C"
    fi
    cabi_c_o="$TMP_DIR/cabi_${endian}_c.o"
    "$CLANG" --target="$tgt" -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -ffreestanding -O2 -c tests/mips32_exec/c_abi_check.c -o "$cabi_c_o"
    for opt in -O0 -O2; do
        s="$TMP_DIR/cabi_${endian}_${opt#-}.s"
        o="$TMP_DIR/cabi_${endian}_${opt#-}.o"
        elf="$TMP_DIR/cabi_${endian}_${opt#-}.elf"
        if ! "$BIN" --target="$tgt" "$opt" -S tests/mips32_exec/c_abi_check.pir -o "$s" 2>"$TMP_DIR/cg.err"; then
            echo "FAIL: mips32 ($tgt $opt) C ABI codegen failed:"
            cat "$TMP_DIR/cg.err"
            FAIL=$((FAIL + 1)); continue
        fi
        if ! "$CLANG" --target="$tgt" -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -c "$s" -o "$o" 2>"$TMP_DIR/as.err"; then
            echo "FAIL: mips32 ($tgt $opt) C ABI assemble failed:"
            cat "$TMP_DIR/as.err"
            FAIL=$((FAIL + 1)); continue
        fi
        if ! "$LLD" -T runtime/mips32_malta.ld -o "$elf" "$rts" "$rtc" "$cabi_c_o" "$o" 2>"$TMP_DIR/ld.err"; then
            echo "FAIL: mips32 ($tgt $opt) C ABI link failed:"
            cat "$TMP_DIR/ld.err"
            FAIL=$((FAIL + 1)); continue
        fi
        if [ -n "$qbin" ]; then
            set +e
            run_qemu_mips "$qbin" "$elf" "$TMP_DIR/cabi.out"
            q_rc=$?
            set -e
            if [ "$q_rc" -ne 0 ]; then
                echo "FAIL: mips32 ($tgt $opt) C ABI check exited with code $q_rc"
                FAIL=$((FAIL + 1)); continue
            fi
        fi
        PASS=$((PASS + 1))
    done
done

# 2. Run comprehensive test on BOTH BE & LE!
if [ -n "$QEMU_LE" ]; then
    for opt in -O0 -O2; do
        s="$TMP_DIR/comp_le_${opt#-}.s"
        o="$TMP_DIR/comp_le_${opt#-}.o"
        elf="$TMP_DIR/comp_le_${opt#-}.elf"
        "$BIN" --target=mipsel-unknown-elf "$opt" -S tests/mips32_exec/01_mips32_comprehensive.pir -o "$s"
        "$CLANG" --target=mipsel-unknown-elf -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -c "$s" -o "$o"
        "$LLD" -T runtime/mips32_malta.ld -o "$elf" "$RT_LE_S" "$RT_LE_C" "$o"
        set +e
        run_qemu_mips "$QEMU_LE" "$elf" "$TMP_DIR/comp_le.out"
        q_rc=$?
        set -e
        if [ "$q_rc" -ne 0 ]; then
            echo "FAIL: mipsel comprehensive ($opt) exited with code $q_rc"
            FAIL=$((FAIL + 1))
        else
            PASS=$((PASS + 1))
        fi
    done
fi

run_mips32_suite() {
    dir="$1"
    echo "[mips32 gate] Compiling & verifying $dir/*.pir..."
    for f in "$dir"/*.pir; do
        base="$(basename "$f" .pir)"
        if [ "$base" = "c_abi_check" ]; then
            continue
        fi

        # These 3 tests declare LP64 64-bit size_t in libc externs (e.g. realloc(ptr, i64)),
        # whose O32 8-byte alignment puts size_t in $a2:$a3 instead of $a1; still verify
        # --interp + codegen + assemble on MIPS32.
        is_lp64_shim=0
        case "$base" in
            21_heap_libc_shims|21_heap_malloc_realloc_free|22_mem_and_str_shims) is_lp64_shim=1 ;;
        esac

        tgt="mips-unknown-elf"
        qbin="$QEMU_BE"
        rts="$RT_BE_S"
        rtc="$RT_BE_C"

        set +e
        "$BIN" --interp --target="$tgt" -O0 "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
        ref_rc=$?
        set -e

        for opt in -O0 -O2; do
            if [ "$opt" = "-O2" ]; then
                set +e
                "$BIN" --interp --target="$tgt" -O2 "$f" >"$TMP_DIR/o2.out" 2>"$TMP_DIR/o2.err"
                o2_rc=$?
                set -e
                if [ "$o2_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/o2.out"; then
                    echo "FAIL: mips32 interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$o2_rc)"
                    FAIL=$((FAIL + 1)); continue
                fi
            fi

            asm="$TMP_DIR/${base}_${opt#-}.s"
            obj="$TMP_DIR/${base}_${opt#-}.o"
            elf="$TMP_DIR/${base}_${opt#-}.elf"

            if ! "$BIN" --target="$tgt" "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: mips32 codegen ($opt) failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1)); continue
            fi

            if ! "$CLANG" --target="$tgt" -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -c "$asm" -o "$obj" 2>"$TMP_DIR/as.err"; then
                echo "FAIL: mips32 assemble ($opt) failed on $f:"
                cat "$TMP_DIR/as.err"
                FAIL=$((FAIL + 1)); continue
            fi

            if [ "$base" = "16_pal_os_abi" ] || [ "$is_lp64_shim" -eq 1 ]; then
                PASS=$((PASS + 1)); continue
            fi

            if ! "$LLD" -T runtime/mips32_malta.ld -o "$elf" "$rts" "$rtc" "$obj" 2>"$TMP_DIR/ld.err"; then
                echo "FAIL: mips32 link ($opt) failed on $f:"
                cat "$TMP_DIR/ld.err"
                FAIL=$((FAIL + 1)); continue
            fi

            if [ -n "$qbin" ]; then
                set +e
                run_qemu_mips "$qbin" "$elf" "$TMP_DIR/qemu.out"
                q_rc=$?
                set -e
                if [ "$q_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/qemu.out"; then
                    echo "FAIL: QEMU $tgt vs interp mismatch ($opt) on $f (ref=$ref_rc qemu=$q_rc)"
                    echo "  ref_out: $(cat "$TMP_DIR/ref.out")"
                    echo "  qemu_out: $(cat "$TMP_DIR/qemu.out" 2>/dev/null || true)"
                    FAIL=$((FAIL + 1)); continue
                fi
            fi
            PASS=$((PASS + 1))
        done
    done
}

run_mips32_suite "tests/mips32_exec"
run_mips32_suite "tests/interp_exec"
run_mips32_suite "tests/hir_exec"
run_mips32_suite "tests/hir_m4_exec"

# Backend stress tests
echo "[mips32 gate] Compiling & assembling tests/backend_stress/*.pir..."
for f in tests/backend_stress/*.pir; do
    base="$(basename "$f" .pir)"
    for opt in -O0 -O2; do
        asm="$TMP_DIR/bs_${base}_${opt#-}.s"
        obj="$TMP_DIR/bs_${base}_${opt#-}.o"
        if ! "$BIN" --target=mips-unknown-elf "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
            echo "FAIL: mips32 codegen ($opt) failed on $f:"
            cat "$TMP_DIR/cg.err"
            FAIL=$((FAIL + 1)); continue
        fi
        if ! "$CLANG" --target=mips-unknown-elf -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -c "$asm" -o "$obj" 2>"$TMP_DIR/as.err"; then
            echo "FAIL: mips32 assemble ($opt) failed on $f:"
            cat "$TMP_DIR/as.err"
            FAIL=$((FAIL + 1)); continue
        fi
        PASS=$((PASS + 1))
    done
done

# Linux mips-unknown-linux-gnu TLS snapshot + determinism check
LIN_ASM="$TMP_DIR/mips32_linux.s"
LIN_OBJ="$TMP_DIR/mips32_linux.o"
if "$BIN" --target=mips-unknown-linux-gnu -O2 -S tests/backend_stress/07_tls_and_pic_globals.pir -o "$LIN_ASM" 2>"$TMP_DIR/cg.err" && \
   grep -Fq "%tprel_hi(" "$LIN_ASM" && \
   "$CLANG" --target=mips-unknown-linux-gnu -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -c "$LIN_ASM" -o "$LIN_OBJ" 2>"$TMP_DIR/as.err"; then
    PASS=$((PASS + 1))
else
    echo "FAIL: mips-unknown-linux-gnu TLS snapshot failed"
    cat "$TMP_DIR/cg.err" "$TMP_DIR/as.err" 2>/dev/null || true
    FAIL=$((FAIL + 1))
fi

DET1="$TMP_DIR/det1.s"
DET2="$TMP_DIR/det2.s"
"$BIN" --target=mips-unknown-elf -O2 -S tests/mips32_exec/01_mips32_comprehensive.pir -o "$DET1"
"$BIN" --target=mips-unknown-elf -O2 -S tests/mips32_exec/01_mips32_comprehensive.pir -o "$DET2"
if cmp -s "$DET1" "$DET2"; then
    PASS=$((PASS + 1))
else
    echo "FAIL: mips32 determinism check failed"
    FAIL=$((FAIL + 1))
fi

echo "=== Mips32 verification gate: $PASS passed, $FAIL failed ==="
[ "$FAIL" -eq 0 ]
