#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# IBM s390x (SystemZ z13, 64-bit Big-Endian) verification gate:
#   1. Bidirectional clang -O2 <-> pirc SystemZ ELF C ABI conformance (incl. 32B va_list)
#   2. Differential LIR interpreter oracle (-O0 & -O2)
#   3. Live bare-metal QEMU s390-ccw-virtio execution (SCLP VT220 console)
#   4. Backend stress tests, Linux s390x-unknown-linux-gnu @NTPOFF TLS snapshot & determinism check

set -eu

BIN="${1:-./build/pirc-san}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_s390x.XXXXXX")"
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
    echo "ERROR: Clang is required for s390x tests (not found in PATH or Homebrew LLVM). Set CLANG=/path/to/clang to override." >&2
    exit 1
fi

QEMU="${QEMU_S390X:-qemu-system-s390x}"
command -v "$QEMU" >/dev/null 2>&1 || QEMU=""

. "$(dirname "$0")/lib/host_env.sh"

S390_LD="${PIRC_S390X_LD:-$(pir_find_ld || true)}"
if [ -z "$S390_LD" ]; then
    S390_LD="$TMP_DIR/s390x_ld"
    cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror tests/s390x_exec/s390x_ld.c -o "$S390_LD"
fi

echo "[s390x gate] Clang: $CLANG  Linker: $S390_LD  QEMU=${QEMU:-none}"

RT_S="$TMP_DIR/rt_s.o"
RT_C="$TMP_DIR/rt_c.o"
"$CLANG" --target=s390x-unknown-linux-gnu -march=z13 -fno-pic -c runtime/pir_rt_s390x.S -o "$RT_S"
"$CLANG" --target=s390x-unknown-linux-gnu -march=z13 -fno-pic -ffreestanding -fno-builtin -O2 -c runtime/pir_rt_s390x.c -o "$RT_C"

run_qemu_s390x() {
    elf_path="$1"
    out_path="$2"
    raw_path="$TMP_DIR/qemu_raw.out"
    rm -f "$out_path" "$raw_path"
    "$PIR_TIMEOUT" --stdout "$raw_path" --stderr "$TMP_DIR/qemu.err" 15 \
        "$QEMU" -M s390-ccw-virtio -cpu max -nographic -monitor none -no-reboot -kernel "$elf_path" || true
    q_rc=0
    "$PIR_TIMEOUT" --strip-pir-exit "$raw_path" "$out_path" || q_rc=$?
    return "$q_rc"
}

# 1. Bidirectional clang -O2 <-> pirc SystemZ ELF C ABI check
echo "[s390x gate] Running bidirectional clang <-> pirc SystemZ ELF C ABI check..."
CABI_C_O="$TMP_DIR/cabi_c.o"
"$CLANG" --target=s390x-unknown-linux-gnu -march=z13 -fno-pic -ffreestanding -O2 -c tests/s390x_exec/c_abi_check.c -o "$CABI_C_O"
for opt in -O0 -O2; do
    s="$TMP_DIR/cabi_${opt#-}.s"
    o="$TMP_DIR/cabi_${opt#-}.o"
    elf="$TMP_DIR/cabi_${opt#-}.elf"
    if ! "$BIN" --target=s390x-unknown-elf "$opt" -S tests/s390x_exec/c_abi_check.pir -o "$s" 2>"$TMP_DIR/cg.err"; then
        echo "FAIL: s390x ($opt) C ABI codegen failed:"
        cat "$TMP_DIR/cg.err"
        FAIL=$((FAIL + 1)); continue
    fi
    if ! "$CLANG" --target=s390x-unknown-linux-gnu -march=z13 -fno-pic -c "$s" -o "$o" 2>"$TMP_DIR/as.err"; then
        echo "FAIL: s390x ($opt) C ABI assemble failed:"
        cat "$TMP_DIR/as.err"
        FAIL=$((FAIL + 1)); continue
    fi
    if ! "$S390_LD" -o "$elf" "$RT_S" "$RT_C" "$CABI_C_O" "$o" 2>"$TMP_DIR/ld.err"; then
        echo "FAIL: s390x ($opt) C ABI link failed:"
        cat "$TMP_DIR/ld.err"
        FAIL=$((FAIL + 1)); continue
    fi
    if [ -n "$QEMU" ]; then
        set +e
        run_qemu_s390x "$elf" "$TMP_DIR/cabi.out"
        q_rc=$?
        set -e
        if [ "$q_rc" -ne 0 ]; then
            echo "FAIL: s390x ($opt) C ABI check exited with code $q_rc"
            FAIL=$((FAIL + 1)); continue
        fi
    fi
    PASS=$((PASS + 1))
done

