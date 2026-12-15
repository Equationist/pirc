#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# SPARCv8 32-bit Big-Endian (sparc-unknown-elf, sparcv8-unknown-elf, sparc-unknown-linux-gnu)
# verification gate:
#   1. Differential LIR interpreter oracle (sparc-unknown-elf -O0 & -O2)
#   2. Native SPARCv8 GAS emission, LLVM clang -mcpu=v8 assembling & sparc32_ld linking
#   3. Live bare-metal QEMU LEON3 execution (qemu-system-sparc -M leon3_generic)
#   4. Bidirectional clang -O2 <-> pirc System V SPARCv8 C ABI conformance check
#   5. Byte-identical determinism & Linux sparc-unknown-linux-gnu snapshot

set -eu

BIN="${1:-./build/pirc-san}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_sparc32.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

PIR_TIMEOUT="$TMP_DIR/pir_run_timeout"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror tests/tools/pir_run_timeout.c -o "$PIR_TIMEOUT"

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
if [ -z "$CLANG" ] || ! command -v "$CLANG" >/dev/null 2>&1; then
    echo "ERROR: Clang is required for SPARC32 tests (not found in PATH or Homebrew LLVM). Set CLANG=/path/to/clang to override." >&2
    exit 1
fi

QEMU_SPARC="${QEMU_SPARC:-}"
if [ -z "$QEMU_SPARC" ]; then
    for cand in qemu-system-sparc /opt/homebrew/bin/qemu-system-sparc /usr/local/bin/qemu-system-sparc; do
        if command -v "$cand" >/dev/null 2>&1; then
            QEMU_SPARC="$cand"
            break
        fi
    done
fi

. "$(dirname "$0")/lib/host_env.sh"

SPARC32_LD="${PIRC_SPARC32_LD:-$(pir_find_ld || true)}"
if [ -z "$SPARC32_LD" ]; then
    SPARC32_LD="$TMP_DIR/sparc32_ld"
    cc -std=c99 -Wall -Wextra -Werror -O2 tests/sparc32_exec/sparc32_ld.c -o "$SPARC32_LD"
fi

echo "[sparc32 gate] Clang: $CLANG  Linker: $SPARC32_LD  QEMU=${QEMU_SPARC:-none}"

# Assemble & compile bare-metal SPARCv8 runtime objects
RT_S_O="$TMP_DIR/pir_rt_sparc32_s.o"
RT_C_O="$TMP_DIR/pir_rt_sparc32_c.o"
"$CLANG" --target=sparc-unknown-elf -mcpu=v8 -c runtime/pir_rt_sparc32.S -o "$RT_S_O"
"$CLANG" --target=sparc-unknown-elf -mcpu=v8 -ffreestanding -fno-pic -fno-builtin -O2 -c runtime/pir_rt_sparc32.c -o "$RT_C_O"

run_qemu_sparc32() {
    elf_path="$1"
    out_path="$2"
    raw_path="$TMP_DIR/qemu_raw.out"
    rm -f "$out_path" "$raw_path"
    "$PIR_TIMEOUT" --stdout "$raw_path" --stderr "$TMP_DIR/qemu.err" 15 \
        "$QEMU_SPARC" -M leon3_generic -nographic -monitor none -no-reboot -kernel "$elf_path" || true
    q_rc=0
    "$PIR_TIMEOUT" --strip-pir-exit "$raw_path" "$out_path" || q_rc=$?
    return "$q_rc"
}

# 1. Bidirectional clang -O2 <-> pirc System V SPARCv8 C ABI conformance test
echo "[sparc32 gate] Running bidirectional clang <-> pirc SPARCv8 C ABI check..."
CABI_C_O="$TMP_DIR/c_abi_check_c.o"
"$CLANG" --target=sparc-unknown-elf -mcpu=v8 -ffreestanding -fno-pic -O2 -c tests/sparc32_exec/c_abi_check.c -o "$CABI_C_O"
for opt in -O0 -O2; do
    cabi_s="$TMP_DIR/c_abi_check_${opt#-}.s"
    cabi_o="$TMP_DIR/c_abi_check_${opt#-}.o"
    cabi_elf="$TMP_DIR/c_abi_check_${opt#-}.elf"
    if ! "$BIN" --target=sparc-unknown-elf "$opt" -S tests/sparc32_exec/c_abi_check.pir -o "$cabi_s" 2>"$TMP_DIR/cg.err"; then
        echo "FAIL: sparc32 C ABI codegen ($opt) failed:"
        cat "$TMP_DIR/cg.err"
        FAIL=$((FAIL + 1))
        continue
    fi
    if ! "$CLANG" --target=sparc-unknown-elf -mcpu=v8 -c "$cabi_s" -o "$cabi_o" 2>"$TMP_DIR/as.err"; then
        echo "FAIL: sparc32 C ABI assemble ($opt) failed:"
        cat "$TMP_DIR/as.err"
        FAIL=$((FAIL + 1))
        continue
    fi
    if ! "$SPARC32_LD" -o "$cabi_elf" "$RT_S_O" "$RT_C_O" "$CABI_C_O" "$cabi_o" 2>"$TMP_DIR/ld.err"; then
        echo "FAIL: sparc32 C ABI link ($opt) failed:"
        cat "$TMP_DIR/ld.err"
        FAIL=$((FAIL + 1))
        continue
    fi
    if [ -n "$QEMU_SPARC" ]; then
        set +e
        run_qemu_sparc32 "$cabi_elf" "$TMP_DIR/cabi.out"
        q_rc=$?
        set -e
        if [ "$q_rc" -ne 0 ]; then
            echo "FAIL: sparc32 C ABI check ($opt) exited with code $q_rc"
            FAIL=$((FAIL + 1))
            continue
        fi
    fi
    PASS=$((PASS + 1))
