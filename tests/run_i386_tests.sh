#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause
#
# x86 32-bit (i386 / SysV cdecl + SSE2 scalar FP + x87 st(0) returns) verification gate:
#   1. Differential LIR interpreter oracle (i386-unknown-elf -O0 & -O2)
#   2. Native i386 assembly emission, LLVM-MC assembling (.o), & ld.lld ELF32 linking
#   3. Bidirectional clang (-O2) <-> pirc SysV i386 C ABI conformance live on QEMU
#   4. Byte-identical determinism & Linux i686-unknown-linux-gnu ELF32 snapshot
#   5. Full QEMU bare-metal Multiboot1 differential execution (qemu-system-i386)

set -eu

BIN="${1:-./build/pirc-san}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_i386.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

PASS=0
FAIL=0

# Locate i386-capable clang assembler/compiler
I386CC="${PIRC_I386_CC:-}"
if [ -z "$I386CC" ]; then
    for cand in /opt/homebrew/opt/llvm/bin/clang /usr/local/opt/llvm/bin/clang /usr/local/opt/llvm@17/bin/clang clang; do
        if command -v "$cand" >/dev/null 2>&1 && \
           printf '.text\nret\n' | "$cand" --target=i386-unknown-elf -march=pentium4 -x assembler -c - -o "$TMP_DIR/probe.o" 2>/dev/null; then
            I386CC="$cand"
            break
        fi
    done
fi

# Locate ld.lld for bare-metal i386 ELF32 linking
I386LD="${PIRC_I386_LD:-}"
if [ -z "$I386LD" ]; then
    for cand in /opt/homebrew/opt/llvm/bin/ld.lld /opt/homebrew/opt/lld/bin/ld.lld /usr/local/opt/llvm/bin/ld.lld /usr/local/opt/llvm@17/bin/ld.lld ld.lld; do
        if command -v "$cand" >/dev/null 2>&1; then
            I386LD="$cand"
            break
        fi
    done
fi

# Locate qemu-system-i386 (optional live execution)
QEMU_I386="${QEMU_I386:-}"
if [ -z "$QEMU_I386" ]; then
    for cand in qemu-system-i386 /opt/homebrew/bin/qemu-system-i386 /usr/local/bin/qemu-system-i386; do
        if command -v "$cand" >/dev/null 2>&1; then
            QEMU_I386="$cand"
            break
        fi
    done
fi

echo "[i386 gate] Toolchain: CC=${I386CC:-none} LD=${I386LD:-none} QEMU=${QEMU_I386:-none}"

# Build bare-metal i386 Multiboot1 runtime objects
RT_OBJS=""
if [ -n "$I386CC" ] && [ -n "$I386LD" ]; then
    if "$I386CC" --target=i386-unknown-elf -march=pentium4 -c runtime/pir_rt_i386.S -o "$TMP_DIR/pir_rt_i386_s.o" && \
       "$I386CC" --target=i386-unknown-elf -march=pentium4 -ffreestanding -O2 -c runtime/pir_rt_i386.c -o "$TMP_DIR/pir_rt_i386_c.o"; then
        RT_OBJS="$TMP_DIR/pir_rt_i386_s.o $TMP_DIR/pir_rt_i386_c.o"
    else
        echo "FAIL: failed to compile i386 bare-metal runtime"
        FAIL=$((FAIL + 1))
    fi
fi

run_qemu_i386() {
    elf_path="$1"
    out_path="$2"
    rc_path="$3"
    rm -f "$out_path" "$rc_path"
    "$QEMU_I386" -cpu max -m 32M -display none -monitor none -serial none -nic none \
        -chardev "file,id=pout,path=$out_path" -device isa-debugcon,iobase=0xe9,chardev=pout \
        -chardev "file,id=prc,path=$rc_path"   -device isa-debugcon,iobase=0xea,chardev=prc \
        -device isa-debug-exit,iobase=0xf4,iosize=0x04 -no-reboot \
        -kernel "$elf_path" >/dev/null 2>"$TMP_DIR/qemu.err" || true
    if [ ! -s "$rc_path" ]; then
        return 255
    fi
    q_rc="$(od -An -tu1 "$rc_path" | tr -d ' \n')"
    return "$q_rc"
}