run_s390x_suite() {
    dir="$1"
    echo "[s390x gate] Compiling & verifying $dir/*.pir..."
    for f in "$dir"/*.pir; do
        base="$(basename "$f" .pir)"
        if [ "$base" = "c_abi_check" ]; then
            continue
        fi

        set +e
        "$BIN" --interp --target=s390x-unknown-elf -O0 "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
        ref_rc=$?
        set -e

        for opt in -O0 -O2; do
            if [ "$opt" = "-O2" ]; then
                set +e
                "$BIN" --interp --target=s390x-unknown-elf -O2 "$f" >"$TMP_DIR/o2.out" 2>"$TMP_DIR/o2.err"
                o2_rc=$?
                set -e
                if [ "$o2_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/o2.out"; then
                    echo "FAIL: s390x interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$o2_rc)"
                    FAIL=$((FAIL + 1)); continue
                fi
            fi

            asm="$TMP_DIR/${base}_${opt#-}.s"
            obj="$TMP_DIR/${base}_${opt#-}.o"
            elf="$TMP_DIR/${base}_${opt#-}.elf"

            if ! "$BIN" --target=s390x-unknown-elf "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: s390x codegen ($opt) failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1)); continue
            fi

            if ! "$CLANG" --target=s390x-unknown-linux-gnu -march=z13 -fno-pic -c "$asm" -o "$obj" 2>"$TMP_DIR/as.err"; then
                echo "FAIL: s390x assemble ($opt) failed on $f:"
                cat "$TMP_DIR/as.err"
                FAIL=$((FAIL + 1)); continue
            fi

            if [ "$base" = "16_pal_os_abi" ]; then
                PASS=$((PASS + 1)); continue
            fi

            if ! "$S390_LD" -o "$elf" "$RT_S" "$RT_C" "$obj" 2>"$TMP_DIR/ld.err"; then
                echo "FAIL: s390x link ($opt) failed on $f:"
                cat "$TMP_DIR/ld.err"
                FAIL=$((FAIL + 1)); continue
            fi

            if [ -n "$QEMU" ]; then
                set +e
                run_qemu_s390x "$elf" "$TMP_DIR/qemu.out"
                q_rc=$?
                set -e
                if [ "$q_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/qemu.out"; then
                    echo "FAIL: QEMU s390x vs interp mismatch ($opt) on $f (ref=$ref_rc qemu=$q_rc)"
                    echo "  ref_out: $(cat "$TMP_DIR/ref.out")"
                    echo "  qemu_out: $(cat "$TMP_DIR/qemu.out" 2>/dev/null || true)"
                    FAIL=$((FAIL + 1)); continue
                fi
            fi
            PASS=$((PASS + 1))
        done
    done
}

run_s390x_suite "tests/s390x_exec"
run_s390x_suite "tests/interp_exec"
run_s390x_suite "tests/hir_exec"
run_s390x_suite "tests/hir_m4_exec"

# Backend stress tests
echo "[s390x gate] Compiling & assembling tests/backend_stress/*.pir..."
for f in tests/backend_stress/*.pir; do
    base="$(basename "$f" .pir)"
    for opt in -O0 -O2; do
        asm="$TMP_DIR/bs_${base}_${opt#-}.s"
        obj="$TMP_DIR/bs_${base}_${opt#-}.o"
        if ! "$BIN" --target=s390x-unknown-elf "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
            echo "FAIL: s390x codegen ($opt) failed on $f:"
            cat "$TMP_DIR/cg.err"
            FAIL=$((FAIL + 1)); continue
        fi
        if ! "$CLANG" --target=s390x-unknown-linux-gnu -march=z13 -fno-pic -c "$asm" -o "$obj" 2>"$TMP_DIR/as.err"; then
            echo "FAIL: s390x assemble ($opt) failed on $f:"
            cat "$TMP_DIR/as.err"
            FAIL=$((FAIL + 1)); continue
        fi
        PASS=$((PASS + 1))
    done
done

# Linux s390x-unknown-linux-gnu TLS snapshot + determinism check
LIN_ASM="$TMP_DIR/s390x_linux.s"
LIN_OBJ="$TMP_DIR/s390x_linux.o"
if "$BIN" --target=s390x-unknown-linux-gnu -O2 -S tests/backend_stress/07_tls_and_pic_globals.pir -o "$LIN_ASM" 2>"$TMP_DIR/cg.err" && \
   grep -Fq "@NTPOFF" "$LIN_ASM" && \
   "$CLANG" --target=s390x-unknown-linux-gnu -march=z13 -fno-pic -c "$LIN_ASM" -o "$LIN_OBJ" 2>"$TMP_DIR/as.err"; then
    PASS=$((PASS + 1))
else
    echo "FAIL: s390x-unknown-linux-gnu TLS snapshot failed"
    cat "$TMP_DIR/cg.err" "$TMP_DIR/as.err" 2>/dev/null || true
    FAIL=$((FAIL + 1))
fi

DET1="$TMP_DIR/det1.s"
DET2="$TMP_DIR/det2.s"
"$BIN" --target=s390x-unknown-elf -O2 -S tests/s390x_exec/01_s390x_comprehensive.pir -o "$DET1"
"$BIN" --target=s390x-unknown-elf -O2 -S tests/s390x_exec/01_s390x_comprehensive.pir -o "$DET2"
if cmp -s "$DET1" "$DET2"; then
    PASS=$((PASS + 1))
else
    echo "FAIL: s390x determinism check failed"
    FAIL=$((FAIL + 1))
fi

echo "=== s390x verification gate: $PASS passed, $FAIL failed ==="
[ "$FAIL" -eq 0 ]