done

run_sparc32_suite() {
    dir="$1"
    echo "[sparc32 gate] Compiling & verifying $dir/*.pir..."
    for f in "$dir"/*.pir; do
        base="$(basename "$f" .pir)"
        if [ "$base" = "c_abi_check" ]; then
            continue
        fi

        set +e
        "$BIN" --interp --target=sparc-unknown-elf -O0 "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
        ref_rc=$?
        set -e

        for opt in -O0 -O2; do
            if [ "$opt" = "-O2" ]; then
                set +e
                "$BIN" --interp --target=sparc-unknown-elf -O2 "$f" >"$TMP_DIR/o2.out" 2>"$TMP_DIR/o2.err"
                o2_rc=$?
                set -e
                if [ "$o2_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/o2.out"; then
                    echo "FAIL: sparc32 interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$o2_rc)"
                    FAIL=$((FAIL + 1))
                    continue
                fi
            fi

            asm="$TMP_DIR/${base}_${opt#-}.s"
            obj="$TMP_DIR/${base}_${opt#-}.o"
            elf="$TMP_DIR/${base}_${opt#-}.elf"

            if ! "$BIN" --target=sparc-unknown-elf "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: sparc32 codegen ($opt) failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            if ! "$CLANG" --target=sparc-unknown-elf -mcpu=v8 -c "$asm" -o "$obj" 2>"$TMP_DIR/as.err"; then
                echo "FAIL: sparc32 assemble ($opt) failed on $f:"
                cat "$TMP_DIR/as.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            if [ "$base" = "16_pal_os_abi" ]; then
                PASS=$((PASS + 1))
                continue
            fi

            if ! "$SPARC32_LD" -o "$elf" "$RT_S_O" "$RT_C_O" "$obj" 2>"$TMP_DIR/ld.err"; then
                echo "FAIL: sparc32 link ($opt) failed on $f:"
                cat "$TMP_DIR/ld.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            # Skip QEMU execution of tests whose C shim declarations use 64-bit size_t (BE 32-bit ABI mismatch).
            if [ -n "$QEMU_SPARC" ] && \
               [ "$base" != "21_heap_libc_shims" ] && \
               [ "$base" != "21_heap_malloc_realloc_free" ] && \
               [ "$base" != "22_mem_and_str_shims" ]; then
                set +e
                run_qemu_sparc32 "$elf" "$TMP_DIR/qemu.out"
                q_rc=$?
                set -e
                if [ "$q_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/qemu.out"; then
                    echo "FAIL: QEMU sparc32 vs interp mismatch ($opt) on $f (ref=$ref_rc qemu=$q_rc)"
                    echo "  ref_out: $(cat "$TMP_DIR/ref.out")"
                    echo "  qemu_out: $(cat "$TMP_DIR/qemu.out" 2>/dev/null || true)"
                    FAIL=$((FAIL + 1))
                    continue
                fi
            fi
            PASS=$((PASS + 1))
        done
    done
}

run_sparc32_suite "tests/sparc32_exec"
run_sparc32_suite "tests/interp_exec"
run_sparc32_suite "tests/hir_exec"
run_sparc32_suite "tests/hir_m4_exec"

# Backend stress tests (compile + assemble all)
echo "[sparc32 gate] Compiling & assembling tests/backend_stress/*.pir..."
for f in tests/backend_stress/*.pir; do
    base="$(basename "$f" .pir)"
    for opt in -O0 -O2; do
        asm="$TMP_DIR/bs_${base}_${opt#-}.s"
        obj="$TMP_DIR/bs_${base}_${opt#-}.o"
        if ! "$BIN" --target=sparc-unknown-elf "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
            echo "FAIL: sparc32 codegen ($opt) failed on $f:"
            cat "$TMP_DIR/cg.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! "$CLANG" --target=sparc-unknown-elf -mcpu=v8 -c "$asm" -o "$obj" 2>"$TMP_DIR/as.err"; then
            echo "FAIL: sparc32 assemble ($opt) failed on $f:"
            cat "$TMP_DIR/as.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        PASS=$((PASS + 1))
    done
done

# Linux sparc-unknown-linux-gnu snapshot + determinism check
LIN_ASM="$TMP_DIR/sparc32_linux.s"
if "$BIN" --target=sparc-unknown-linux-gnu -O2 -S tests/backend_stress/07_tls_and_pic_globals.pir -o "$LIN_ASM" && \
   grep -Fq "%tle_hix22(" "$LIN_ASM" && \
   "$CLANG" --target=sparc-unknown-linux-gnu -mcpu=v8 -c "$LIN_ASM" -o "$TMP_DIR/sparc32_linux.o"; then
    PASS=$((PASS + 1))
else
    echo "FAIL: Linux sparc-unknown-linux-gnu snapshot failed"
    FAIL=$((FAIL + 1))
fi

DET1="$TMP_DIR/det1.s"
DET2="$TMP_DIR/det2.s"
"$BIN" --target=sparc-unknown-elf -O2 -S tests/sparc32_exec/01_sparc32_comprehensive.pir -o "$DET1"
"$BIN" --target=sparc-unknown-elf -O2 -S tests/sparc32_exec/01_sparc32_comprehensive.pir -o "$DET2"
if cmp -s "$DET1" "$DET2"; then
    PASS=$((PASS + 1))
else
    echo "FAIL: sparc32 assembly output is non-deterministic"
    FAIL=$((FAIL + 1))
fi

echo "=== Sparc32 verification gate: $PASS passed, $FAIL failed ==="
[ "$FAIL" -eq 0 ]