run_i386_suite() {
    dir="$1"
    echo "[i386 gate] Compiling & verifying $dir/*.pir..."
    for f in "$dir"/*.pir; do
        base="$(basename "$f" .pir)"
        if [ "$base" = "c_abi_check" ]; then
            continue
        fi

        set +e
        "$BIN" --interp --target=i386-unknown-elf -O0 "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
        ref_rc=$?
        set -e

        for opt in -O0 -O2; do
            if [ "$opt" = "-O2" ]; then
                set +e
                "$BIN" --interp --target=i386-unknown-elf -O2 "$f" >"$TMP_DIR/o2.out" 2>"$TMP_DIR/o2.err"
                o2_rc=$?
                set -e
                if [ "$o2_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/o2.out"; then
                    echo "FAIL: i386 interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$o2_rc)"
                    FAIL=$((FAIL + 1))
                    continue
                fi
            fi

            asm="$TMP_DIR/${base}_${opt#-}.s"
            obj="$TMP_DIR/${base}_${opt#-}.o"
            elf="$TMP_DIR/${base}_${opt#-}.elf"

            if ! "$BIN" --target=i386-unknown-elf "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: i386 codegen ($opt) failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            if [ -n "$I386CC" ]; then
                if ! "$I386CC" --target=i386-unknown-elf -march=pentium4 -c "$asm" -o "$obj" 2>"$TMP_DIR/as.err"; then
                    echo "FAIL: i386 assemble ($opt) failed on $f:"
                    cat "$TMP_DIR/as.err"
                    FAIL=$((FAIL + 1))
                    continue
                fi
                if [ -n "$RT_OBJS" ] && [ "$base" != "16_pal_os_abi" ]; then
                    if ! "$I386LD" -m elf_i386 -T runtime/i386_mb.ld $RT_OBJS "$obj" -o "$elf" 2>"$TMP_DIR/ld.err"; then
                        echo "FAIL: i386 link ($opt) failed on $f:"
                        cat "$TMP_DIR/ld.err"
                        FAIL=$((FAIL + 1))
                        continue
                    fi
                    # 22_mem_and_str_shims.pir declares 64-bit `strlen() -> i64` vs 32-bit `size_t strlen()`.
                    if [ -n "$QEMU_I386" ] && [ "$base" != "22_mem_and_str_shims" ]; then
                        set +e
                        run_qemu_i386 "$elf" "$TMP_DIR/qemu.out" "$TMP_DIR/qemu.rc"
                        q_rc=$?
                        set -e
                        if [ "$q_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/qemu.out"; then
                            echo "FAIL: QEMU i386 vs interp mismatch ($opt) on $f (ref=$ref_rc qemu=$q_rc)"
                            echo "  ref_out: $(cat "$TMP_DIR/ref.out")"
                            echo "  qemu_out: $(cat "$TMP_DIR/qemu.out" 2>/dev/null || true)"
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

run_i386_suite "tests/i386_exec"
run_i386_suite "tests/interp_exec"
run_i386_suite "tests/hir_exec"
run_i386_suite "tests/hir_m4_exec"

# Bidirectional clang (-O2) <-> pirc SysV i386 C ABI conformance
if [ -n "$I386CC" ] && [ -n "$RT_OBJS" ]; then
    echo "[i386 gate] Checking bidirectional clang (-O2) <-> pirc SysV i386 C ABI conformance..."
    if "$I386CC" --target=i386-unknown-elf -march=pentium4 -ffreestanding -O2 \
           -c tests/i386_exec/c_abi_check.c -o "$TMP_DIR/c_abi_c.o" 2>"$TMP_DIR/cabi_c.err"; then
        for opt in -O0 -O2; do
            casm="$TMP_DIR/c_abi_${opt#-}.s"
            cobj="$TMP_DIR/c_abi_${opt#-}.o"
            celf="$TMP_DIR/c_abi_${opt#-}.elf"
            if ! "$BIN" --target=i386-unknown-elf "$opt" -S tests/i386_exec/c_abi_check.pir -o "$casm" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: i386 C ABI codegen ($opt) failed:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi
            if ! "$I386CC" --target=i386-unknown-elf -march=pentium4 -c "$casm" -o "$cobj" 2>"$TMP_DIR/as.err"; then
                echo "FAIL: i386 C ABI assemble ($opt) failed:"
                cat "$TMP_DIR/as.err"
                FAIL=$((FAIL + 1))
                continue
            fi
            if ! "$I386LD" -m elf_i386 -T runtime/i386_mb.ld $RT_OBJS "$TMP_DIR/c_abi_c.o" "$cobj" -o "$celf" 2>"$TMP_DIR/ld.err"; then
                echo "FAIL: i386 C ABI link ($opt) failed:"
                cat "$TMP_DIR/ld.err"
                FAIL=$((FAIL + 1))
                continue
            fi
            if [ -n "$QEMU_I386" ]; then
                set +e
                run_qemu_i386 "$celf" "$TMP_DIR/cabi.out" "$TMP_DIR/cabi.rc"
                c_rc=$?
                set -e
                if [ "$c_rc" -ne 0 ]; then
                    echo "FAIL: i386 C ABI ($opt) QEMU exited with $c_rc"
                    FAIL=$((FAIL + 1))
                    continue
                fi
                echo "  SysV i386 C ABI ($opt) PASS"
            fi
            PASS=$((PASS + 1))
        done
    else
        echo "FAIL: failed to compile tests/i386_exec/c_abi_check.c:"
        cat "$TMP_DIR/cabi_c.err"
        FAIL=$((FAIL + 1))
    fi
fi

# Backend stress tests (compile+assemble all)
echo "[i386 gate] Compiling & assembling tests/backend_stress/*.pir..."
for f in tests/backend_stress/*.pir; do
    base="$(basename "$f" .pir)"
    for opt in -O0 -O2; do
        asm="$TMP_DIR/bs_${base}_${opt#-}.s"
        obj="$TMP_DIR/bs_${base}_${opt#-}.o"
        if ! "$BIN" --target=i386-unknown-elf "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
            echo "FAIL: i386 codegen ($opt) failed on $f:"
            cat "$TMP_DIR/cg.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if [ -n "$I386CC" ]; then
            if ! "$I386CC" --target=i386-unknown-elf -march=pentium4 -c "$asm" -o "$obj" 2>"$TMP_DIR/as.err"; then
                echo "FAIL: i386 assemble ($opt) failed on $f:"
                cat "$TMP_DIR/as.err"
                FAIL=$((FAIL + 1))
                continue
            fi
        fi
        PASS=$((PASS + 1))
    done
done

# Check -c direct object compilation & Linux i686-unknown-linux-gnu ELF32 snapshot
if [ -n "$I386CC" ]; then
    echo "[i386 gate] Checking -c object compilation & Linux i686-unknown-linux-gnu ELF32 snapshot..."
    if PIRC_I386_CC="$I386CC" "$BIN" --target=i386-unknown-elf -O2 -c tests/i386_exec/01_i386_comprehensive.pir -o "$TMP_DIR/direct.o"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL: -c direct object compilation for i386-unknown-elf failed"
        FAIL=$((FAIL + 1))
    fi

    LIN_ASM="$TMP_DIR/i386_linux.s"
    LIN_OBJ="$TMP_DIR/i386_linux.o"
    if "$BIN" --target=i686-unknown-linux-gnu -O2 -S tests/backend_stress/07_tls_and_pic_globals.pir -o "$LIN_ASM" && \
       grep -Fq ".globl main" "$LIN_ASM" && \
       grep -Fq "@NTPOFF" "$LIN_ASM" && \
       grep -Fq ".section .note.GNU-stack" "$LIN_ASM" && \
       "$I386CC" --target=i686-unknown-linux-gnu -march=pentium4 -c "$LIN_ASM" -o "$LIN_OBJ"; then
        echo "  LINUX i686 ELF32 SNAPSHOT & ASSEMBLE PASS"
        PASS=$((PASS + 1))
    else
        echo "FAIL: Linux i686 ELF32 snapshot/assemble failed"
        FAIL=$((FAIL + 1))
    fi
fi

# Byte-identical determinism check
echo "[i386 gate] Checking byte-identical deterministic i386 assembly emission..."
"$BIN" --target=i386-unknown-elf -O2 -S tests/i386_exec/01_i386_comprehensive.pir -o "$TMP_DIR/det1.s"
"$BIN" --target=i386-unknown-elf -O2 -S tests/i386_exec/01_i386_comprehensive.pir -o "$TMP_DIR/det2.s"
if cmp -s "$TMP_DIR/det1.s" "$TMP_DIR/det2.s"; then
    echo "  DETERMINISM PASS"
    PASS=$((PASS + 1))
else
    echo "FAIL: non-deterministic i386 assembly output"
    diff -u "$TMP_DIR/det1.s" "$TMP_DIR/det2.s"
    FAIL=$((FAIL + 1))
fi

echo "[i386 gate] Summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
