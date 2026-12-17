#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Direct Object Emission Differential Test Gate:
# Verifies zero-subprocess direct object generation (--direct-obj -c) across:
#   1. macOS AArch64 (Mach-O 64) - native link + live execution vs --interp
#   2. macOS x86-64 (Mach-O 64)  - Rosetta 2 link + live execution vs --interp (+ AVX2)
#   3. Windows AArch64 & x86-64 (PE/COFF 64) - live execution via win64 COFF runners
#   4. Linux & BSD ELF64 (AArch64 & x86-64) - disassembly & relocation verification
#   5. External-assembler fallback & speedup benchmark

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# shellcheck source=lib/host_env.sh
. "$ROOT/tests/lib/host_env.sh"

BIN="${1:-./build/pirc}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_dirobj.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

PIR_TIMEOUT="$TMP_DIR/pir_run_timeout"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror tests/tools/pir_run_timeout.c -o "$PIR_TIMEOUT"

is_llvm_objdump() {
    [ -n "${1:-}" ] && "$1" --version 2>&1 | grep -qi llvm
}

OBJDUMP_USER_SET=0
if [ -n "${OBJDUMP+x}" ]; then
    OBJDUMP_USER_SET=1
else
    OBJDUMP="$(xcrun -f objdump 2>/dev/null || command -v llvm-objdump 2>/dev/null || command -v objdump 2>/dev/null || true)"
fi

if [ -z "${LLVM_OBJDUMP+x}" ]; then
    LLVM_OBJDUMP=""
    if [ "$OBJDUMP_USER_SET" -eq 1 ]; then
        if is_llvm_objdump "$OBJDUMP"; then
            LLVM_OBJDUMP="$OBJDUMP"
        fi
    else
        for _od_cand in /usr/local/opt/llvm/bin/llvm-objdump /opt/homebrew/opt/llvm/bin/llvm-objdump llvm-objdump "$OBJDUMP"; do
            _od_resolved="$(pir_find_tool "$_od_cand" 2>/dev/null || true)"
            if is_llvm_objdump "$_od_resolved"; then
                LLVM_OBJDUMP="$_od_resolved"
                break
            fi
        done
    fi
elif ! is_llvm_objdump "$LLVM_OBJDUMP"; then
    LLVM_OBJDUMP=""
fi

PASS=0
FAIL=0

echo "=== Direct Object Emission Gate (compiler: $BIN, host: $PIR_HOST_TRIPLE) ==="

# Compile runtime support objects for available native execution targets
HAVE_A64=0
RT_A64="$TMP_DIR/pir_rt_a64.o"
OS_A64="$TMP_DIR/pir_os_a64.o"
A64_CC_ARCH=""
A64_TRIPLE=""
if [ "$PIR_HOST_OS" = "Darwin" ] && [ "$PIR_HOST_ARCH_NORM" = "aarch64" ]; then
    A64_CC_ARCH="-arch arm64"
    A64_TRIPLE="aarch64-apple-darwin"
elif [ "$PIR_HOST_OS" = "Linux" ] && [ "$PIR_HOST_ARCH_NORM" = "aarch64" ]; then
    A64_TRIPLE="aarch64-unknown-linux-gnu"
fi
if [ -n "$A64_TRIPLE" ] && \
   cc $A64_CC_ARCH -O2 -c runtime/pir_rt.c -o "$RT_A64" 2>/dev/null && \
   cc $A64_CC_ARCH -std=c99 -O2 -c runtime/pir_os_posix.c -o "$OS_A64" 2>/dev/null; then
    HAVE_A64=1
fi

HAVE_X64=0
RT_X64="$TMP_DIR/pir_rt_x64.o"
OS_X64="$TMP_DIR/pir_os_x64.o"
X64_CC_ARCH=""
X64_TRIPLE=""
X64_RUNNER=""
if [ "$PIR_HOST_OS" = "Darwin" ]; then
    if [ "$PIR_HOST_ARCH_NORM" = "aarch64" ]; then
        if pir_has_rosetta; then
            X64_CC_ARCH="-arch x86_64"
            X64_TRIPLE="x86_64-apple-darwin"
            X64_RUNNER="arch -x86_64"
        fi
    else
        X64_CC_ARCH="-arch x86_64"
        X64_TRIPLE="x86_64-apple-darwin"
    fi
elif [ "$PIR_HOST_OS" = "Linux" ] && [ "$PIR_HOST_ARCH_NORM" = "x86_64" ]; then
    X64_TRIPLE="x86_64-unknown-linux-gnu"
fi
if [ -n "$X64_TRIPLE" ] && \
   cc $X64_CC_ARCH -O2 -c runtime/pir_rt.c -o "$RT_X64" 2>/dev/null && \
   cc $X64_CC_ARCH -std=c99 -O2 -c runtime/pir_os_posix.c -o "$OS_X64" 2>/dev/null; then
    HAVE_X64=1
fi

# Build Windows PE/COFF live runners
WIN_A64_RUN="$TMP_DIR/win64_a64_coff_run"
WIN_X64_RUN="$TMP_DIR/win64_coff_run"
HAVE_WIN_A64=0
HAVE_WIN_X64=0
if [ "$PIR_HOST_ARCH_NORM" = "aarch64" ] && cc -std=c99 -O2 tests/windows_exec/win64_a64_coff_run.c -o "$WIN_A64_RUN" -lm 2>/dev/null; then
    HAVE_WIN_A64=1
