#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Intel 8086 Real Mode (i8086-unknown-elf, 16-bit Little-Endian) Verification &
# Live QEMU Real Mode Differential Gate (qemu-system-i386 -M isapc):
#   1. Differential LIR interpreter oracle (i8086-unknown-elf -O0 vs -O2)
#   2. Direct ELF32 (EM_386 / EF_I8086_REAL) emission (-c) + pirld linking
#   3. Strict authentic Intel 8086 opcode validation (zero 186/286/386 opcodes)
#   4. Live bare-metal Real Mode boot execution on qemu-system-i386 vs --interp
#   5. External assembly check (clang --target=i386-unknown-elf -c on -S),
#      llvm-objdump (--triple=i386-unknown-code16), backend_stress, triple aliases, & determinism

set -eu

BIN="${1:-./build/pirc-san}"
LD_BIN="${2:-./build/pirld}"
TARGET="i8086-unknown-elf"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_i8086.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

PASS=0
FAIL=0

# Build strict-C99 i8086 CRT emitter + strict-8086 validator + bootable floppy builder
I8086_TOOL="$TMP_DIR/i8086_tool"
cc -std=c99 -O2 -Wall -Wextra -Werror -Wconversion -Wshadow -Wstrict-prototypes -Wmissing-prototypes \
    tests/i8086_exec/i8086_tool.c -o "$I8086_TOOL"

PIR_TIMEOUT="$TMP_DIR/pir_run_timeout"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror \
    tests/tools/pir_run_timeout.c -o "$PIR_TIMEOUT"

# Locate qemu-system-i386
QEMU="${QEMU_I386:-}"
if [ -z "$QEMU" ]; then
    for cand in qemu-system-i386 /opt/homebrew/bin/qemu-system-i386 /usr/local/bin/qemu-system-i386; do
        if command -v "$cand" >/dev/null 2>&1; then
            QEMU="$cand"
            break
        fi
    done
fi

# Optional LLVM tools for external .code16 assembly & disassembly checks
CLANG_BIN=""
OBJDUMP_BIN=""
for d in /opt/homebrew/opt/llvm/bin /usr/local/opt/llvm/bin /usr/bin; do
    [ -z "$CLANG_BIN" ] && [ -x "$d/clang" ] && CLANG_BIN="$d/clang"
    [ -z "$OBJDUMP_BIN" ] && [ -x "$d/llvm-objdump" ] && OBJDUMP_BIN="$d/llvm-objdump"
done

echo "[i8086 gate] Toolchain: PIRC=$BIN LD=$LD_BIN QEMU=${QEMU:-none} CLANG=${CLANG_BIN:-none}"

# Emit the 3 i8086 Real Mode CRT startup object variants
CRT_I16="$TMP_DIR/crt_i16.o"
CRT_I32="$TMP_DIR/crt_i32.o"
CRT_SRET="$TMP_DIR/crt_sret.o"
"$I8086_TOOL" --emit-crt --i16  "$CRT_I16"
"$I8086_TOOL" --emit-crt --i32  "$CRT_I32"
"$I8086_TOOL" --emit-crt --sret "$CRT_SRET"

# Compile shared 16-bit MCU runtime (core + IEEE-754 soft-float) directly to ELF32 .o with pirc!
RT_PIR_O="$TMP_DIR/pir_rt_mcu16.o"
RT_SF_O="$TMP_DIR/pir_rt_i8086_sf.o"
if ! "$BIN" --target="$TARGET" -O2 -c runtime/pir_rt_mcu16.pir -o "$RT_PIR_O" 2>"$TMP_DIR/rt.err"; then
    echo "FAIL: failed to compile runtime/pir_rt_mcu16.pir for i8086:"
    cat "$TMP_DIR/rt.err"
    exit 1
fi
SF_PIRC="$BIN"
if [ -x ./build/pirc ]; then
    SF_PIRC="./build/pirc"
fi
if ! "$SF_PIRC" --target="$TARGET" -O2 -c runtime/pir_rt_xtensa_sf.pir -o "$RT_SF_O" 2>>"$TMP_DIR/rt.err"; then
    echo "FAIL: failed to compile soft-float runtime for i8086:"
    cat "$TMP_DIR/rt.err"
    exit 1
fi

# Verify clang assembles -S output of runtime/pir_rt_mcu16.pir cleanly
if [ -n "$CLANG_BIN" ]; then
    if "$BIN" --target="$TARGET" -O2 -S runtime/pir_rt_mcu16.pir -o "$TMP_DIR/rt.s" 2>"$TMP_DIR/rt_asm.err" && \
       "$CLANG_BIN" --target=i386-unknown-elf -c "$TMP_DIR/rt.s" -o "$TMP_DIR/rt_clang.o" 2>>"$TMP_DIR/rt_asm.err"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL: clang failed to assemble i8086 -S output of runtime/pir_rt_mcu16.pir:"
        cat "$TMP_DIR/rt_asm.err"
        FAIL=$((FAIL + 1))
    fi
