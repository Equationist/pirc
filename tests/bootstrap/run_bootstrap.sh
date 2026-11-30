#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause

# Milestone M7.5: 3-Stage Self-Hosting Bootstrap Verification Gate (aarch64-apple-darwin)
#
#   Stage 0: Host CC builds pirc-stage0 and slimcc-pir-stage0.
#   Stage 1: slimcc-pir-stage0 -> pirc-stage0 -O2 compiles pirc & slimcc-pir
#            into pirc-stage1 and slimcc-pir-stage1.
#   Stage 2: slimcc-pir-stage1 -> pirc-stage1 -O2 emits stage2_asm/*.s for all
#            pirc sources and links pirc-stage2.
#   Stage 3: slimcc-pir-stage1 -> pirc-stage2 -O2 emits stage3_asm/*.s for all
#            pirc sources.
#   Gate 1:  diff -ru stage2_asm/ stage3_asm/ MUST be empty (byte-identical).
#   Gate 2:  pirc-stage2 MUST pass the full pirc test suite (M1-M7).
set -eu

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CC="${CC:-cc}"
BOOT_DIR="${BOOT_DIR:-$ROOT/build/bootstrap}"

if [ -z "${PIRC_SRCS:-}" ]; then
    PIRC_SRCS="
src/main.c
src/common/arena.c
src/common/diag.c
src/target/target.c
src/target/abi_sysv_x64.c
src/target/abi_aapcs64.c
src/target/abi_win64.c
src/target/abi_rv32.c
src/target/abi_rv64.c
src/target/abi_ppc32.c
src/target/abi_ppc64.c
src/target/abi_avr.c
src/target/abi_msp430.c
src/target/abi_m68k.c
src/target/abi_sparc32.c
src/target/abi_sparc64.c
src/target/abi_mips32.c
src/target/abi_mips64.c
src/target/abi_s390x.c
src/target/abi_arm32.c
src/target/abi_i386.c
src/target/abi_xtensa.c
src/analysis/cfg.c
src/analysis/dom.c
src/analysis/loops.c
src/analysis/alias.c
src/ir/lexer.c
src/ir/parser.c
src/ir/printer.c
src/ir/verify.c
src/lower/lower.c
src/lower/exceptions.c
src/lower/varargs.c
src/lower/cabi.c
src/lower/aggregates.c
src/lower/i128.c
src/lower/soft_float.c
src/lower/i64.c
src/lower/i32.c
src/lower/simd.c
src/lower/legalize.c
src/opt/opt.c
src/opt/inline.c
src/opt/simplify_cfg.c
src/opt/mem2reg.c
src/opt/gvn.c
src/opt/licm.c
src/opt/dse.c
src/opt/dce.c
src/opt/loop_vec.c
src/interp/interp.c
src/interp/runtime_shims.c
src/backend/mir.c
src/backend/regalloc.c
src/backend/asm_common.c
src/backend/isel_common.c
src/backend/arm64/arm64_isel.c
src/backend/arm64/arm64_frame.c
src/backend/arm64/arm64_asm.c
src/backend/x64/x64_isel.c
src/backend/x64/x64_frame.c
src/backend/x64/x64_asm.c
src/backend/rv32/rv32_isel.c
src/backend/rv32/rv32_frame.c
src/backend/rv32/rv32_asm.c
src/backend/rv64/rv64_isel.c
src/backend/rv64/rv64_frame.c
src/backend/rv64/rv64_asm.c
src/backend/ppc32/ppc32_isel.c
src/backend/ppc32/ppc32_frame.c
src/backend/ppc32/ppc32_asm.c
src/backend/ppc64/ppc64_isel.c
src/backend/ppc64/ppc64_frame.c
src/backend/ppc64/ppc64_asm.c
src/backend/avr/avr_isel.c
src/backend/avr/avr_frame.c
src/backend/avr/avr_asm.c
src/backend/msp430/msp430_isel.c
src/backend/msp430/msp430_frame.c
src/backend/msp430/msp430_asm.c
src/backend/m68k/m68k_isel.c
src/backend/m68k/m68k_frame.c
src/backend/m68k/m68k_asm.c
src/backend/sparc32/sparc32_isel.c
src/backend/sparc32/sparc32_frame.c
src/backend/sparc32/sparc32_asm.c
src/backend/sparc64/sparc64_isel.c
src/backend/sparc64/sparc64_frame.c
src/backend/sparc64/sparc64_asm.c
src/backend/mips32/mips32_isel.c
src/backend/mips32/mips32_frame.c
src/backend/mips32/mips32_asm.c
src/backend/mips64/mips64_isel.c
src/backend/mips64/mips64_frame.c
src/backend/mips64/mips64_asm.c
src/backend/s390x/s390x_isel.c
src/backend/s390x/s390x_frame.c
src/backend/s390x/s390x_asm.c
src/backend/loongarch64/loongarch64_asm.c
src/backend/thumb2/thumb2_isel.c
src/backend/thumb2/thumb2_frame.c
src/backend/thumb2/thumb2_asm.c
src/backend/thumb1/thumb1_asm.c
src/backend/arm32/arm32_asm.c
src/backend/i386/i386_isel.c
src/backend/i386/i386_frame.c
src/backend/i386/i386_asm.c
src/backend/xtensa/xtensa_isel.c
src/backend/xtensa/xtensa_frame.c
src/backend/xtensa/xtensa_asm.c
"
fi
N_PIRC_SRCS="$(set -- $PIRC_SRCS; echo $#)"