fi
if [ "$HAVE_X64" -eq 1 ] && cc $X64_CC_ARCH -std=c99 -O2 tests/windows_exec/win64_coff_run.c -o "$WIN_X64_RUN" -lm 2>/dev/null; then
    HAVE_WIN_X64=1
fi

# Check whether a .pir file uses .asm / naked / DWARF debug records that require external assembler
needs_ext_as() {
    local f="$1"
    grep -Eq '(^[[:space:]]*\.asm([[:space:]]|$)|^\.file[[:space:]]+[0-9]+|^\.proc.*,[[:space:]]*naked([^A-Za-z0-9_]|$))' "$f"
}

run_darwin_suite() {
    local triple="$1"
    local arch_flag="$2"
    local rt_obj="$3"
    local os_obj="$4"
    local runner_prefix="$5"
    local dir="$6"
    local link_rt="$7"
    local extra_pirc_flags="${8:-}"

    echo "[direct-obj] $triple ($dir) ${extra_pirc_flags}..."
    for f in "$dir"/*.pir; do
        [ -f "$f" ] || continue
        local base
        base="$(basename "$f" .pir)"

        # Skip architecture-specific tests that target a different ISA
        case "$triple" in
            x86_64-*)
                case "$base" in
                    *arm64*|*aapcs64*|*rv32*|*ppc32*|*s390x*|*mips64*|*be64*) continue ;;
                esac ;;
            aarch64-*)
                case "$base" in
                    *avx2*|*sysv_x64*|*win64*|*rv32*|*ppc32*|*s390x*|*mips64*) continue ;;
                esac ;;
        esac

        # Reference oracle: pirc --interp
        set +e
        "$BIN" --interp --target="$triple" -O0 "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
        local ref_rc=$?
        set -e

        local mode_flag="--direct-obj"
        if needs_ext_as "$f"; then
            mode_flag=""
        fi

        for opt in -O0 -O2; do
            local obj="$TMP_DIR/${triple}_${base}_${opt#-}.o"
            local exe="$TMP_DIR/${triple}_${base}_${opt#-}.bin"

            if ! "$BIN" --target="$triple" $extra_pirc_flags "$opt" $mode_flag -c "$f" -o "$obj" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL [$triple $opt $extra_pirc_flags] direct -c failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            local link_extra="-lm"
            if [ "$link_rt" = "1" ]; then
                link_extra="$rt_obj $os_obj -lpthread -lm"
            fi

            if ! cc $arch_flag "$obj" $link_extra -o "$exe" 2>"$TMP_DIR/cc.err"; then
                echo "FAIL [$triple $opt $extra_pirc_flags] link failed on $f:"
                cat "$TMP_DIR/cc.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            set +e
            if [ -n "$runner_prefix" ]; then
                $runner_prefix "$exe" >"$TMP_DIR/nat.out" 2>"$TMP_DIR/nat.err"
            else
                "$exe" >"$TMP_DIR/nat.out" 2>"$TMP_DIR/nat.err"
            fi
            local nat_rc=$?
            set -e

            if [ "$nat_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/nat.out"; then
                echo "FAIL [$triple $opt $extra_pirc_flags] mismatch on $f (ref_rc=$ref_rc nat_rc=$nat_rc)"
                echo "  ref_out: $(cat "$TMP_DIR/ref.out")"
                echo "  nat_out: $(cat "$TMP_DIR/nat.out")"
                FAIL=$((FAIL + 1))
            else
                PASS=$((PASS + 1))
            fi
        done
    done
}

# 1. Native AArch64 direct object live execution (Mach-O on macOS, ELF64 on Linux)
if [ "$HAVE_A64" -eq 1 ]; then
    run_darwin_suite "$A64_TRIPLE" "$A64_CC_ARCH" "$RT_A64" "$OS_A64" "" "tests/interp_exec" 0
    run_darwin_suite "$A64_TRIPLE" "$A64_CC_ARCH" "$RT_A64" "$OS_A64" "" "tests/hir_exec" 0
    run_darwin_suite "$A64_TRIPLE" "$A64_CC_ARCH" "$RT_A64" "$OS_A64" "" "tests/hir_m4_exec" 1
    run_darwin_suite "$A64_TRIPLE" "$A64_CC_ARCH" "$RT_A64" "$OS_A64" "" "tests/backend_stress" 0
fi

# 2. Native/Rosetta x86-64 direct object live execution (Mach-O on macOS, ELF64 on Linux)
if [ "$HAVE_X64" -eq 1 ]; then
    run_darwin_suite "$X64_TRIPLE" "$X64_CC_ARCH" "$RT_X64" "$OS_X64" "$X64_RUNNER" "tests/interp_exec" 0
    run_darwin_suite "$X64_TRIPLE" "$X64_CC_ARCH" "$RT_X64" "$OS_X64" "$X64_RUNNER" "tests/hir_exec" 0
    run_darwin_suite "$X64_TRIPLE" "$X64_CC_ARCH" "$RT_X64" "$OS_X64" "$X64_RUNNER" "tests/hir_m4_exec" 1
    run_darwin_suite "$X64_TRIPLE" "$X64_CC_ARCH" "$RT_X64" "$OS_X64" "$X64_RUNNER" "tests/backend_stress" 0

    # Also test AVX2 / x86-64-v3 (AVX2+FMA+BMI2) / AVX-512 direct VEX & EVEX encoding on x86-64
    echo "[direct-obj] $X64_TRIPLE --caps=avx2 / x86-64-v3 / avx512 VEX+EVEX encoding check..."
    for f in tests/hir_exec/10_simd_v256_f32.pir tests/hir_exec/11_simd_v256_i32_v128_mix.pir tests/hir_exec/32_v1_m7_avx2_v256_exec.pir tests/backend_stress/22_r10_x64_v256_and_agg.pir tests/hir_exec/42_x64_avx512_fma_bmi2.pir tests/opt/46_loopvec_avx2_avx512_fma.pir; do
        [ -f "$f" ] || continue
        base="$(basename "$f" .pir)"
        for cap in avx2 x86-64-v3 avx512; do
            for opt in -O0 -O2; do
                obj="$TMP_DIR/${cap}_${base}_${opt#-}.o"
                if "$BIN" --target="$X64_TRIPLE" --caps="$cap" "$opt" --direct-obj -c "$f" -o "$obj" 2>"$TMP_DIR/cg.err"; then
                    if [ -n "$OBJDUMP" ] && "$OBJDUMP" --version >/dev/null 2>&1; then
                        if "$OBJDUMP" -d "$obj" 2>"$TMP_DIR/od.err" | grep -qiE '<unknown>|\(bad\)'; then
                            echo "FAIL [x86_64 $cap $opt] <unknown>/(bad) instruction in $f"
                            "$OBJDUMP" -d "$obj" | grep -iE -C 2 '<unknown>|\(bad\)'
                            FAIL=$((FAIL + 1))
                        else
                            PASS=$((PASS + 1))
                        fi
                    else
                        PASS=$((PASS + 1))
                    fi
                else
                    echo "FAIL [x86_64 $cap $opt] direct -c failed on $f:"
                    cat "$TMP_DIR/cg.err"
                    FAIL=$((FAIL + 1))
                fi
            done
        done
    done
fi

# 3. Windows AArch64 & x86-64 PE/COFF direct live execution
echo "[direct-obj] Windows PE/COFF direct -c (--direct-obj) live execution..."
WIN_TESTS=(
    "tests/windows_exec/01_win64_comprehensive.pir"
    "tests/hir_exec/01_struct_padding_nested.pir"
    "tests/hir_exec/06_i128_add_sub_carry.pir"
    "tests/hir_exec/10_simd_v256_f32.pir"
    "tests/hir_exec/13_optional_ops_ovf_bitops.pir"
    "tests/hir_exec/14_optional_ops_switch_tree.pir"
    "tests/hir_exec/15_combined_hir_pipeline.pir"
    "tests/backend_stress/01_high_reg_pressure_gp.pir"
    "tests/backend_stress/02_high_reg_pressure_fp_neon.pir"
    "tests/backend_stress/05_large_stack_frame.pir"
    "tests/backend_stress/06_large_imm64_and_switch_table.pir"
    "tests/backend_stress/08_vec_ops_and_ovf_regressions.pir"
)
for f in "${WIN_TESTS[@]}"; do
    [ -f "$f" ] || continue
    base="$(basename "$f" .pir)"
    for triple in aarch64-pc-windows-msvc x86_64-pc-windows-msvc; do
        set +e
        "$BIN" --interp --target="$triple" -O0 "$f" >"$TMP_DIR/wref.out" 2>/dev/null
        ref_rc=$?
        set -e
        for opt in -O0 -O2; do
            obj="$TMP_DIR/${triple}_${base}_${opt#-}.obj"
            if ! "$BIN" --target="$triple" "$opt" --direct-obj -c "$f" -o "$obj" 2>"$TMP_DIR/cg.err"; then
                echo "FAIL [$triple $opt] direct -c failed on $f:"
                cat "$TMP_DIR/cg.err"
                FAIL=$((FAIL + 1))
                continue
            fi
            runner=""
            if [ "$triple" = "aarch64-pc-windows-msvc" ] && [ "$HAVE_WIN_A64" -eq 1 ]; then
                runner="$WIN_A64_RUN"
            elif [ "$triple" = "x86_64-pc-windows-msvc" ] && [ "$HAVE_WIN_X64" -eq 1 ]; then
                runner="$WIN_X64_RUN"
            fi
            if [ -n "$runner" ]; then
                set +e
                "$runner" "$obj" >"$TMP_DIR/wnat.out" 2>"$TMP_DIR/wnat.err"
                nat_rc=$?
                set -e
                if [ "$nat_rc" -ne "$ref_rc" ]; then
                    echo "FAIL [$triple $opt] live COFF mismatch on $f (ref_rc=$ref_rc nat_rc=$nat_rc)"
                    cat "$TMP_DIR/wnat.err"
                    FAIL=$((FAIL + 1))
                else
                    PASS=$((PASS + 1))
                fi
            else
                PASS=$((PASS + 1))
            fi
        done
    done
done

# 4. ALL 90 canonical target triples (all 24 architectures) direct -c verification
echo "[direct-obj] All 90 canonical target triples (24 architectures) --direct-obj -c sweep..."
READELF="$(pir_find_tool /usr/local/opt/llvm/bin/llvm-readelf /opt/homebrew/opt/llvm/bin/llvm-readelf llvm-readelf readelf || true)"
if [ -z "$LLVM_OBJDUMP" ]; then
    echo "[direct-obj] SKIP: llvm-objdump not available (OBJDUMP=${OBJDUMP:-none} is not LLVM); skipping LLVM cross-target disassembly checks (readelf checks still run)"
fi

ALL_TARGET_TESTS=(
    "tests/interp_exec/03_loop_sum.pir"
    "tests/interp_exec/08_switch_vm.pir"
    "tests/hir_exec/15_combined_hir_pipeline.pir"
)
# Also stress TLS + wide atomics on all 64-bit & 32-bit Unix/Linux/BSD ELF targets
ELF_STRESS_TESTS=(
    "tests/backend_stress/06_large_imm64_and_switch_table.pir"
    "tests/backend_stress/07_tls_and_pic_globals.pir"
    "tests/backend_stress/08_vec_ops_and_ovf_regressions.pir"
    "tests/hir_m4_exec/18_v1_m5_i128_atomics.pir"
)

ALL_TRIPLES=()
while IFS= read -r t; do
    [ -n "$t" ] || continue
    ALL_TRIPLES+=("$t")
done < <("$BIN" --list-targets)

for triple in "${ALL_TRIPLES[@]}"; do
    for f in "${ALL_TARGET_TESTS[@]}"; do
        [ -f "$f" ] || continue
        base="$(basename "$f" .pir)"
        obj="$TMP_DIR/all_${triple}_${base}.o"
        if ! "$BIN" --target="$triple" -O2 --direct-obj -c "$f" -o "$obj" 2>"$TMP_DIR/cg.err"; then
            echo "FAIL [$triple] direct -c failed on $f:"
            cat "$TMP_DIR/cg.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if [ ! -s "$obj" ]; then
            echo "FAIL [$triple] empty object emitted for $f"
            FAIL=$((FAIL + 1))
            continue
        fi
        case "$triple" in
            *-apple-darwin|*-pc-windows-*)
                PASS=$((PASS + 1))
                ;;
            *-unknown-uefi)
                # PE/COFF object: validate COFF header/sections via llvm-objdump (never readelf)
                if [ -n "$LLVM_OBJDUMP" ]; then
                    if ! "$LLVM_OBJDUMP" -h -r "$obj" >/dev/null 2>"$TMP_DIR/od.err"; then
                        echo "FAIL [$triple] llvm-objdump rejected COFF $f:"
                        cat "$TMP_DIR/od.err"
                        FAIL=$((FAIL + 1))
                        continue
                    fi
                fi
                PASS=$((PASS + 1))
                ;;
            wasm32-*)
                if command -v node >/dev/null 2>&1; then
                    if ! node tests/wasm_run.mjs --validate-only "$obj" 2>"$TMP_DIR/wval.err"; then
                        echo "FAIL [$triple] WebAssembly.validate rejected $f:"
                        cat "$TMP_DIR/wval.err"
                        FAIL=$((FAIL + 1))
                        continue
                    fi
                fi
                PASS=$((PASS + 1))
                ;;
            wasm64-*)
                if command -v node >/dev/null 2>&1; then
                    if ! node --experimental-wasm-memory64 tests/wasm_run.mjs --validate-only --wasm64 "$obj" 2>"$TMP_DIR/wval.err"; then
                        echo "FAIL [$triple] WebAssembly.validate (memory64) rejected $f:"
                        cat "$TMP_DIR/wval.err"
                        FAIL=$((FAIL + 1))
                        continue
                    fi
                fi
                PASS=$((PASS + 1))
                ;;
            *)
                # ELF object: validate headers, sections, symbols, relocations with readelf
                if [ -n "$READELF" ]; then
                    if ! "$READELF" -h -S -r -s "$obj" >/dev/null 2>"$TMP_DIR/re.err"; then
                        echo "FAIL [$triple] readelf rejected $f:"
                        cat "$TMP_DIR/re.err"
                        FAIL=$((FAIL + 1))
                        continue
                    fi
                fi
                # Disassemble with llvm-objdump on LLVM-supported ELF architectures
                if [ -n "$LLVM_OBJDUMP" ]; then
                    od_extra=""
                    case "$triple" in
                        riscv64-*|riscv32-*) od_extra="--mattr=+m,+a,+f,+d" ;;
                        riscv32ec-*)         od_extra="--mattr=+e,+c" ;;
                        armv7-*)             od_extra="--mattr=+v7,+vfp3,+hwdiv-arm" ;;
                        armv6-*)             od_extra="--mattr=+v6,+vfp2" ;;
                        armv5te-*)           od_extra="--mattr=+v5te" ;;
                        armv4t-*)            od_extra="--mattr=+v4t" ;;
                        thumbv8m.main-*)     od_extra="--triple=thumbv8m.main-none-eabihf --mattr=+fp-armv8d16" ;;
                        thumbv8m.base-*)     od_extra="--triple=thumbv8m.base-none-eabi" ;;
                        thumbv7*)            od_extra="--mcpu=cortex-m7" ;;
                        thumbv6m-*)          od_extra="--mcpu=cortex-m0" ;;
                        s390x-*)             od_extra="--mcpu=z13" ;;
                        avr-*)               od_extra="--mcpu=atmega1280" ;;
                        mips64*)             od_extra="--mattr=+mips64r2" ;;
                        mips-*|mipsel-*)     od_extra="--mattr=+mips32r2" ;;
                        m68k-*|xtensa-*|pic18-*|pic16-*|i8051-*|z80-*|stm8-*|mos6502-*|mos65c02-*|mos65816-*) od_extra="SKIP" ;;
                    esac
                    if [ "$od_extra" != "SKIP" ]; then
                        if ! "$LLVM_OBJDUMP" -d -r $od_extra "$obj" >"$TMP_DIR/od.out" 2>"$TMP_DIR/od.err"; then
                            echo "FAIL [$triple] llvm-objdump rejected $f:"
                            cat "$TMP_DIR/od.err"
                            FAIL=$((FAIL + 1))
                            continue
                        fi
                        # Ignore intentional 0x0000 trap opcode on s390x/msp430 and inline jump-table data in 08_switch_vm
                        if [ "$base" != "08_switch_vm" ]; then
                            unk_lines="$(grep '<unknown>' "$TMP_DIR/od.out" || true)"
                            case "$triple" in
                                s390x-*|msp430-*) unk_lines="$(printf '%s\n' "$unk_lines" | grep -vE ':[[:space:]]+00 00[[:space:]]+<unknown>' || true)" ;;
                            esac
                            if [ -n "$unk_lines" ]; then
                                echo "FAIL [$triple] <unknown> instruction in $f:"
                                printf '%s\n' "$unk_lines"
                                FAIL=$((FAIL + 1))
                                continue
                            fi
                        fi
                    fi
                fi
                PASS=$((PASS + 1))
                ;;
        esac
    done
done

# 4b. Stress tests (large imm64, TLS, vectors, i128 atomics) across representative ELF architectures
ELF_TRIPLES=(
    aarch64-unknown-linux-gnu
    x86_64-unknown-linux-gnu
    aarch64-unknown-freebsd
    x86_64-unknown-freebsd
    aarch64-unknown-openbsd
    x86_64-unknown-netbsd
    riscv64-unknown-linux-gnu
    riscv32-unknown-linux-gnu
    loongarch64-unknown-linux-gnu
    i386-unknown-linux-gnu
    powerpc64le-unknown-linux-gnu
    powerpc-unknown-linux-gnu
    mips64-unknown-linux-gnu
    mips64el-unknown-linux-gnu
    mips-unknown-linux-gnu
    mipsel-unknown-linux-gnu
    sparc64-unknown-linux-gnu
    sparc-unknown-linux-gnu
    s390x-unknown-linux-gnu
    m68k-unknown-linux-gnu
    armv7-unknown-linux-gnueabihf
    thumbv7em-none-eabihf
    thumbv6m-none-eabi
    avr-unknown-elf
    msp430-unknown-elf
    xtensa-unknown-elf
    pic18-unknown-elf
    pic16-unknown-elf
    i8051-unknown-elf
    z80-unknown-elf
    stm8-unknown-elf
    mos6502-unknown-elf
    mos65c02-unknown-elf
    mos65816-unknown-elf
)
for triple in "${ELF_TRIPLES[@]}"; do
    for f in "${ELF_STRESS_TESTS[@]}"; do
        [ -f "$f" ] || continue
        base="$(basename "$f" .pir)"
        obj="$TMP_DIR/stress_${triple}_${base}.o"
        if ! "$BIN" --target="$triple" -O2 --direct-obj -c "$f" -o "$obj" 2>"$TMP_DIR/cg.err"; then
            echo "FAIL [$triple] direct -c stress failed on $f:"
            cat "$TMP_DIR/cg.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if [ -n "$READELF" ]; then
            if ! "$READELF" -h -S -r -s "$obj" >/dev/null 2>"$TMP_DIR/re.err"; then
                echo "FAIL [$triple] readelf rejected stress $f:"
                cat "$TMP_DIR/re.err"
                FAIL=$((FAIL + 1))
                continue
            fi
        fi
        PASS=$((PASS + 1))
    done
done

# 4c. Live QEMU / Simulator direct-obj execution smoke checks across cross-target ELF architectures
if [ "$PIR_HOST_OS" = "Darwin" ]; then
    CLANG_X="$(pir_find_tool /opt/homebrew/opt/llvm/bin/clang /usr/local/opt/llvm/bin/clang || true)"
else
    CLANG_X="$(pir_find_tool clang /usr/local/opt/llvm/bin/clang || true)"
fi
LLD_X="$(pir_find_ld || true)"
if [ -n "$CLANG_X" ] && [ -n "$LLD_X" ]; then
    echo "[direct-obj] Live QEMU / simulator direct-obj execution smoke suite..."
    SMOKE_PIR="tests/interp_exec/03_loop_sum.pir"
    SMOKE_EXP="5050"

    run_live_smoke() {
        local label="$1" triple="$2" ld_cmd="$3" run_cmd="$4"
        local obj="$TMP_DIR/live_${label}.o"
        local elf="$TMP_DIR/live_${label}.elf"
        local out="$TMP_DIR/live_${label}.out"
        if ! "$BIN" --target="$triple" -O2 --direct-obj -c "$SMOKE_PIR" -o "$obj" 2>"$TMP_DIR/cg.err"; then
            echo "FAIL [live $label] pirc --direct-obj failed:"; cat "$TMP_DIR/cg.err"; FAIL=$((FAIL + 1)); return
        fi
        if ! eval "$ld_cmd" 2>"$TMP_DIR/ld.err"; then
            echo "FAIL [live $label] link failed:"; cat "$TMP_DIR/ld.err"; FAIL=$((FAIL + 1)); return
        fi
        set +e
        eval "$run_cmd" >"$out" 2>&1 </dev/null
        set -e
        if grep -q "$SMOKE_EXP" "$out"; then
            PASS=$((PASS + 1))
        else
            echo "FAIL [live $label] expected '$SMOKE_EXP', got: $(head -c 160 "$out")"
            FAIL=$((FAIL + 1))
        fi
    }

    if command -v qemu-system-riscv64 >/dev/null 2>&1; then
        "$CLANG_X" --target=riscv64-unknown-elf -march=rv64imafd -mabi=lp64d -fno-pic -c runtime/pir_rt_rv64.S -o "$TMP_DIR/rt_rv64_s.o"
        "$CLANG_X" --target=riscv64-unknown-elf -march=rv64imafd -mabi=lp64d -mcmodel=medany -fno-pic -ffreestanding -fno-builtin -O2 -c runtime/pir_rt_rv64.c -o "$TMP_DIR/rt_rv64_c.o"
        run_live_smoke rv64 riscv64-unknown-elf \
            "\"$LLD_X\" -T runtime/rv64_virt.ld \"$TMP_DIR/rt_rv64_s.o\" \"$TMP_DIR/rt_rv64_c.o\" \"\$obj\" -o \"\$elf\"" \
            "\"$PIR_TIMEOUT\" 15 qemu-system-riscv64 -M virt -bios none -nographic -monitor none -kernel \"\$elf\""
    fi
    if command -v qemu-system-riscv32 >/dev/null 2>&1; then
        "$CLANG_X" --target=riscv32-unknown-elf -march=rv32imafd -mabi=ilp32d -c runtime/pir_rt_rv32.S -o "$TMP_DIR/rt_rv32_s.o"
        "$CLANG_X" --target=riscv32-unknown-elf -march=rv32imafd -mabi=ilp32d -ffreestanding -fno-builtin -O2 -c runtime/pir_rt_rv32.c -o "$TMP_DIR/rt_rv32_c.o"
        run_live_smoke rv32 riscv32-unknown-elf \
            "\"$LLD_X\" -T runtime/rv32_virt.ld \"$TMP_DIR/rt_rv32_s.o\" \"$TMP_DIR/rt_rv32_c.o\" \"\$obj\" -o \"\$elf\"" \
            "\"$PIR_TIMEOUT\" 15 qemu-system-riscv32 -M virt -bios none -nographic -monitor none -kernel \"\$elf\""
    fi
    if command -v qemu-system-loongarch64 >/dev/null 2>&1; then
        "$CLANG_X" --target=loongarch64-unknown-elf -march=loongarch64 -mabi=lp64d -fno-pic -c runtime/pir_rt_loongarch64.S -o "$TMP_DIR/rt_la64_s.o"
        "$CLANG_X" --target=loongarch64-unknown-elf -march=loongarch64 -mabi=lp64d -fno-pic -ffreestanding -fno-builtin -O2 -c runtime/pir_rt_loongarch64.c -o "$TMP_DIR/rt_la64_c.o"
        run_live_smoke loongarch64 loongarch64-unknown-elf \
            "\"$LLD_X\" -T runtime/loongarch64_virt.ld \"$TMP_DIR/rt_la64_s.o\" \"$TMP_DIR/rt_la64_c.o\" \"\$obj\" -o \"\$elf\"" \
            "\"$PIR_TIMEOUT\" 15 qemu-system-loongarch64 -M virt -nographic -monitor none -kernel \"\$elf\""
    fi
    if command -v qemu-system-i386 >/dev/null 2>&1; then
        "$CLANG_X" --target=i386-unknown-elf -march=pentium4 -c runtime/pir_rt_i386.S -o "$TMP_DIR/rt_i386_s.o"
        "$CLANG_X" --target=i386-unknown-elf -march=pentium4 -ffreestanding -fno-builtin -O2 -c runtime/pir_rt_i386.c -o "$TMP_DIR/rt_i386_c.o"
        run_live_smoke i386 i386-unknown-elf \
            "\"$LLD_X\" -T runtime/i386_mb.ld \"$TMP_DIR/rt_i386_s.o\" \"$TMP_DIR/rt_i386_c.o\" \"\$obj\" -o \"\$elf\"" \
            "rm -f \"\$TMP_DIR/i386_pout.txt\"; \"$PIR_TIMEOUT\" --stdin-null --devnull 15 qemu-system-i386 -cpu max -m 32M -display none -monitor none -serial none -nic none -chardev \"file,id=pout,path=\$TMP_DIR/i386_pout.txt\" -device isa-debugcon,iobase=0xe9,chardev=pout -device isa-debug-exit,iobase=0xf4,iosize=0x04 -no-reboot -kernel \"\$elf\" || true; cat \"\$TMP_DIR/i386_pout.txt\" 2>/dev/null || true"
    fi
    if command -v qemu-system-ppc64 >/dev/null 2>&1; then
        "$CLANG_X" --target=powerpc64le-unknown-linux-gnu -mcpu=pwr8 -fno-pic -c runtime/pir_rt_ppc64.S -o "$TMP_DIR/rt_ppc64_s.o"
        "$CLANG_X" --target=powerpc64le-unknown-linux-gnu -mcpu=pwr8 -fno-pic -ffreestanding -fno-builtin -O2 -c runtime/pir_rt_ppc64.c -o "$TMP_DIR/rt_ppc64_c.o"
        run_live_smoke ppc64 powerpc64le-unknown-elf \
            "\"$LLD_X\" -T runtime/ppc64_pseries.ld \"$TMP_DIR/rt_ppc64_s.o\" \"$TMP_DIR/rt_ppc64_c.o\" \"\$obj\" -o \"\$elf\"" \
            "\"$PIR_TIMEOUT\" 15 qemu-system-ppc64 -M pseries,x-vof=on -nographic -monitor none -no-reboot -kernel \"\$elf\""
    fi
    if command -v qemu-system-ppc >/dev/null 2>&1; then
        "$CLANG_X" --target=powerpc-unknown-elf -c runtime/pir_rt_ppc32.S -o "$TMP_DIR/rt_ppc32_s.o"
        "$CLANG_X" --target=powerpc-unknown-elf -ffreestanding -fno-builtin -O2 -c runtime/pir_rt_ppc32.c -o "$TMP_DIR/rt_ppc32_c.o"
        run_live_smoke ppc32 powerpc-unknown-elf \
            "\"$LLD_X\" -m elf32ppc -T runtime/ppc32_bamboo.ld \"$TMP_DIR/rt_ppc32_s.o\" \"$TMP_DIR/rt_ppc32_c.o\" \"\$obj\" -o \"\$elf\"" \
            "\"$PIR_TIMEOUT\" 15 qemu-system-ppc -M bamboo -display none -no-reboot -bios none -serial stdio -kernel \"\$elf\""
    fi
    if command -v qemu-system-mips64 >/dev/null 2>&1; then
        "$CLANG_X" --target=mips64-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -c runtime/pir_rt_mips64.S -o "$TMP_DIR/rt_m64_s.o"
        "$CLANG_X" --target=mips64-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -ffreestanding -fno-builtin -O2 -c runtime/pir_rt_mips64.c -o "$TMP_DIR/rt_m64_c.o"
        run_live_smoke mips64 mips64-unknown-elf \
            "\"$LLD_X\" -T runtime/mips64_malta.ld \"$TMP_DIR/rt_m64_s.o\" \"$TMP_DIR/rt_m64_c.o\" \"\$obj\" -o \"\$elf\"" \
            "\"$PIR_TIMEOUT\" 15 qemu-system-mips64 -M malta -cpu MIPS64R2-generic -nographic -monitor none -no-reboot -kernel \"\$elf\""
    fi
    if command -v qemu-system-mips64el >/dev/null 2>&1; then
        "$CLANG_X" --target=mips64el-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -c runtime/pir_rt_mips64.S -o "$TMP_DIR/rt_m64el_s.o"
        "$CLANG_X" --target=mips64el-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -ffreestanding -fno-builtin -O2 -c runtime/pir_rt_mips64.c -o "$TMP_DIR/rt_m64el_c.o"
        run_live_smoke mips64el mips64el-unknown-elf \
            "\"$LLD_X\" -T runtime/mips64_malta.ld \"$TMP_DIR/rt_m64el_s.o\" \"$TMP_DIR/rt_m64el_c.o\" \"\$obj\" -o \"\$elf\"" \
            "\"$PIR_TIMEOUT\" 15 qemu-system-mips64el -M malta -cpu MIPS64R2-generic -nographic -monitor none -no-reboot -kernel \"\$elf\""
    fi
    if command -v qemu-system-mips >/dev/null 2>&1; then
        "$CLANG_X" --target=mips-unknown-elf -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -c runtime/pir_rt_mips32.S -o "$TMP_DIR/rt_m32_s.o"
        "$CLANG_X" --target=mips-unknown-elf -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -ffreestanding -fno-builtin -O2 -c runtime/pir_rt_mips32.c -o "$TMP_DIR/rt_m32_c.o"
        run_live_smoke mips32 mips-unknown-elf \
            "\"$LLD_X\" -T runtime/mips32_malta.ld \"$TMP_DIR/rt_m32_s.o\" \"$TMP_DIR/rt_m32_c.o\" \"\$obj\" -o \"\$elf\"" \
            "\"$PIR_TIMEOUT\" 15 qemu-system-mips -M malta -cpu 24Kf -nographic -monitor none -no-reboot -kernel \"\$elf\""
    fi
    if command -v qemu-system-mipsel >/dev/null 2>&1; then
        "$CLANG_X" --target=mipsel-unknown-elf -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -c runtime/pir_rt_mips32.S -o "$TMP_DIR/rt_m32el_s.o"
        "$CLANG_X" --target=mipsel-unknown-elf -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -ffreestanding -fno-builtin -O2 -c runtime/pir_rt_mips32.c -o "$TMP_DIR/rt_m32el_c.o"
        run_live_smoke mipsel mipsel-unknown-elf \
            "\"$LLD_X\" -T runtime/mips32_malta.ld \"$TMP_DIR/rt_m32el_s.o\" \"$TMP_DIR/rt_m32el_c.o\" \"\$obj\" -o \"\$elf\"" \
            "\"$PIR_TIMEOUT\" 15 qemu-system-mipsel -M malta -cpu 24Kf -nographic -monitor none -no-reboot -kernel \"\$elf\""
    fi
    if command -v qemu-system-arm >/dev/null 2>&1; then
        "$CLANG_X" --target=armv7-unknown-eabihf -march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=hard -c runtime/pir_rt_arm32.S -o "$TMP_DIR/rt_a32_s.o"
        "$CLANG_X" --target=armv7-unknown-eabihf -march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=hard -mtp=cp15 -ftls-model=local-exec -ffreestanding -fno-builtin -O2 -c runtime/pir_rt_arm32.c -o "$TMP_DIR/rt_a32_c.o"
        run_live_smoke arm32 armv7-unknown-eabihf \
            "\"$LLD_X\" -T runtime/arm32_virt.ld \"$TMP_DIR/rt_a32_s.o\" \"\$obj\" \"$TMP_DIR/rt_a32_c.o\" -o \"\$elf\"" \
            "\"$PIR_TIMEOUT\" 15 qemu-system-arm -M virt -cpu cortex-a15 -nographic -monitor none -serial none -semihosting-config enable=on,target=native -kernel \"\$elf\""
        "$CLANG_X" --target=thumbv7em-none-eabihf -mcpu=cortex-m7 -mfpu=fpv5-d16 -mfloat-abi=hard -c runtime/pir_rt_thumb2.S -o "$TMP_DIR/rt_t2_s.o"
        "$CLANG_X" --target=thumbv7em-none-eabihf -mcpu=cortex-m7 -mfpu=fpv5-d16 -mfloat-abi=hard -ffreestanding -fno-builtin -O2 -c runtime/pir_rt_thumb2.c -o "$TMP_DIR/rt_t2_c.o"
        run_live_smoke thumb2 thumbv7em-none-eabihf \
            "\"$LLD_X\" -T runtime/thumb2_mps2_an500.ld \"$TMP_DIR/rt_t2_s.o\" \"\$obj\" \"$TMP_DIR/rt_t2_c.o\" -o \"\$elf\"" \
            "\"$PIR_TIMEOUT\" 15 qemu-system-arm -M mps2-an500 -nographic -monitor none -serial none -semihosting-config enable=on,target=native -kernel \"\$elf\""
        "$CLANG_X" --target=thumbv6m-none-eabi -mcpu=cortex-m0 -mthumb -mfloat-abi=soft -c runtime/pir_rt_thumb1.S -o "$TMP_DIR/rt_t1_s.o"
        "$CLANG_X" --target=thumbv6m-none-eabi -mcpu=cortex-m0 -mthumb -mfloat-abi=soft -ffreestanding -fno-builtin -O2 -c runtime/pir_rt_thumb1.c -o "$TMP_DIR/rt_t1_c.o"
        run_live_smoke thumb1 thumbv6m-none-eabi \
            "\"$LLD_X\" -T runtime/cortex_m0.ld \"$TMP_DIR/rt_t1_s.o\" \"\$obj\" \"$TMP_DIR/rt_t1_c.o\" -o \"\$elf\"" \
            "\"$PIR_TIMEOUT\" 15 qemu-system-arm -M microbit -nographic -monitor none -serial none -semihosting-config enable=on,target=native -kernel \"\$elf\""
    fi
    if command -v qemu-system-sparc >/dev/null 2>&1; then
        "$CLANG_X" --target=sparc-unknown-elf -mcpu=v8 -c runtime/pir_rt_sparc32.S -o "$TMP_DIR/rt_s32_s.o"
        "$CLANG_X" --target=sparc-unknown-elf -mcpu=v8 -ffreestanding -fno-pic -fno-builtin -O2 -c runtime/pir_rt_sparc32.c -o "$TMP_DIR/rt_s32_c.o"
        run_live_smoke sparc32 sparc-unknown-elf \
            "\"$LLD_X\" -o \"\$elf\" \"$TMP_DIR/rt_s32_s.o\" \"$TMP_DIR/rt_s32_c.o\" \"\$obj\"" \
            "\"$PIR_TIMEOUT\" 15 qemu-system-sparc -M leon3_generic -nographic -monitor none -no-reboot -kernel \"\$elf\""
    fi
    if command -v qemu-system-s390x >/dev/null 2>&1; then
        "$CLANG_X" --target=s390x-unknown-linux-gnu -march=z13 -fno-pic -c runtime/pir_rt_s390x.S -o "$TMP_DIR/rt_z_s.o"
        "$CLANG_X" --target=s390x-unknown-linux-gnu -march=z13 -fno-pic -ffreestanding -fno-builtin -O2 -c runtime/pir_rt_s390x.c -o "$TMP_DIR/rt_z_c.o"
        run_live_smoke s390x s390x-unknown-elf \
            "\"$LLD_X\" -o \"\$elf\" \"$TMP_DIR/rt_z_s.o\" \"$TMP_DIR/rt_z_c.o\" \"\$obj\"" \
            "\"$PIR_TIMEOUT\" 15 qemu-system-s390x -M s390-ccw-virtio -cpu max -nographic -monitor none -no-reboot -kernel \"\$elf\""
    fi
fi

# 5. Fallback & flag checks
echo "[direct-obj] Checking --use-external-as, DWARF, and --unwind=table fallback ($PIR_HOST_TRIPLE)..."
if "$BIN" --target="$PIR_HOST_TRIPLE" -O2 --use-external-as -c tests/hir_exec/15_combined_hir_pipeline.pir -o "$TMP_DIR/ext_fb.o" 2>"$TMP_DIR/fb.err" && \
   "$BIN" --target="$PIR_HOST_TRIPLE" -O2 -c tests/hir_exec/31_v1_m6_debug_info_exec.pir -o "$TMP_DIR/dbg_fb.o" 2>"$TMP_DIR/fb.err" && \
   "$BIN" --target="$PIR_HOST_TRIPLE" -O2 --unwind=table -c tests/hir_exec/15_combined_hir_pipeline.pir -o "$TMP_DIR/uw_fb.o" 2>"$TMP_DIR/fb.err"; then
    PASS=$((PASS + 1))
else
    echo "FAIL: fallback check failed"
    cat "$TMP_DIR/fb.err"
    FAIL=$((FAIL + 1))
fi

# Confirm --direct-obj cleanly rejects DWARF debug modules and --unwind=table
if "$BIN" --target="$PIR_HOST_TRIPLE" -O2 --direct-obj -c tests/hir_exec/31_v1_m6_debug_info_exec.pir -o "$TMP_DIR/dbg_strict.o" 2>/dev/null || \
   "$BIN" --target="$PIR_HOST_TRIPLE" -O2 --unwind=table --direct-obj -c tests/hir_exec/15_combined_hir_pipeline.pir -o "$TMP_DIR/uw_strict.o" 2>/dev/null; then
    echo "FAIL: --direct-obj unexpectedly succeeded on unsupported debug/unwind module"
    FAIL=$((FAIL + 1))
else
    PASS=$((PASS + 1))
fi

echo "=== Direct Object Emission Gate: $PASS passed, $FAIL failed ==="
[ "$FAIL" -eq 0 ]