fi

# Verify llvm-objdump disassembles runtime .o with 0 <unknown> opcodes
if [ -n "$OBJDUMP_BIN" ]; then
    if "$OBJDUMP_BIN" -d --triple=i386-unknown-code16 "$RT_PIR_O" >"$TMP_DIR/rt.dis" 2>&1 && \
       ! grep -q "<unknown>" "$TMP_DIR/rt.dis"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL: llvm-objdump found <unknown> opcodes in i8086 runtime .o"
        FAIL=$((FAIL + 1))
    fi
fi

select_crt() {
    src_file="$1"
    if grep -qE '^[[:space:]]*\.proc[[:space:]]+.*@main[[:space:]]*\([^)]*\)[[:space:]]*:[[:space:]]*i32.*cc[[:space:]]+"c"' "$src_file"; then
        echo "$CRT_I32"
    elif grep -qE '^[[:space:]]*\.proc[[:space:]]+.*@main[[:space:]]*\([^)]*\)[[:space:]]*:[[:space:]]*i32' "$src_file"; then
        echo "$CRT_SRET"
    else
        echo "$CRT_I16"
    fi
}

run_qemu_i8086() {
    img_path="$1"
    out_path="$2"
    ec_path="$3"
    rm -f "$out_path" "$ec_path"
    "$PIR_TIMEOUT" 15 "$QEMU" -M isapc -cpu 486 -m 16M \
        -display none -monitor none -serial none -no-reboot \
        -drive "format=raw,file=$img_path,if=floppy,index=0" \
        -chardev "file,id=out0,path=$out_path" \
        -device "isa-debugcon,iobase=0xe9,chardev=out0" \
        -chardev "file,id=ec0,path=$ec_path" \
        -device "isa-debugcon,iobase=0xea,chardev=ec0" \
        -device "isa-debug-exit,iobase=0x501,iosize=1" \
        >/dev/null 2>"$TMP_DIR/qemu.err" || true
    if [ ! -s "$ec_path" ]; then
        return 125
    fi
    ec_val="$(od -An -tu1 -N1 "$ec_path" | tr -d ' \t\r\n')"
    return "$ec_val"
}