SLIMCC_SRCS="
alloc.c
bitint.c
codegen_pir.c
hashmap.c
main.c
parse.c
platform/macos-arm64-pir.c
preprocess.c
strings.c
tokenize.c
type.c
unicode.c
"

rm -rf "$BOOT_DIR"
mkdir -p "$BOOT_DIR/stage1_pirc_obj" \
         "$BOOT_DIR/stage1_slimcc_obj" \
         "$BOOT_DIR/stage2_asm" \
         "$BOOT_DIR/stage2_obj" \
         "$BOOT_DIR/stage3_asm"

cd "$ROOT"

echo "=== [Bootstrap Stage 0] Building pirc-stage0 and slimcc-pir-stage0 with host $CC ==="
make build/pirc >/dev/null
make -C frontends/slimcc-pir -f Makefile.pir >/dev/null
cp build/pirc "$BOOT_DIR/pirc-stage0"
cp frontends/slimcc-pir/slimcc-pir "$BOOT_DIR/slimcc-pir-stage0"

echo "=== [Bootstrap Stage 1] Compiling pirc ($N_PIRC_SRCS TUs) with slimcc-pir-stage0 -> pirc-stage0 -O2 ==="
for f in $PIRC_SRCS; do
    tag="$(printf '%s' "$f" | tr '/' '_' | sed 's/\.c$//')"
    "$BOOT_DIR/slimcc-pir-stage0" --pirc="$BOOT_DIR/pirc-stage0" -O2 \
        -Isrc -D_POSIX_C_SOURCE=200809L -DBOOTSTRAP_NO_LDOUBLE \
        -c "$f" -o "$BOOT_DIR/stage1_pirc_obj/${tag}.o"
done
"$CC" "$BOOT_DIR"/stage1_pirc_obj/*.o -lm -o "$BOOT_DIR/pirc-stage1"
"$BOOT_DIR/pirc-stage1" --version

echo "=== [Bootstrap Stage 1] Compiling slimcc-pir (12 TUs) with slimcc-pir-stage0 -> pirc-stage0 -O2 ==="
for f in $SLIMCC_SRCS; do
    tag="$(printf '%s' "$f" | tr '/' '_' | sed 's/\.c$//')"
    "$BOOT_DIR/slimcc-pir-stage0" --pirc="$BOOT_DIR/pirc-stage0" -O2 \
        -Ifrontends/slimcc-pir -DSLIMCC_PIR -DBOOTSTRAP_NO_LDOUBLE \
        -c "frontends/slimcc-pir/$f" -o "$BOOT_DIR/stage1_slimcc_obj/${tag}.o"
done
"$CC" "$BOOT_DIR"/stage1_slimcc_obj/*.o -o "$BOOT_DIR/slimcc-pir-stage1"

echo "=== [Bootstrap Stage 2] Emitting stage2_asm/ & linking pirc-stage2 via slimcc-pir-stage1 -> pirc-stage1 -O2 ==="
for f in $PIRC_SRCS; do
    tag="$(printf '%s' "$f" | tr '/' '_' | sed 's/\.c$//')"
    "$BOOT_DIR/slimcc-pir-stage1" --pirc="$BOOT_DIR/pirc-stage1" -O2 \
        -Isrc -D_POSIX_C_SOURCE=200809L -DBOOTSTRAP_NO_LDOUBLE \
        -S "$f" -o "$BOOT_DIR/stage2_asm/${tag}.s"
    "$CC" -c "$BOOT_DIR/stage2_asm/${tag}.s" -o "$BOOT_DIR/stage2_obj/${tag}.o"
done
"$CC" "$BOOT_DIR"/stage2_obj/*.o -lm -o "$BOOT_DIR/pirc-stage2"
"$BOOT_DIR/pirc-stage2" --version

echo "=== [Bootstrap Stage 3] Emitting stage3_asm/ via slimcc-pir-stage1 -> pirc-stage2 -O2 ==="
for f in $PIRC_SRCS; do
    tag="$(printf '%s' "$f" | tr '/' '_' | sed 's/\.c$//')"
    "$BOOT_DIR/slimcc-pir-stage1" --pirc="$BOOT_DIR/pirc-stage2" -O2 \
        -Isrc -D_POSIX_C_SOURCE=200809L -DBOOTSTRAP_NO_LDOUBLE \
        -S "$f" -o "$BOOT_DIR/stage3_asm/${tag}.s"
done

echo "=== [Bootstrap Gate 1] Comparing stage2_asm/ vs stage3_asm/ (fixed-point check) ==="
diff -ru "$BOOT_DIR/stage2_asm" "$BOOT_DIR/stage3_asm"
echo "PASS: stage2_asm/ and stage3_asm/ are 100% byte-identical across all $N_PIRC_SRCS translation units!"

echo "=== [Bootstrap Gate 2] Running full pirc test suite (M1-M7) with pirc-stage2 ==="
sh tests/run_interp_tests.sh "$BOOT_DIR/pirc-stage2"
sh tests/run_m3_tests.sh "$BOOT_DIR/pirc-stage2"
sh tests/run_m4_tests.sh "$BOOT_DIR/pirc-stage2"
sh tests/run_m5_tests.sh "$BOOT_DIR/pirc-stage2"
sh tests/run_m6_tests.sh "$BOOT_DIR/pirc-stage2"
PIRC="$BOOT_DIR/pirc-stage2" bash tests/c_abi_conformance/run_c_abi.sh

echo ""
echo "===================================================================="
echo "ALL 3-STAGE SELF-HOSTING BOOTSTRAP GATES PASSED (BYTE-IDENTICAL)!"
echo "===================================================================="