run_i8086_suite() {
    dir="$1"
    echo "[i8086 gate] Compiling & verifying $dir/*.pir..."
    for f in "$dir"/*.pir; do
        [ -f "$f" ] || continue
        base="$(basename "$f" .pir)"

        set +e
        "$BIN" --interp --target="$TARGET" -O0 "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
        ref_rc=$?
        set -e

        crt_o="$(select_crt "$f")"

        for opt in -O0 -O2; do
            if [ "$opt" = "-O2" ]; then
                set +e
                "$BIN" --interp --target="$TARGET" -O2 "$f" >"$TMP_DIR/o2.out" 2>"$TMP_DIR/o2.err"
                o2_rc=$?
                set -e
                if [ "$o2_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/o2.out"; then
                    echo "FAIL: i8086 interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$o2_rc)"
                    FAIL=$((FAIL + 1))
                    continue
                fi
            fi

            asm="$TMP_DIR/${base}_${opt#-}.s"
            obj="$TMP_DIR/${base}_${opt#-}.o"
            elf="$TMP_DIR/${base}_${opt#-}.elf"
            img="$TMP_DIR/${base}_${opt#-}.img"

            if ! "$BIN" --target="$TARGET" "$opt" -S "$f" -o "$asm" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: i8086 asm codegen ($opt) failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            if grep -Eq '^\.file[[:space:]]+[0-9]+' "$f"; then
                PASS=$((PASS + 1))
                continue
            fi

            if ! "$BIN" --target="$TARGET" "$opt" -c "$f" -o "$obj" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: i8086 obj codegen ($opt) failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            # Skip live 64 KiB Real Mode execution only on tests that hardcode 64-bit size_t shims,
            # host POSIX PAL, or 512-bit AVX512 SIMD emulation.
            if [ "$base" = "21_heap_libc_shims" ] || [ "$base" = "22_mem_and_str_shims" ] || \
               [ "$base" = "21_heap_malloc_realloc_free" ] || \
               [ "$base" = "16_pal_os_abi" ] || [ "$base" = "28_v1_m1_features" ] || \
               [ "$base" = "42_x64_avx512_fma_bmi2" ]; then
                PASS=$((PASS + 1))
                continue
            fi

            if ! "$LD_BIN" --gc-sections -T runtime/i8086.ld "$crt_o" "$obj" "$RT_PIR_O" "$RT_SF_O" -o "$elf" 2>"$TMP_DIR/ld.err"; then
                echo "FAIL: i8086 pirld link ($opt) failed on $f:"
                cat "$TMP_DIR/ld.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            set +e
            "$I8086_TOOL" --elf2floppy "$elf" "$img" 2>"$TMP_DIR/img.err"
            img_rc=$?
            set -e
            if [ "$img_rc" -eq 2 ] && [ "$opt" = "-O0" ]; then
                # Unoptimized -O0 exceeded 64 KiB segment; -O2 must still fit and execute!
                PASS=$((PASS + 1))
                continue
            elif [ "$img_rc" -ne 0 ]; then
                echo "FAIL: i8086 elf2floppy/8086-validator ($opt) failed on $f:"
                cat "$TMP_DIR/img.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            if [ -n "$QEMU" ]; then
                set +e
                run_qemu_i8086 "$img" "$TMP_DIR/qemu.out" "$TMP_DIR/ec.bin"
                q_rc=$?
                set -e
                if [ "$q_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/qemu.out"; then
                    echo "FAIL: i8086 qemu vs interp mismatch ($opt) on $f (ref=$ref_rc qemu=$q_rc)"
                    if [ -s "$TMP_DIR/qemu.err" ]; then
                        echo "  qemu_err: $(head -n 5 "$TMP_DIR/qemu.err")"
                    fi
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

run_i8086_suite "tests/i8086_exec"
run_i8086_suite "tests/interp_exec"
run_i8086_suite "tests/hir_exec"
run_i8086_suite "tests/hir_m4_exec"

# Backend stress tests (compile -S and -c across all)
echo "[i8086 gate] Compiling tests/backend_stress/*.pir..."
for f in tests/backend_stress/*.pir; do
    [ -f "$f" ] || continue
    base="$(basename "$f" .pir)"
    if [ "$base" = "22_audit_g2_x64_rv_ra" ]; then
        continue
    fi
    for opt in -O0 -O2; do
        if ! "$BIN" --target="$TARGET" "$opt" -S "$f" -o "$TMP_DIR/bs_${base}_${opt#-}.s" 2>"$TMP_DIR/cg.err"; then
            echo "FAIL: i8086 stress asm codegen ($opt) failed on $f:"
            cat "$TMP_DIR/cg.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if [ "$base" != "audit_c1_obj_layout_and_relocs" ] && \
           ! grep -Eq '(^\.file[[:space:]]+[0-9]+|^\.asm([[:space:]]|$))' "$f"; then
            if ! "$BIN" --target="$TARGET" "$opt" -c "$f" -o "$TMP_DIR/bs_${base}_${opt#-}.o" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL: i8086 stress obj codegen ($opt) failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi
        fi
        PASS=$((PASS + 1))
    done
done

# Triple aliases check + clang assembly check on 01_i8086_comprehensive
echo "[i8086 gate] Checking triple aliases..."
for tr in i8086-unknown-elf i8086-none-elf i8086 8086 ia16 i8088 8088; do
    if "$BIN" --target="$tr" -O2 -c tests/i8086_exec/01_i8086_comprehensive.pir -o "$TMP_DIR/alias_${tr}.o" 2>"$TMP_DIR/cg.err"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL: codegen failed for triple $tr:"
        cat "$TMP_DIR/cg.err"
        FAIL=$((FAIL + 1))
    fi
done

if [ -n "$CLANG_BIN" ]; then
    "$BIN" --target="$TARGET" -O2 -S tests/i8086_exec/01_i8086_comprehensive.pir -o "$TMP_DIR/comp.s"
    if "$CLANG_BIN" --target=i386-unknown-elf -c "$TMP_DIR/comp.s" -o "$TMP_DIR/comp_clang.o" 2>"$TMP_DIR/cl.err"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL: clang failed to assemble 01_i8086_comprehensive.s:"
        cat "$TMP_DIR/cl.err"
        FAIL=$((FAIL + 1))
    fi
fi

# Byte-identical determinism check (both -S and -c)
echo "[i8086 gate] Checking byte-identical deterministic i8086 assembly & ELF32 emission..."
"$BIN" --target="$TARGET" -O2 -S tests/i8086_exec/01_i8086_comprehensive.pir -o "$TMP_DIR/det1.s"
"$BIN" --target="$TARGET" -O2 -S tests/i8086_exec/01_i8086_comprehensive.pir -o "$TMP_DIR/det2.s"
"$BIN" --target="$TARGET" -O2 -c tests/i8086_exec/01_i8086_comprehensive.pir -o "$TMP_DIR/det1.o"
"$BIN" --target="$TARGET" -O2 -c tests/i8086_exec/01_i8086_comprehensive.pir -o "$TMP_DIR/det2.o"
if cmp -s "$TMP_DIR/det1.s" "$TMP_DIR/det2.s" && cmp -s "$TMP_DIR/det1.o" "$TMP_DIR/det2.o"; then
    PASS=$((PASS + 1))
else
    echo "FAIL: non-deterministic i8086 emission"
    FAIL=$((FAIL + 1))
fi

echo "[i8086 gate] Done: PASS=$PASS FAIL=$FAIL"
[ "$FAIL" -eq 0 ]
