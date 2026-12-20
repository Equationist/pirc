#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Cross-Frontend x Cross-Target Live Emulator Portability Matrix Gate.
#
# Compiles a dedicated portability probe program (testing mixed-width struct
# layout & padding, array-of-struct stride, 10-arg stack-spilled calling
# conventions, by-value struct ABI & isolation, recursion & callee-saved
# registers, sub-word signed/unsigned widening & div/mod/shifts, initialized
# globals, and switch/case dispatch -> exact exit code 42, or 1..8 on failure)
# for EVERY built frontend language (all 20 frontends) and executes EVERY
# combination LIVE in emulators/simulators across ALL 119 canonical target
# triples reported by `pirc --list-targets`.
#
# Usage:
#   bash tests/portability/run_portability_matrix.sh [options]
# Options:
#   --pirc=<path>         Path to pirc binary (default: ./build/pirc)
#   --pirld=<path>        Path to pirld binary (default: ./build/pirld)
#   --opt=<flag>          Optimization flag for pirc (default: -O1, keeps ABI calls out-of-line)
#   --all                 Test ALL canonical target triples from --list-targets (default)
#   --arch-rep            Test 1 representative triple per distinct ISA/ABI/endian/OS profile (~44 targets)
#   --frontends=<list>    Comma-separated subset of frontends (e.g. cc,zig,ada,f77)
#   --targets=<list>      Comma-separated subset of target triples
#   -j <N> | --jobs=<N>   Parallel worker count (default: min(8, ncpu))
#   --report=<file>       Write full matrix table & failure diagnostics to file
#   --no-uefi             Skip slow OVMF UEFI boots (or include by default)
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PIRC="${PIRC:-$ROOT/build/pirc}"
PIRLD="${PIRLD:-$ROOT/build/pirld}"
OPT="${PORT_OPT:--O1}"
MODE="all"
FE_FILTER="${PORT_FRONTENDS:-}"
TGT_FILTER="${PORT_TARGETS:-}"
REPORT_FILE="${PORT_REPORT:-}"
SKIP_UEFI=0
NCPU="$( (nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4) )"
JOBS="${PORT_JOBS:-$(( NCPU > 8 ? 8 : NCPU ))}"

for arg in "$@"; do
    case "$arg" in
        --pirc=*)      PIRC="${arg#*=}" ;;
        --pirld=*)     PIRLD="${arg#*=}" ;;
        --opt=*)       OPT="${arg#*=}" ;;
        --all)         MODE="all" ;;
        --arch-rep)    MODE="arch-rep" ;;
        --frontends=*) FE_FILTER="${arg#*=}" ;;
        --targets=*)   TGT_FILTER="${arg#*=}" ;;
        --jobs=*)      JOBS="${arg#*=}" ;;
        -j*)           JOBS="${arg#-j}" ;;
        --report=*)    REPORT_FILE="${arg#*=}" ;;
        --no-uefi)     SKIP_UEFI=1 ;;
        -h|--help)
            sed -n '1,30p' "$0"
            exit 0
            ;;
        *)
            echo "Unknown option: $arg" >&2
            exit 2
            ;;
    esac
done

# Resolve PIRC/PIRLD to absolute paths
case "$PIRC" in /*) ;; *) PIRC="$ROOT/$PIRC" ;; esac
case "$PIRLD" in /*) ;; *) PIRLD="$ROOT/$PIRLD" ;; esac

if [ ! -x "$PIRC" ]; then
    echo "ERROR: pirc not found at $PIRC (run 'make' first)" >&2
    exit 1
fi
if [ ! -x "$PIRLD" ]; then
    echo "ERROR: pirld not found at $PIRLD (run 'make' first)" >&2
    exit 1
fi

TMP="$(mktemp -d "${TMPDIR:-/tmp}/pir_port_matrix.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/tools" "$TMP/rt" "$TMP/res" "$TMP/work"

. "$ROOT/tests/lib/host_env.sh"

find_tool() {
    local name="$1"
    for cand in "/opt/homebrew/opt/llvm/bin/$name" "/usr/local/opt/llvm/bin/$name" \
                "/opt/homebrew/bin/$name" "/usr/local/bin/$name" "$name"; do
        if [ -x "$cand" ] || command -v "$cand" >/dev/null 2>&1; then
            command -v "$cand" 2>/dev/null || echo "$cand"
            return 0
        fi
    done
    return 1
}

CLANG="$(find_tool clang || true)"
OBJCOPY="$(find_tool llvm-objcopy || true)"
NODE_BIN="$(find_tool node || true)"
UCSIM_Z80="$(find_tool ucsim_z80 || true)"
UCSIM_STM8="$(find_tool ucsim_stm8 || true)"
LD_BIN="$PIRLD"
OVMF_X64=""
for cand in /opt/homebrew/share/qemu/edk2-x86_64-code.fd /usr/local/share/qemu/edk2-x86_64-code.fd \
            /usr/share/OVMF/OVMF_CODE.fd /usr/share/qemu/edk2-x86_64-code.fd; do
    [ -f "$cand" ] && { OVMF_X64="$cand"; break; }
done
OVMF_A64=""
for cand in /opt/homebrew/share/qemu/edk2-aarch64-code.fd /usr/local/share/qemu/edk2-aarch64-code.fd \
            /usr/share/AAVMF/AAVMF_CODE.fd /usr/share/qemu/edk2-aarch64-code.fd; do
    [ -f "$cand" ] && { OVMF_A64="$cand"; break; }
done

echo "=== PIR Cross-Frontend x Cross-Target Portability Matrix ==="
echo "  pirc:    $PIRC ($OPT)"
echo "  pirld:   $PIRLD"
echo "  clang:   ${CLANG:-none}"
echo "  node:    ${NODE_BIN:-none}"
echo "  mode:    $MODE (jobs=$JOBS)"

# ---------------------------------------------------------------------------
# 1. Build small host helper tools once
# ---------------------------------------------------------------------------
PIR_TIMEOUT="$TMP/tools/pir_run_timeout"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror \
    "$ROOT/tests/tools/pir_run_timeout.c" -o "$PIR_TIMEOUT"

M68K_AS="$TMP/tools/m68k_as"
XT_ASLD="$TMP/tools/xtensa_as_ld"
MSP_SIM="$TMP/tools/msp430_sim"
PIC18_SIM="$TMP/tools/pic18_as_sim"
PIC16_SIM="$TMP/tools/pic16_as_sim"
I8051_SIM="$TMP/tools/i8051_as_sim"
Z80_TOOL="$TMP/tools/z80_tool"
STM8_TOOL="$TMP/tools/stm8_elf_tool"
MOS65_SIM="$TMP/tools/mos65_as_sim"
I8086_TOOL="$TMP/tools/i8086_tool"
PIC24_SIM="$TMP/tools/pic24_sim"
S390_LD="$TMP/tools/s390x_ld"
SPARC32_LD="$TMP/tools/sparc32_ld"
WIN_X64_RUN="$TMP/tools/win64_coff_run"
WIN_A64_RUN="$TMP/tools/win64_a64_coff_run"

cc -std=c99 -O2 "$ROOT/tests/m68k_exec/m68k_as.c" -o "$M68K_AS"
cc -std=c99 -O2 "$ROOT/tests/xtensa_exec/xtensa_as_ld.c" -o "$XT_ASLD"
cc -std=c99 -O2 "$ROOT/tests/msp430_exec/msp430_sim.c" -o "$MSP_SIM"
cc -std=c99 -O2 "$ROOT/tests/pic18_exec/pic18_as_sim.c" -o "$PIC18_SIM"
cc -std=c99 -O2 "$ROOT/tests/pic16_exec/pic16_as_sim.c" -o "$PIC16_SIM"
cc -std=c99 -O2 "$ROOT/tests/i8051_exec/i8051_as_sim.c" -o "$I8051_SIM"
cc -std=c99 -O2 "$ROOT/tests/z80_exec/z80_tool.c" -o "$Z80_TOOL"
cc -std=c99 -O2 "$ROOT/tests/stm8_exec/stm8_elf_tool.c" -o "$STM8_TOOL"
cc -std=c99 -O2 "$ROOT/tests/mos65_exec/mos65_as_sim.c" -o "$MOS65_SIM"
cc -std=c99 -O2 "$ROOT/tests/i8086_exec/i8086_tool.c" -o "$I8086_TOOL"
cc -std=c99 -O2 "$ROOT/tests/pic24_exec/pic24_sim.c" -o "$PIC24_SIM"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 "$ROOT/tests/s390x_exec/s390x_ld.c" -o "$S390_LD"
cc -std=c99 -O2 "$ROOT/tests/sparc32_exec/sparc32_ld.c" -o "$SPARC32_LD"

if [ "$PIR_HOST_OS" = "Darwin" ]; then
    cc -arch arm64  -std=c99 -O2 "$ROOT/tests/windows_exec/win64_a64_coff_run.c" -o "$WIN_A64_RUN" -lm 2>/dev/null || WIN_A64_RUN=""
    if pir_has_rosetta; then
        cc -arch x86_64 -std=c99 -O2 "$ROOT/tests/windows_exec/win64_coff_run.c" -o "$WIN_X64_RUN" -lm 2>/dev/null || WIN_X64_RUN=""
    else
        WIN_X64_RUN=""
    fi
else
    WIN_A64_RUN=""
    WIN_X64_RUN=""
fi

# ---------------------------------------------------------------------------
# 2. Target triple -> emulator profile key mapping (covers all 119 triples)
# ---------------------------------------------------------------------------
target_to_key() {
    case "$1" in
        aarch64-apple-darwin)         echo "macos_arm64" ;;
        x86_64-apple-darwin)          echo "macos_x64" ;;
        aarch64-pc-windows-msvc)      echo "win_arm64" ;;
        x86_64-pc-windows-msvc)       echo "win_x64" ;;
        x86_64-unknown-uefi)          echo "uefi_x64" ;;
        aarch64-unknown-uefi)         echo "uefi_arm64" ;;
        x86_64-*)                     echo "x64_elf" ;;
        aarch64-*)                    echo "a64_elf" ;;
        riscv64-*)                    echo "rv64" ;;
        riscv32ec-*)                  echo "rv32ec" ;;
        riscv32imac-*)                echo "rv32imac" ;;
        riscv32imafc-*)               echo "rv32imafc" ;;
        riscv32-*)                    echo "rv32" ;;
        powerpc64le-*)                echo "ppc64le" ;;
        powerpc64-*)                  echo "ppc64be" ;;
        powerpc-*)                    echo "ppc32" ;;
        sparc64-*)                    echo "sparc64" ;;
        sparc-*)                      echo "sparc32" ;;
        mips64el-*)                   echo "mips64el" ;;
        mips64-*)                     echo "mips64" ;;
        mipsel-*)                     echo "mips32el" ;;
        mips-*)                       echo "mips32" ;;
        loongarch64-*)                echo "loongarch64" ;;
        s390x-*)                      echo "s390x" ;;
        i386-*)                       echo "i386" ;;
        armv7-*-gnueabi|armv7-none-eabi)    echo "armv7_sf" ;;
        armv7-*)                      echo "armv7_hf" ;;
        armv6-*-gnueabi|armv6-none-eabi)    echo "armv6_sf" ;;
        armv6-*)                      echo "armv6_hf" ;;
        armv5te-*)                    echo "armv5te" ;;
        armv4t-*)                     echo "armv4t" ;;
        thumbv7em-*)                  echo "thumbv7em" ;;
        thumbv7m-*)                   echo "thumbv7m" ;;
        thumbv8m.main-*-eabihf)       echo "thumbv8m_main_hf" ;;
        thumbv8m.main-*)              echo "thumbv8m_main_sf" ;;
        thumbv8m.base-*)              echo "thumbv8m_base" ;;
        thumbv6m-*)                   echo "thumbv6m" ;;
        m68k-*)                       echo "m68k" ;;
        xtensa-*)                     echo "xtensa" ;;
        avr-*)                        echo "avr" ;;
        msp430-*)                     echo "msp430" ;;
        pic18-*)                      echo "pic18" ;;
        pic16-*)                      echo "pic16" ;;
        i8051-*)                      echo "i8051" ;;
        z80-*)                        echo "z80" ;;
        stm8-*)                       echo "stm8" ;;
        mos6502-*)                    echo "mos6502" ;;
        mos65c02-*)                   echo "mos65c02" ;;
        mos65816-*)                   echo "mos65816" ;;
        i8086-*)                      echo "i8086" ;;
        pic24-*)                      echo "pic24" ;;
        *)                            echo "unknown" ;;
    esac
}

# ---------------------------------------------------------------------------
# 3. Discover active frontends & targets
# ---------------------------------------------------------------------------
ALL_FES=()
[ -x "$ROOT/frontends/cc-pir/cc-pir" ]              && ALL_FES+=("cc")
[ -x "$ROOT/frontends/f77-pir/f77-pir" ]            && ALL_FES+=("f77")
[ -x "$ROOT/frontends/ada-pir/ada-pir" ]            && ALL_FES+=("ada")
[ -x "$ROOT/frontends/m2-pir/bin/m2-pir" ]          && ALL_FES+=("m2")
[ -x "$ROOT/frontends/o7-pir/bin/o7-pir" ]          && ALL_FES+=("o7")
[ -x "$ROOT/frontends/p5-pir/bin/p5-pir" ]          && ALL_FES+=("p5")
[ -x "$ROOT/frontends/a68-pir/bin/a68-pir" ]        && ALL_FES+=("a68")
[ -x "$ROOT/frontends/pl1-pir/bin/pl1-pir" ]        && ALL_FES+=("pl1")
[ -x "$ROOT/frontends/basic-pir/bin/basic-pir" ]    && ALL_FES+=("basic")
[ -x "$ROOT/frontends/cobol-pir/bin/cobol-pir" ]    && ALL_FES+=("cobol")
[ -x "$ROOT/frontends/zig-pir/bin/zig-pir" ]        && ALL_FES+=("zig")
[ -x "$ROOT/frontends/dmd-pir/bin/dmd-pir" ]        && ALL_FES+=("dmd")
[ -x "$ROOT/frontends/nim-pir/bin/nim-pir" ]        && ALL_FES+=("nim")
[ -x "$ROOT/frontends/c2-pir/bin/c2-pir" ]          && ALL_FES+=("c2")
[ -x "$ROOT/frontends/c3-pir/bin/c3-pir" ]          && ALL_FES+=("c3")
[ -x "$ROOT/frontends/hare-pir/bin/hare-pir" ]      && ALL_FES+=("hare")
[ -x "$ROOT/frontends/v-pir/bin/v-pir" ]            && ALL_FES+=("v")
[ -x "$ROOT/frontends/blaise-pir/bin/blaise-pir" ]  && ALL_FES+=("blaise")
[ -x "$ROOT/frontends/fpc-pir/bin/fpc-pir" ]        && ALL_FES+=("fpc")
[ -x "$ROOT/frontends/fbc-pir/bin/fbc-pir" ]        && ALL_FES+=("fbc")

FRONTENDS=()
if [ -n "$FE_FILTER" ]; then
    IFS=',' read -ra want_fes <<< "$FE_FILTER"
    for w in "${want_fes[@]}"; do
        for f in "${ALL_FES[@]}"; do
            [ "$w" = "$f" ] && FRONTENDS+=("$f")
        done
    done
else
    FRONTENDS=("${ALL_FES[@]}")
fi

TARGETS=()
if [ -n "$TGT_FILTER" ]; then
    IFS=',' read -ra TARGETS <<< "$TGT_FILTER"
elif [ "$MODE" = "arch-rep" ]; then
    TARGETS=(
        "aarch64-apple-darwin"
        "x86_64-apple-darwin"
        "aarch64-pc-windows-msvc"
        "x86_64-pc-windows-msvc"
        "x86_64-unknown-uefi"
        "aarch64-unknown-uefi"
        "x86_64-unknown-linux-gnu"
        "aarch64-unknown-linux-gnu"
        "riscv64-unknown-linux-gnu"
        "powerpc64le-unknown-linux-gnu"
        "powerpc64-unknown-linux-gnu"
        "sparc64-unknown-linux-gnu"
        "mips64-unknown-linux-gnu"
        "mips64el-unknown-linux-gnu"
        "loongarch64-unknown-linux-gnu"
        "s390x-unknown-linux-gnu"
        "i386-unknown-linux-gnu"
        "armv7-unknown-linux-gnueabihf"
        "armv7-unknown-linux-gnueabi"
        "armv6-unknown-linux-gnueabihf"
        "armv6-unknown-linux-gnueabi"
        "armv5te-unknown-linux-gnueabi"
        "armv4t-unknown-linux-gnueabi"
        "thumbv7em-none-eabihf"
        "thumbv7m-none-eabi"
        "thumbv8m.main-none-eabihf"
        "thumbv8m.main-none-eabi"
        "thumbv8m.base-none-eabi"
        "thumbv6m-none-eabi"
        "riscv32-unknown-elf"
        "riscv32imac-unknown-elf"
        "riscv32imafc-unknown-elf"
        "riscv32ec-unknown-elf"
        "powerpc-unknown-linux-gnu"
        "mips-unknown-linux-gnu"
        "mipsel-unknown-linux-gnu"
        "sparc-unknown-linux-gnu"
        "m68k-unknown-linux-gnu"
        "xtensa-unknown-elf"
        "avr-unknown-elf"
        "msp430-unknown-elf"
        "pic18-unknown-elf"
        "pic16-unknown-elf"
        "i8051-unknown-elf"
        "z80-unknown-elf"
        "stm8-unknown-elf"
        "mos6502-unknown-elf"
        "mos65c02-unknown-elf"
        "mos65816-unknown-elf"
        "i8086-unknown-elf"
        "pic24-unknown-elf"
    )
else
    while IFS= read -r t; do
        [ -z "$t" ] && continue
        TARGETS+=("$t")
    done < <("$PIRC" --list-targets)
fi

if [ "$SKIP_UEFI" -eq 1 ]; then
    FILTERED_TGTS=()
    for t in "${TARGETS[@]}"; do
        case "$t" in *-uefi) continue ;; esac
        FILTERED_TGTS+=("$t")
    done
    TARGETS=("${FILTERED_TGTS[@]}")
fi

echo "  frontends (${#FRONTENDS[@]}): ${FRONTENDS[*]}"
echo "  targets   (${#TARGETS[@]}): total combos = $(( ${#FRONTENDS[@]} * ${#TARGETS[@]} ))"

# ---------------------------------------------------------------------------
# 4. Pre-build bare-metal runtimes ONCE for every needed key
# ---------------------------------------------------------------------------
build_rt() {
    local key="$1"
    [ -f "$TMP/rt/${key}.ready" ] && return 0
    local RT="$TMP/rt"
    case "$key" in
        macos_arm64|macos_x64|win_arm64|win_x64)
            ;;
        uefi_x64)
            "$PIRC" --target=x86_64-unknown-uefi -O2 -c "$ROOT/tests/portability/rt/uefi_harness.pir" -o "$RT/uefi_x64.obj" ;;
        uefi_arm64)
            "$PIRC" --target=aarch64-unknown-uefi -O2 -c "$ROOT/tests/portability/rt/uefi_harness.pir" -o "$RT/uefi_arm64.obj" ;;
        x64_elf)
            "$CLANG" --target=x86_64-unknown-elf -fno-pic -c "$ROOT/tests/portability/rt/pir_rt_x86_64_mb.S" -o "$RT/x64_elf_s.o" ;;
        a64_elf)
            "$CLANG" --target=aarch64-unknown-elf -c "$ROOT/tests/portability/rt/pir_rt_aarch64_virt.S" -o "$RT/a64_elf_s.o" ;;
        rv64)
            "$CLANG" --target=riscv64-unknown-elf -march=rv64imafd -mabi=lp64d -fno-pic -c "$ROOT/runtime/pir_rt_rv64.S" -o "$RT/rv64_s.o" &&
            "$CLANG" --target=riscv64-unknown-elf -march=rv64imafd -mabi=lp64d -mcmodel=medany -fno-pic -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_rv64.c" -o "$RT/rv64_c.o" ;;
        rv32)
            "$CLANG" --target=riscv32-unknown-elf -march=rv32imafd -mabi=ilp32d -c "$ROOT/runtime/pir_rt_rv32.S" -o "$RT/rv32_s.o" &&
            "$CLANG" --target=riscv32-unknown-elf -march=rv32imafd -mabi=ilp32d -ffreestanding -O2 -c "$ROOT/runtime/pir_rt_rv32.c" -o "$RT/rv32_c.o" ;;
        rv32imac)
            "$CLANG" --target=riscv32-unknown-elf -march=rv32imac -mabi=ilp32 -mno-relax -c "$ROOT/runtime/pir_rt_rv32.S" -o "$RT/rv32imac_s.o" &&
            "$CLANG" --target=riscv32-unknown-elf -march=rv32imac -mabi=ilp32 -mno-relax -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_rv32.c" -o "$RT/rv32imac_c.o" ;;
        rv32imafc)
            "$CLANG" --target=riscv32-unknown-elf -march=rv32imafc -mabi=ilp32f -mno-relax -c "$ROOT/runtime/pir_rt_rv32.S" -o "$RT/rv32imafc_s.o" &&
            "$CLANG" --target=riscv32-unknown-elf -march=rv32imafc -mabi=ilp32f -mno-relax -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_rv32.c" -o "$RT/rv32imafc_c.o" ;;
        rv32ec)
            "$CLANG" --target=riscv32-unknown-elf -march=rv32ec -mabi=ilp32e -mno-relax -c "$ROOT/runtime/pir_rt_rv32ec.S" -o "$RT/rv32ec_s.o" &&
            "$CLANG" --target=riscv32-unknown-elf -march=rv32ec -mabi=ilp32e -mno-relax -ffreestanding -O2 -c "$ROOT/runtime/pir_rt_rv32ec.c" -o "$RT/rv32ec_c.o" ;;
        i386)
            "$CLANG" --target=i386-unknown-elf -march=pentium4 -c "$ROOT/runtime/pir_rt_i386.S" -o "$RT/i386_s.o" &&
            "$CLANG" --target=i386-unknown-elf -march=pentium4 -ffreestanding -O2 -c "$ROOT/runtime/pir_rt_i386.c" -o "$RT/i386_c.o" ;;
        ppc64le)
            "$CLANG" --target=powerpc64le-unknown-linux-gnu -mcpu=pwr8 -fno-pic -c "$ROOT/runtime/pir_rt_ppc64.S" -o "$RT/ppc64le_s.o" &&
            "$CLANG" --target=powerpc64le-unknown-linux-gnu -mcpu=pwr8 -fno-pic -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_ppc64.c" -o "$RT/ppc64le_c.o" ;;
        ppc64be)
            "$CLANG" --target=powerpc64-unknown-freebsd -mcpu=pwr8 -c "$ROOT/runtime/pir_rt_ppc64.S" -o "$RT/ppc64be_s.o" &&
            "$CLANG" --target=powerpc64-unknown-freebsd -mcpu=pwr8 -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_ppc64.c" -o "$RT/ppc64be_c.o" ;;
        ppc32)
            "$CLANG" --target=powerpc-unknown-elf -c "$ROOT/runtime/pir_rt_ppc32.S" -o "$RT/ppc32_s.o" &&
            "$CLANG" --target=powerpc-unknown-elf -ffreestanding -O2 -c "$ROOT/runtime/pir_rt_ppc32.c" -o "$RT/ppc32_c.o" ;;
        armv7_hf)
            "$CLANG" --target=armv7-unknown-eabihf -march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=hard -c "$ROOT/runtime/pir_rt_arm32.S" -o "$RT/armv7_hf_s.o" &&
            "$CLANG" --target=armv7-unknown-eabihf -march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=hard -mtp=cp15 -ftls-model=local-exec -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_arm32.c" -o "$RT/armv7_hf_c.o" ;;
        armv7_sf)
            "$CLANG" --target=armv7-unknown-eabi -march=armv7-a -mfloat-abi=soft -c "$ROOT/runtime/pir_rt_arm32.S" -o "$RT/armv7_sf_s.o" &&
            "$CLANG" --target=armv7-unknown-eabi -march=armv7-a -mfloat-abi=soft -mtp=cp15 -ftls-model=local-exec -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_arm32.c" -o "$RT/armv7_sf_c.o" ;;
        armv6_hf)
            "$CLANG" --target=armv6-none-eabihf -march=armv6 -marm -mfpu=vfp -mfloat-abi=hard -c "$ROOT/runtime/pir_rt_arm32.S" -o "$RT/armv6_hf_s.o" &&
            "$CLANG" --target=armv6-none-eabihf -march=armv6 -marm -mfpu=vfp -mfloat-abi=hard -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_arm32.c" -o "$RT/armv6_hf_c.o" ;;
        armv6_sf)
            "$CLANG" --target=armv6-none-eabi -march=armv6 -marm -mfloat-abi=soft -c "$ROOT/runtime/pir_rt_arm32.S" -o "$RT/armv6_sf_s.o" &&
            "$CLANG" --target=armv6-none-eabi -march=armv6 -marm -mfloat-abi=soft -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_arm32.c" -o "$RT/armv6_sf_c.o" ;;
        armv5te)
            "$CLANG" --target=armv5te-none-eabi -march=armv5te -marm -mfloat-abi=soft -c "$ROOT/runtime/pir_rt_arm32.S" -o "$RT/armv5te_s.o" &&
            "$CLANG" --target=armv5te-none-eabi -march=armv5te -marm -mfloat-abi=soft -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_arm32.c" -o "$RT/armv5te_c.o" ;;
        armv4t)
            "$CLANG" --target=armv4t-none-eabi -march=armv4t -marm -mfloat-abi=soft -c "$ROOT/runtime/pir_rt_arm32.S" -o "$RT/armv4t_s.o" &&
            "$CLANG" --target=armv4t-none-eabi -march=armv4t -marm -mfloat-abi=soft -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_arm32.c" -o "$RT/armv4t_c.o" ;;
        thumbv7em)
            "$CLANG" --target=thumbv7em-none-eabihf -mcpu=cortex-m7 -mfpu=fpv5-d16 -mfloat-abi=hard -c "$ROOT/runtime/pir_rt_thumb2.S" -o "$RT/thumbv7em_s.o" &&
            "$CLANG" --target=thumbv7em-none-eabihf -mcpu=cortex-m7 -mfpu=fpv5-d16 -mfloat-abi=hard -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_thumb2.c" -o "$RT/thumbv7em_c.o" ;;
        thumbv7m)
            "$CLANG" --target=thumbv7m-none-eabi -mcpu=cortex-m3 -mthumb -mfloat-abi=soft -c "$ROOT/runtime/pir_rt_thumb2.S" -o "$RT/thumbv7m_s.o" &&
            "$CLANG" --target=thumbv7m-none-eabi -mcpu=cortex-m3 -mthumb -mfloat-abi=soft -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_thumb2.c" -o "$RT/thumbv7m_c.o" ;;
        thumbv8m_main_hf)
            "$CLANG" --target=thumbv8m.main-none-eabihf -march=armv8-m.main -mthumb -mfpu=fpv5-d16 -mfloat-abi=hard -c "$ROOT/runtime/pir_rt_thumb2.S" -o "$RT/thumbv8m_main_hf_s.o" &&
            "$CLANG" --target=thumbv8m.main-none-eabihf -march=armv8-m.main -mthumb -mfpu=fpv5-d16 -mfloat-abi=hard -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_thumb2.c" -o "$RT/thumbv8m_main_hf_c.o" ;;
        thumbv8m_main_sf)
            "$CLANG" --target=thumbv8m.main-none-eabi -march=armv8-m.main -mthumb -mfloat-abi=soft -c "$ROOT/runtime/pir_rt_thumb2.S" -o "$RT/thumbv8m_main_sf_s.o" &&
            "$CLANG" --target=thumbv8m.main-none-eabi -march=armv8-m.main -mthumb -mfloat-abi=soft -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_thumb2.c" -o "$RT/thumbv8m_main_sf_c.o" ;;
        thumbv8m_base)
            "$CLANG" --target=thumbv8m.base-none-eabi -march=armv8-m.base -mthumb -mfloat-abi=soft -c "$ROOT/runtime/pir_rt_thumb1.S" -o "$RT/thumbv8m_base_s.o" &&
            "$CLANG" --target=thumbv8m.base-none-eabi -march=armv8-m.base -mthumb -mfloat-abi=soft -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_thumb1.c" -o "$RT/thumbv8m_base_c.o" ;;
        thumbv6m)
            "$CLANG" --target=thumbv6m-none-eabi -mcpu=cortex-m0 -mthumb -mfloat-abi=soft -c "$ROOT/runtime/pir_rt_thumb1.S" -o "$RT/thumbv6m_s.o" &&
            "$CLANG" --target=thumbv6m-none-eabi -mcpu=cortex-m0 -mthumb -mfloat-abi=soft -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_thumb1.c" -o "$RT/thumbv6m_c.o" ;;
        mips64)
            "$CLANG" --target=mips64-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -c "$ROOT/runtime/pir_rt_mips64.S" -o "$RT/mips64_s.o" &&
            "$CLANG" --target=mips64-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_mips64.c" -o "$RT/mips64_c.o" ;;
        mips64el)
            "$CLANG" --target=mips64el-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -c "$ROOT/runtime/pir_rt_mips64.S" -o "$RT/mips64el_s.o" &&
            "$CLANG" --target=mips64el-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_mips64.c" -o "$RT/mips64el_c.o" ;;
        mips32)
            "$CLANG" --target=mips-unknown-elf -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -c "$ROOT/runtime/pir_rt_mips32.S" -o "$RT/mips32_s.o" &&
            "$CLANG" --target=mips-unknown-elf -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_mips32.c" -o "$RT/mips32_c.o" ;;
        mips32el)
            "$CLANG" --target=mipsel-unknown-elf -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -c "$ROOT/runtime/pir_rt_mips32.S" -o "$RT/mips32el_s.o" &&
            "$CLANG" --target=mipsel-unknown-elf -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_mips32.c" -o "$RT/mips32el_c.o" ;;
        sparc64)
            cat > "$RT/sparc64_boot.S" << 'EOF'
    .section .text.boot, "ax", @progbits
    .globl _boot
_boot:
    .org 0x20
    sethi %hi(0x00100000), %g1
    jmpl  %g1, %g0
    nop
EOF
            cat > "$RT/sparc64_boot.ld" << 'EOF'
ENTRY(_boot)
SECTIONS { . = 0x1fff0000000; .text : { *(.text.boot) } }
EOF
            "$CLANG" --target=sparc64-unknown-elf -mcpu=v9 -c "$RT/sparc64_boot.S" -o "$RT/sparc64_boot.o" &&
            "$LD_BIN" -T "$RT/sparc64_boot.ld" --oformat=binary "$RT/sparc64_boot.o" -o "$RT/sparc64_boot.bin" &&
            "$CLANG" --target=sparc64-unknown-elf -mcpu=v9 -c "$ROOT/runtime/pir_rt_sparc64.S" -o "$RT/sparc64_s.o" &&
            "$CLANG" --target=sparc64-unknown-elf -mcpu=v9 -ffreestanding -fno-pic -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_sparc64.c" -o "$RT/sparc64_c.o" ;;
        sparc32)
            "$CLANG" --target=sparc-unknown-elf -mcpu=v8 -c "$ROOT/runtime/pir_rt_sparc32.S" -o "$RT/sparc32_s.o" &&
            "$CLANG" --target=sparc-unknown-elf -mcpu=v8 -ffreestanding -fno-pic -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_sparc32.c" -o "$RT/sparc32_c.o" ;;
        s390x)
            "$CLANG" --target=s390x-unknown-linux-gnu -march=z13 -fno-pic -c "$ROOT/runtime/pir_rt_s390x.S" -o "$RT/s390x_s.o" &&
            "$CLANG" --target=s390x-unknown-linux-gnu -march=z13 -fno-pic -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_s390x.c" -o "$RT/s390x_c.o" ;;
        loongarch64)
            "$CLANG" --target=loongarch64-unknown-elf -mabi=lp64d -fno-pic -c "$ROOT/runtime/pir_rt_loongarch64.S" -o "$RT/la64_s.o" &&
            "$CLANG" --target=loongarch64-unknown-elf -mabi=lp64d -fno-pic -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_loongarch64.c" -o "$RT/la64_c.o" ;;
        m68k)
            "$PIRC" --target=m68k-unknown-elf -O2 -S "$ROOT/runtime/pir_rt_m68k.pir" -o "$RT/m68k_pir.s" ;;
        xtensa)
            "$PIRC" --target=xtensa-unknown-elf -O2 -S "$ROOT/runtime/pir_rt_xtensa.pir" -o "$RT/xtensa_pir.s" &&
            "$PIRC" --target=xtensa-unknown-elf -O2 -S "$ROOT/runtime/pir_rt_xtensa_sf.pir" -o "$RT/xtensa_sf.s" ;;
        avr)
            "$CLANG" --target=avr -mmcu=atmega1280 -DPIR_AVR_MAIN_I32 -c "$ROOT/runtime/pir_rt_avr.S" -o "$RT/avr_s.o" &&
            "$CLANG" --target=avr -mmcu=atmega1280 -mdouble=64 -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_avr.c" -o "$RT/avr_c.o" ;;
        msp430)
            "$CLANG" --target=msp430-unknown-elf -c "$ROOT/runtime/pir_rt_msp430.S" -o "$RT/msp430_s.o" &&
            "$CLANG" --target=msp430-unknown-elf -ffreestanding -fno-builtin -Os -ffunction-sections -fdata-sections -c "$ROOT/runtime/pir_rt_msp430.c" -o "$RT/msp430_c.o" ;;
        pic18)
            "$PIRC" --target=pic18-unknown-elf -O2 -S "$ROOT/runtime/pir_rt_pic.pir" -o "$RT/pic18_pir.s" &&
            "$PIRC" --target=pic18-unknown-elf -O2 -S "$ROOT/runtime/pir_rt_xtensa_sf.pir" -o "$RT/pic18_sf.s" ;;
        pic16)
            "$PIRC" --target=pic16-unknown-elf -O2 -S "$ROOT/runtime/pir_rt_pic.pir" -o "$RT/pic16_pir.s" &&
            "$PIRC" --target=pic16-unknown-elf -O2 -S "$ROOT/runtime/pir_rt_xtensa_sf.pir" -o "$RT/pic16_sf.s" ;;
        i8051)
            "$PIRC" --target=i8051-unknown-elf -O2 -S "$ROOT/runtime/pir_rt_i8051.pir" -o "$RT/i8051_pir.s" &&
            "$PIRC" --target=i8051-unknown-elf -O2 -S "$ROOT/runtime/pir_rt_xtensa_sf.pir" -o "$RT/i8051_sf.s" ;;
        z80)
            "$Z80_TOOL" asm-gc "$ROOT/runtime/pir_rt_z80.S" "$RT/z80_s.o" &&
            "$PIRC" --target=z80-unknown-elf -O2 -S "$ROOT/runtime/pir_rt_z80.pir" -o "$RT/z80_pir.s" &&
            "$Z80_TOOL" asm-gc "$RT/z80_pir.s" "$RT/z80_pir.o" &&
            "$PIRC" --target=z80-unknown-elf -O2 -S "$ROOT/runtime/pir_rt_xtensa_sf.pir" -o "$RT/z80_sf.s" &&
            "$Z80_TOOL" asm-gc "$RT/z80_sf.s" "$RT/z80_sf.o" ;;
        stm8)
            "$STM8_TOOL" --emit-crt --i32 "$RT/stm8_crt_i32.o" &&
            "$PIRC" --target=stm8-unknown-elf -O2 -c "$ROOT/runtime/pir_rt_stm8.pir" -o "$RT/stm8_pir.o" &&
            "$PIRC" --target=stm8-unknown-elf -O2 -c "$ROOT/runtime/pir_rt_xtensa_sf.pir" -o "$RT/stm8_sf.o" ;;
        mos6502)
            "$PIRC" --target=mos6502-unknown-elf -O2 -S "$ROOT/runtime/pir_rt_mos65.pir" -o "$RT/mos6502_pir.s" &&
            "$PIRC" --target=mos6502-unknown-elf -O2 -S "$ROOT/runtime/pir_rt_xtensa_sf.pir" -o "$RT/mos6502_sf.s" ;;
        mos65c02)
            "$PIRC" --target=mos65c02-unknown-elf -O2 -S "$ROOT/runtime/pir_rt_mos65.pir" -o "$RT/mos65c02_pir.s" &&
            "$PIRC" --target=mos65c02-unknown-elf -O2 -S "$ROOT/runtime/pir_rt_xtensa_sf.pir" -o "$RT/mos65c02_sf.s" ;;
        mos65816)
            "$PIRC" --target=mos65816-unknown-elf -O2 -S "$ROOT/runtime/pir_rt_mos65.pir" -o "$RT/mos65816_pir.s" &&
            "$PIRC" --target=mos65816-unknown-elf -O2 -S "$ROOT/runtime/pir_rt_xtensa_sf.pir" -o "$RT/mos65816_sf.s" ;;
        i8086)
            "$I8086_TOOL" --emit-crt --i32  "$RT/i8086_crt_i32.o" &&
            "$I8086_TOOL" --emit-crt --sret "$RT/i8086_crt_sret.o" &&
            "$PIRC" --target=i8086-unknown-elf -O2 -c "$ROOT/runtime/pir_rt_mcu16.pir" -o "$RT/i8086_pir.o" &&
            "$PIRC" --target=i8086-unknown-elf -O2 -c "$ROOT/runtime/pir_rt_xtensa_sf.pir" -o "$RT/i8086_sf.o" ;;
        pic24)
            "$PIC24_SIM" --emit-crt --i32  "$RT/pic24_crt_i32.o" &&
            "$PIC24_SIM" --emit-crt --sret "$RT/pic24_crt_sret.o" &&
            "$PIRC" --target=pic24-unknown-elf -O2 -c "$ROOT/runtime/pir_rt_mcu16.pir" -o "$RT/pic24_pir.o" &&
            "$PIRC" --target=pic24-unknown-elf -O2 -c "$ROOT/runtime/pir_rt_xtensa_sf.pir" -o "$RT/pic24_sf.o" ;;
        *) return 1 ;;
    esac || return 1
    touch "$TMP/rt/${key}.ready"
}

echo "  Building bare-metal runtimes for selected targets..."
SEEN_KEYS=" "
for t in "${TARGETS[@]}"; do
    k="$(target_to_key "$t")"
    case "$SEEN_KEYS" in *" $k "*) continue ;; esac
    SEEN_KEYS="${SEEN_KEYS}${k} "
    if ! build_rt "$k" >"$TMP/rt/${k}.log" 2>&1; then
        echo "ERROR: failed to build runtime for $k:" >&2
        cat "$TMP/rt/${k}.log" >&2
        exit 1
    fi
done

# ---------------------------------------------------------------------------
# 5. Compile frontend -> verified standalone PIR containing @main() : i32
# ---------------------------------------------------------------------------
compile_fe_to_pir() {
    local fe="$1" tgt="$2" wdir="$3" out_pir="$4" err_f="$5"
    local PROGS="$ROOT/tests/portability/progs"
    local raw_pir="$wdir/raw.pir"
    rm -f "$raw_pir" "$out_pir"

    local ok=0
    case "$fe" in
        cc)
            PIRC="$PIRC" "$ROOT/frontends/cc-pir/cc-pir" --target="$tgt" --emit-pir "$PROGS/port_c.c" -o "$raw_pir" >"$err_f" 2>&1 && ok=1 ;;
        f77)
            "$ROOT/frontends/f77-pir/f77-pir" --target="$tgt" -o "$raw_pir" "$PROGS/port_f77.f" >"$err_f" 2>&1 && ok=1 ;;
        ada)
            "$ROOT/frontends/ada-pir/ada-pir" --pirc="$PIRC" --target="$tgt" --no-checks --emit-pir -o "$raw_pir" "$PROGS/port_ada.adb" >"$err_f" 2>&1 && ok=1 ;;
        m2)
            "$ROOT/frontends/m2-pir/bin/m2-pir" --target="$tgt" --out-dir "$wdir" "$PROGS/PortM2.def" >"$err_f" 2>&1 &&
            "$ROOT/frontends/m2-pir/bin/m2-pir" --target="$tgt" -I "$wdir" --no-range-check -o "$raw_pir" "$PROGS/PortM2.mod" >>"$err_f" 2>&1 && ok=1 ;;
        o7)
            "$ROOT/frontends/o7-pir/bin/o7-pir" --target="$tgt" --no-sym -o "$raw_pir" "$PROGS/PortO7.Mod" >"$err_f" 2>&1 && ok=1 ;;
        p5)
            "$ROOT/frontends/p5-pir/bin/p5-pir" --pirc="$PIRC" --target="$tgt" --no-checks -o "$raw_pir" "$PROGS/port_p5.pas" >"$err_f" 2>&1 && ok=1 ;;
        a68)
            "$ROOT/frontends/a68-pir/bin/a68-pir" --target="$tgt" --out-dir "$wdir" --no-checks -o "$raw_pir" "$PROGS/porta68.a68" >"$err_f" 2>&1 && ok=1 ;;
        pl1)
            "$ROOT/frontends/pl1-pir/bin/pl1-pir" --target="$tgt" -o "$raw_pir" "$PROGS/port_pl1.pl1" >"$err_f" 2>&1 && ok=1 ;;
        basic)
            "$ROOT/frontends/basic-pir/bin/basic-pir" --target="$tgt" -o "$raw_pir" "$PROGS/port_basic.bas" >"$err_f" 2>&1 && ok=1 ;;
        cobol)
            "$ROOT/frontends/cobol-pir/bin/cobol-pir" --target="$tgt" -o "$raw_pir" "$PROGS/port_cobol.cob" >"$err_f" 2>&1 && ok=1 ;;
        zig)
            "$ROOT/frontends/zig-pir/bin/zig-pir" --pirc="$PIRC" --target="$tgt" --emit-pir "$PROGS/port_zig.zig" -o "$raw_pir" >"$err_f" 2>&1 && ok=1 ;;
        dmd)
            "$ROOT/frontends/dmd-pir/bin/dmd-pir" --pirc="$PIRC" --target="$tgt" --emit-pir "$PROGS/port_d.d" -o "$raw_pir" >"$err_f" 2>&1 && ok=1 ;;
        nim)
            "$ROOT/frontends/nim-pir/bin/nim-pir" --pirc="$PIRC" --target="$tgt" --emit-pir "$PROGS/port_nim.nim" -o "$raw_pir" >"$err_f" 2>&1 && ok=1 ;;
        c2)
            "$ROOT/frontends/c2-pir/bin/c2-pir" --pirc="$PIRC" --target="$tgt" --no-libc --emit-pir "$PROGS/port_c2.c2" -o "$raw_pir" >"$err_f" 2>&1 && ok=1 ;;
        c3)
            "$ROOT/frontends/c3-pir/bin/c3-pir" --pirc="$PIRC" --target="$tgt" --no-stdlib --no-entry --emit-pir "$PROGS/port_c3.c3" -o "$raw_pir" >"$err_f" 2>&1 && ok=1 ;;
        hare)
            "$ROOT/frontends/hare-pir/bin/hare-pir" --pirc="$PIRC" --target="$tgt" --no-main-wrapper --emit-pir "$PROGS/port_hare.ha" -o "$raw_pir" >"$err_f" 2>&1 && ok=1 ;;
        v)
            "$ROOT/frontends/v-pir/bin/v-pir" --pirc="$PIRC" --target="$tgt" --no-builtin --emit-pir "$PROGS/port_v.v" -o "$raw_pir" >"$err_f" 2>&1 && ok=1 ;;
        blaise)
            "$ROOT/frontends/blaise-pir/bin/blaise-pir" --pirc="$PIRC" --target="$tgt" --emit-pir "$PROGS/port_blaise.pas" -o "$raw_pir" >"$err_f" 2>&1 && ok=1 ;;
        fpc)
            "$ROOT/frontends/fpc-pir/bin/fpc-pir" --pirc="$PIRC" --target="$tgt" --emit-pir "$PROGS/port_fpc.pas" -o "$raw_pir" >"$err_f" 2>&1 && ok=1 ;;
        fbc)
            "$ROOT/frontends/fbc-pir/bin/fbc-pir" --pirc="$PIRC" --target="$tgt" --emit-pir "$PROGS/port_fbc.bas" -o "$raw_pir" >"$err_f" 2>&1 && ok=1 ;;
    esac

    if [ "$ok" -ne 1 ] || [ ! -s "$raw_pir" ]; then
        # Classify intentional language/upstream arch rejection as N/A
        if grep -qE "requires a 64-bit little-endian target|Zig frontend does not support architecture|V frontend requires a 32-bit or 64-bit target" "$err_f" 2>/dev/null; then
            return 2
        fi
        return 1
    fi

    # Attach minimal freestanding PIR harness so every frontend yields a verified
    # standalone module exporting `@main () : i32, cc "c"`.
    case "$fe" in
        cc|zig|c3)
            cat "$raw_pir" > "$out_pir"
            cat >> "$out_pir" <<'EOF'

.proc export @main () : i32, cc "c"
entry:
    %r = call @port_test()
    ret %r
.endproc
EOF
            ;;
        hare)
            grep -Ev '^\.proc extern @"rt\.abort_fixed" ' "$raw_pir" > "$out_pir"
            cat >> "$out_pir" <<'EOF'

.proc export @"rt.abort_fixed" (%a: ptr, %b: i64, %c: i64, %d: i64) : void, cc "c"
entry:
    trap
.endproc
.proc export @main () : i32, cc "c"
entry:
    %r = call @port_test()
    ret %r
.endproc
EOF
            ;;
        v)
            local w_decl v_key
            v_key="$(target_to_key "$tgt")"
            w_decl="$(grep -E '^\.proc extern @write ' "$raw_pir" | head -n 1 || true)"
            case "$v_key" in
                uefi_*|win_*|x64_elf|a64_elf)
                    grep -Ev '^\.proc extern @(write|exit) ' "$raw_pir" > "$out_pir"
                    if [ -n "$w_decl" ]; then
                        printf '\n%s\nentry:\n    ret 0\n.endproc\n' "${w_decl/.proc extern /.proc export }" >> "$out_pir"
                    fi
                    cat >> "$out_pir" <<'EOF'

.proc export @exit (%a0: i32 signext) : void, cc "c"
entry:
    trap
.endproc
EOF
                    ;;
                *)
                    grep -Ev '^\.proc extern @write ' "$raw_pir" > "$out_pir"
                    if [ -n "$w_decl" ]; then
                        printf '\n%s\nentry:\n    ret 0\n.endproc\n' "${w_decl/.proc extern /.proc export }" >> "$out_pir"
                    fi
                    ;;
            esac
            cat >> "$out_pir" <<'EOF'

.proc export @main () : i32, cc "c"
entry:
    %r = call @port_test()
    ret %r
.endproc
EOF
            ;;
        c2)
            cat "$raw_pir" > "$out_pir"
            ;;
        f77)
            cat "$raw_pir" > "$out_pir"
            cat >> "$out_pir" <<'EOF'

.proc export @main () : i32, cc "c"
entry:
    %r = call @porttest_()
    ret %r
.endproc
EOF
            ;;
        ada)
            grep -Ev '^\.proc extern @__ada_ss_(mark|alloc|release) ' "$raw_pir" > "$out_pir"
            cat >> "$out_pir" <<'EOF'

.data @ada_ss_buf, array(256, i8), align 8
    .zero
.enddata
.data @ada_ss_top, i64, align 8
    .i64 0
.enddata
.proc export @__ada_ss_mark () : i64, cc "c", nounwind
entry:
    %p = addr @ada_ss_top
    %v = load.i64 %p, align 8
    ret %v
.endproc
.proc export @__ada_ss_alloc (%sz: i64, %al: i64) : ptr, cc "c"
entry:
    %p = addr @ada_ss_top
    %off = load.i64 %p, align 8
    %a7 = add.i64 %sz, 7
    %as = and.i64 %a7, -8
    %noff = add.i64 %off, %as
    store.i64 %noff, %p, align 8
    %base = addr @ada_ss_buf
    %res = ptr_add.i64 %base, %off
    ret %res
.endproc
.proc export @__ada_ss_release (%mark: i64) : void, cc "c", nounwind
entry:
    %p = addr @ada_ss_top
    store.i64 %mark, %p, align 8
    ret
.endproc
.proc export @main () : i32, cc "c"
entry:
    %r = call @ada__port_test__ret_integer()
    ret %r
.endproc
EOF
            case "$(target_to_key "$tgt")" in
                macos_arm64|macos_x64|win_arm64|win_x64)
                    cat >> "$out_pir" <<'EOF'
.proc export @__pir_setjmp (%buf: ptr) : i32, cc "c"
entry:
    ret 0
.endproc
.proc export @__pir_unwind_resume (%exc: ptr) : void, cc "c", noreturn
entry:
    trap
.endproc
EOF
                    ;;
            esac
            ;;
        m2)
            cat "$raw_pir" > "$out_pir"
            cat >> "$out_pir" <<'EOF'

.proc export @main () : i32, cc "c"
entry:
    call @M2__PortM2__init()
    %r = call @M2__PortM2__PortTest()
    ret %r
.endproc
EOF
            ;;
        o7)
            grep -Ev '^\.proc extern @OR__ORRT__Trap ' "$raw_pir" > "$out_pir"
            cat >> "$out_pir" <<'EOF'

.proc export @OR__ORRT__Trap (%no: i32 signext, %pos: i32 signext) : void, cc "c"
entry:
    trap
.endproc
.proc export @main () : i32, cc "c"
entry:
    call @OR__PortO7___init()
    %r = call @OR__PortO7__PortTest()
    ret %r
.endproc
EOF
            ;;
        p5)
            sed 's/^\.proc export @main /.proc @p5_prog_main /' "$raw_pir" | \
                grep -Ev '^\.proc extern @__p5_(init|fini|wri|trap_code) ' > "$out_pir"
            cat >> "$out_pir" <<'EOF'

.data @g_p5_rc, i32, align 4
    .i32 0
.enddata
.proc export @__p5_init (%g: ptr, %sz: i64) : void, cc "c"
entry:
    ret
.endproc
.proc export @__p5_fini () : void, cc "c"
entry:
    ret
.endproc
.proc export @__p5_trap_code (%c: i64) : void, cc "c", noreturn, nounwind
entry:
    trap
.endproc
.proc export @__p5_wri (%f: ptr, %val: i64, %w: i64) : void, cc "c"
entry:
    %v32 = trunc.i32 %val
    %p = addr @g_p5_rc
    store.i32 %v32, %p, align 4
    ret
.endproc
.proc export @main () : i32, cc "c"
entry:
    %_ = call @p5_prog_main()
    %p = addr @g_p5_rc
    %r = load.i32 %p, align 4
    ret %r
.endproc
EOF
            ;;
        a68)
            local a68_fn
            a68_fn="$(grep -oE '@__a68_porta68_[A-Za-z0-9_]*porttest' "$raw_pir" | head -n 1)"
            grep -Ev '^\.proc extern @__a68_(alloc_zero|memmove) ' "$raw_pir" > "$out_pir"
            if grep -qE '^\.proc extern @__a68_alloc_zero \([^)]*: i32\)' "$raw_pir"; then
                cat >> "$out_pir" <<EOF

.data @a68_heap, array(512, i8), align 8
    .zero
.enddata
.data @a68_hp, i64, align 8
    .i64 0
.enddata
.proc export @__a68_alloc_zero (%sz: i32) : ptr, cc "c"
entry:
    %sz64 = zext.i64 %sz
    %hp = addr @a68_hp
    %off = load.i64 %hp, align 8
    %a7 = add.i64 %sz64, 7
    %as = and.i64 %a7, -8
    %noff = add.i64 %off, %as
    store.i64 %noff, %hp, align 8
    %base = addr @a68_heap
    %p = ptr_add.i64 %base, %off
    ret %p
.endproc
.proc export @__a68_memmove (%d: ptr, %s: ptr, %n: i32) : ptr, cc "c"
entry:
    %n64 = zext.i64 %n
    memmove %d, %s, %n64, align 1
    ret %d
.endproc
.proc export @main () : i32, cc "c"
entry:
    call @__a68_init_porta68()
    %np = const.ptr null
    %r = call ${a68_fn}(%np)
    ret %r
.endproc
EOF
            else
                cat >> "$out_pir" <<EOF

.data @a68_heap, array(512, i8), align 8
    .zero
.enddata
.data @a68_hp, i64, align 8
    .i64 0
.enddata
.proc export @__a68_alloc_zero (%sz: i64) : ptr, cc "c"
entry:
    %hp = addr @a68_hp
    %off = load.i64 %hp, align 8
    %a7 = add.i64 %sz, 7
    %as = and.i64 %a7, -8
    %noff = add.i64 %off, %as
    store.i64 %noff, %hp, align 8
    %base = addr @a68_heap
    %p = ptr_add.i64 %base, %off
    ret %p
.endproc
.proc export @__a68_memmove (%d: ptr, %s: ptr, %n: i64) : ptr, cc "c"
entry:
    memmove %d, %s, %n, align 1
    ret %d
.endproc
.proc export @main () : i32, cc "c"
entry:
    call @__a68_init_porta68()
    %np = const.ptr null
    %r64 = call ${a68_fn}(%np)
    %r = trunc.i32 %r64
    ret %r
.endproc
EOF
            fi
            ;;
        dmd)
            grep -Ev '^\.proc extern @_d_(dynamic_cast|arraybounds) ' "$raw_pir" > "$out_pir"
            cat >> "$out_pir" <<'EOF'

.proc export @_d_dynamic_cast (%a: ptr, %b: ptr) : ptr, cc "c"
entry:
    %z = const.ptr null
    ret %z
.endproc
.proc export @_d_arraybounds (%file: byval(@__d_slice), %line: i32 zeroext) : void, cc "c", noreturn
entry:
    trap
.endproc
EOF
            ;;
        nim)
            local nim_init ics_decl
            nim_init="$(grep -oE '@nim_init_port_nim_[0-9]+' "$raw_pir" | head -n 1)"
            ics_decl="$(grep -E '^\.proc extern @InitializeCriticalSection ' "$raw_pir" | head -n 1 || true)"
            sed 's/^\.proc export @main /.proc @nim_unused_main /' "$raw_pir" | \
                grep -Ev '^\.proc extern @(__nim_init|InitializeCriticalSection) ' > "$out_pir"
            if [ -n "$ics_decl" ]; then
                printf '\n%s\nentry:\n    ret\n.endproc\n' "${ics_decl/.proc extern /.proc export }" >> "$out_pir"
            fi
            cat >> "$out_pir" <<EOF

.proc export @__nim_init (%a: i32 signext, %b: ptr) : void, cc "c"
entry:
    ret
.endproc
.proc export @main () : i32, cc "c"
entry:
    call ${nim_init}()
    %r = call @port_test()
    ret %r
.endproc
EOF
            ;;
        blaise)
            grep -Ev '^\.proc extern @(TObject_(Destroy|ToString|AfterConstruction)|_Raise_RangeError|_DivByZero) ' "$raw_pir" > "$out_pir"
            cat >> "$out_pir" <<'EOF'

.proc export @TObject_Destroy (%self: ptr) : void, cc "c"
entry:
    ret
.endproc
.proc export @TObject_ToString (%self: ptr) : ptr, cc "c"
entry:
    %z = const.ptr null
    ret %z
.endproc
.proc export @TObject_AfterConstruction (%self: ptr) : void, cc "c"
entry:
    ret
.endproc
.proc export @_Raise_RangeError () : void, cc "c", noreturn
entry:
    trap
.endproc
.proc export @_DivByZero () : void, cc "c"
entry:
    trap
.endproc
.proc export @main () : i32, cc "c"
entry:
    %r = call @port_bl_port_test()
    ret %r
.endproc
EOF
            ;;
        fpc)
            grep -Ev '^\.(proc|data) extern @fpc_pir_(set_args|get_exitcode|exitcode)' "$raw_pir" > "$out_pir"
            cat >> "$out_pir" <<'EOF'

.data export @fpc_pir_exitcode, i32, align 4
    .i32 0
.enddata
.proc export @fpc_pir_set_args (%a: i32 signext, %b: ptr) : void, cc "c"
entry:
    ret
.endproc
.proc export @fpc_pir_get_exitcode () : i32, cc "c", signext
entry:
    %p = addr @fpc_pir_exitcode
    %r = load.i32 %p, align 4
    ret %r
.endproc
EOF
            ;;
        fbc)
            sed 's/^\.proc export @main /.proc @fbc_unused_main /' "$raw_pir" | \
                grep -Ev '^\.proc extern @fb_(Init|End) ' > "$out_pir"
            cat >> "$out_pir" <<'EOF'

.proc export @fb_Init (%a: i32 signext, %b: ptr, %c: i32 signext) : void, cc "c"
entry:
    ret
.endproc
.proc export @fb_End (%a: i32 signext) : void, cc "c"
entry:
    ret
.endproc
.proc export @main () : i32, cc "c"
entry:
    %r = call @port_test()
    ret %r
.endproc
EOF
            ;;
        pl1)
            cat "$raw_pir" > "$out_pir"
            cat >> "$out_pir" <<'EOF'

.proc export @main () : i32, cc "c"
entry:
    %ret_slot = alloca i32, align 4
    %args = alloca ptr
    store.ptr %ret_slot, %args, align 2
    %n0 = const.ptr null
    %one = const.i32 1
    call @pl1_port_pl1(%n0, %args, %n0, %one)
    %r = load.i32 %ret_slot, align 4
    ret %r
.endproc
EOF
            ;;
        basic)
            cat "$raw_pir" > "$out_pir"
            cat >> "$out_pir" <<'EOF'

.proc export @main () : i32, cc "c"
entry:
    %r_slot = alloca f64
    call @basic_sub_port_basic(%r_slot)
    %fv = load.f64 %r_slot, align 1
    %iv = fptosi.i32 %fv [unsafe]
    ret %iv
.endproc
EOF
            ;;
        cobol)
            cat "$raw_pir" > "$out_pir"
            cat >> "$out_pir" <<'EOF'

.proc export @main () : i32, cc "c"
entry:
    %r_slot = alloca.ptr 4, align 1
    %rc = call @cobol_port_cobol(%r_slot)
    %iv = load.i32 %r_slot, align 1
    ret %iv
.endproc
EOF
            ;;
    esac
    return 0
}

# ---------------------------------------------------------------------------
# 6. QEMU / simulator execution helpers
# ---------------------------------------------------------------------------
run_pir_exit_cmd() {
    local wdir="$1"; shift
    local raw="$wdir/q_raw.out"
    local stripped="$wdir/q_str.out"
    rm -f "$raw" "$stripped"
    "$PIR_TIMEOUT" --stdout "$raw" --stderr "$wdir/q.err" 20 "$@" </dev/null || true
    local rc=0
    "$PIR_TIMEOUT" --strip-pir-exit "$raw" "$stripped" || rc=$?
    echo "$rc"
}

run_semihost_cmd() {
    local wdir="$1"; shift
    local rc=0
    "$PIR_TIMEOUT" --devnull --timeout-rc 255 20 "$@" </dev/null || rc=$?
    echo "$rc"
}

# ---------------------------------------------------------------------------
# 7. Run one (frontend, target) cell
# ---------------------------------------------------------------------------
run_one_cell() {
    local fe="$1" tgt="$2" idx="$3"
    local key
    key="$(target_to_key "$tgt")"
    local wdir="$TMP/work/${idx}_${fe}_${tgt}"
    local res_f="$TMP/res/${idx}.txt"
    local err_f="$wdir/err.txt"
    mkdir -p "$wdir"

    local comb_pir="$wdir/prog.pir"
    local fe_rc=0
    compile_fe_to_pir "$fe" "$tgt" "$wdir" "$comb_pir" "$err_f" || fe_rc=$?
    if [ "$fe_rc" -eq 2 ]; then
        printf '%s|%s|NA|0|\n' "$fe" "$tgt" > "$res_f"
        rm -rf "$wdir"
        return 0
    elif [ "$fe_rc" -ne 0 ]; then
        local msg
        msg="$(head -n 2 "$err_f" 2>/dev/null | tr '\n\r|' '   ')"
        printf '%s|%s|FE_FAIL|1|%s\n' "$fe" "$tgt" "$msg" > "$res_f"
        rm -rf "$wdir"
        return 0
    fi

    if ! "$PIRC" --target="$tgt" --verify-hir "$comb_pir" >"$err_f" 2>&1; then
        local msg
        msg="$(head -n 2 "$err_f" 2>/dev/null | tr '\n\r|' '   ')"
        printf '%s|%s|VER_FAIL|1|%s\n' "$fe" "$tgt" "$msg" > "$res_f"
        rm -rf "$wdir"
        return 0
    fi

    local RT="$TMP/rt"
    local asm="$wdir/prog.s"
    local obj="$wdir/prog.o"
    local elf="$wdir/prog.elf"
    local status="FAIL"
    local rc="255"

    case "$key" in
        macos_arm64)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! cc -arch arm64 "$asm" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else rc=0; "$PIR_TIMEOUT" --devnull --timeout-rc 255 15 "$elf" </dev/null || rc=$?; status="EXEC"; fi ;;
        macos_x64)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! cc -arch x86_64 "$asm" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else rc=0; "$PIR_TIMEOUT" --devnull --timeout-rc 255 15 "$elf" </dev/null || rc=$?; status="EXEC"; fi ;;
        win_arm64)
            if [ -z "$WIN_A64_RUN" ]; then status="NO_EMU"
            elif ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=aarch64-pc-windows-msvc -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif grep -qE '\[x18, #88\]' "$asm"; then
                if ! "$PIRC" --target="$tgt" "$OPT" -c "$comb_pir" -o "$wdir/direct.obj" >"$err_f" 2>&1; then status="CG_FAIL"
                else status="NO_EMU"; fi
            else rc=0; "$PIR_TIMEOUT" --devnull --timeout-rc 255 15 "$WIN_A64_RUN" "$obj" </dev/null || rc=$?; status="EXEC"; fi ;;
        win_x64)
            if [ -z "$WIN_X64_RUN" ]; then status="NO_EMU"
            elif ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=x86_64-pc-windows-msvc -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif grep -qE 'gs:\[88\]' "$asm"; then
                if ! "$PIRC" --target="$tgt" "$OPT" -c "$comb_pir" -o "$wdir/direct.obj" >"$err_f" 2>&1; then status="CG_FAIL"
                else status="NO_EMU"; fi
            else rc=0; "$PIR_TIMEOUT" --devnull --timeout-rc 255 15 "$WIN_X64_RUN" "$obj" </dev/null || rc=$?; status="EXEC"; fi ;;
        uefi_x64)
            if [ -z "$OVMF_X64" ]; then status="NO_EMU"
            elif ! "$PIRC" --target="$tgt" "$OPT" -c "$comb_pir" -o "$obj" >"$err_f" 2>&1; then status="CG_FAIL"
            else
                mkdir -p "$wdir/esp/EFI/BOOT"
                if ! "$PIRLD" -subsystem efi_application "$RT/uefi_x64.obj" "$obj" -o "$wdir/esp/EFI/BOOT/BOOTX64.EFI" >"$err_f" 2>&1; then
                    status="LINK_FAIL"
                else
                    rc="$(run_pir_exit_cmd "$wdir" "$(find_tool qemu-system-x86_64)" \
                        -machine q35 -cpu qemu64 -m 256M -nographic -no-reboot -net none \
                        -drive "if=pflash,format=raw,readonly=on,file=$OVMF_X64" \
                        -drive "format=raw,file=fat:rw:$wdir/esp")"
                    status="EXEC"
                fi
            fi ;;
        uefi_arm64)
            if [ -z "$OVMF_A64" ]; then status="NO_EMU"
            elif ! "$PIRC" --target="$tgt" "$OPT" -c "$comb_pir" -o "$obj" >"$err_f" 2>&1; then status="CG_FAIL"
            else
                mkdir -p "$wdir/esp/EFI/BOOT"
                if ! "$PIRLD" -subsystem efi_application "$RT/uefi_arm64.obj" "$obj" -o "$wdir/esp/EFI/BOOT/BOOTAA64.EFI" >"$err_f" 2>&1; then
                    status="LINK_FAIL"
                else
                    rc="$(run_pir_exit_cmd "$wdir" "$(find_tool qemu-system-aarch64)" \
                        -machine virt -cpu cortex-a57 -m 256M -nographic -no-reboot -net none \
                        -drive "if=pflash,format=raw,readonly=on,file=$OVMF_A64" \
                        -drive "format=raw,file=fat:rw:$wdir/esp")"
                    status="EXEC"
                fi
            fi ;;
        x64_elf)
            if ! "$PIRC" --target="$tgt" "$OPT" -c "$comb_pir" -o "$obj" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$PIRLD" -T "$ROOT/tests/portability/rt/x86_64_mb.ld" "$RT/x64_elf_s.o" "$obj" -o "$wdir/prog.elf64" >"$err_f" 2>&1; then status="LINK_FAIL"
            elif ! "$OBJCOPY" -O elf32-i386 "$wdir/prog.elf64" "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rm -f "$wdir/rc.bin"
                "$PIR_TIMEOUT" 15 "$(find_tool qemu-system-x86_64)" -cpu max -m 32M -display none -monitor none -serial none -nic none \
                    -chardev "file,id=prc,path=$wdir/rc.bin" -device isa-debugcon,iobase=0xea,chardev=prc \
                    -device isa-debug-exit,iobase=0xf4,iosize=0x04 -no-reboot -kernel "$elf" </dev/null >/dev/null 2>"$err_f" || true
                [ -s "$wdir/rc.bin" ] && rc="$(od -An -tu1 -N1 "$wdir/rc.bin" | tr -d ' \t\n')"
                status="EXEC"
            fi ;;
        a64_elf)
            if ! "$PIRC" --target="$tgt" "$OPT" -c "$comb_pir" -o "$obj" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$PIRLD" -T "$ROOT/tests/portability/rt/aarch64_virt.ld" "$RT/a64_elf_s.o" "$obj" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_semihost_cmd "$wdir" "$(find_tool qemu-system-aarch64)" -M virt -cpu cortex-a57 -nographic -monitor none -semihosting-config enable=on,target=native -kernel "$elf")"
                status="EXEC"
            fi ;;
        rv64)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=riscv64-unknown-elf -march=rv64imafd -mabi=lp64d -fno-pic -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" -m elf64lriscv -T "$ROOT/runtime/rv64_virt.ld" "$RT/rv64_s.o" "$RT/rv64_c.o" "$obj" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_semihost_cmd "$wdir" "$(find_tool qemu-system-riscv64)" -machine virt -nographic -monitor none -bios none -semihosting-config enable=on,target=native -kernel "$elf")"
                status="EXEC"
            fi ;;
        rv32)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=riscv32-unknown-elf -march=rv32imafd -mabi=ilp32d -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" -m elf32lriscv -T "$ROOT/runtime/rv32_virt.ld" "$RT/rv32_s.o" "$RT/rv32_c.o" "$obj" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_semihost_cmd "$wdir" "$(find_tool qemu-system-riscv32)" -machine virt -nographic -monitor none -bios none -semihosting-config enable=on,target=native -kernel "$elf")"
                status="EXEC"
            fi ;;
        rv32imac)
            if ! "$PIRC" --target="$tgt" "$OPT" -c "$comb_pir" -o "$obj" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$LD_BIN" -m elf32lriscv -T "$ROOT/runtime/rv32_virt.ld" "$RT/rv32imac_s.o" "$RT/rv32imac_c.o" "$obj" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_semihost_cmd "$wdir" "$(find_tool qemu-system-riscv32)" -machine virt -cpu rv32i,m=true,a=true,c=true,zicsr=true -nographic -monitor none -bios none -semihosting-config enable=on,target=native -kernel "$elf")"
                status="EXEC"
            fi ;;
        rv32imafc)
            if ! "$PIRC" --target="$tgt" "$OPT" -c "$comb_pir" -o "$obj" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$LD_BIN" -m elf32lriscv -T "$ROOT/runtime/rv32_virt.ld" "$RT/rv32imafc_s.o" "$RT/rv32imafc_c.o" "$obj" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_semihost_cmd "$wdir" "$(find_tool qemu-system-riscv32)" -machine virt -cpu rv32i,m=true,a=true,f=true,c=true,zicsr=true -nographic -monitor none -bios none -semihosting-config enable=on,target=native -kernel "$elf")"
                status="EXEC"
            fi ;;
        rv32ec)
            if ! "$PIRC" --target="$tgt" "$OPT" -c "$comb_pir" -o "$obj" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$LD_BIN" -T "$ROOT/runtime/rv32_virt.ld" "$RT/rv32ec_s.o" "$RT/rv32ec_c.o" "$obj" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_semihost_cmd "$wdir" "$(find_tool qemu-system-riscv32)" -machine virt -cpu rv32e,c=true,zicsr=true -nographic -monitor none -bios none -semihosting-config enable=on,target=native -kernel "$elf")"
                status="EXEC"
            fi ;;
        i386)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=i386-unknown-elf -march=pentium4 -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" -m elf_i386 -T "$ROOT/runtime/i386_mb.ld" "$RT/i386_s.o" "$RT/i386_c.o" "$obj" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rm -f "$wdir/out.bin" "$wdir/rc.bin"
                "$PIR_TIMEOUT" 15 "$(find_tool qemu-system-i386)" -cpu max -m 32M -display none -monitor none -serial none -nic none \
                    -chardev "file,id=pout,path=$wdir/out.bin" -device isa-debugcon,iobase=0xe9,chardev=pout \
                    -chardev "file,id=prc,path=$wdir/rc.bin"   -device isa-debugcon,iobase=0xea,chardev=prc \
                    -device isa-debug-exit,iobase=0xf4,iosize=0x04 -no-reboot -kernel "$elf" </dev/null >/dev/null 2>"$err_f" || true
                [ -s "$wdir/rc.bin" ] && rc="$(od -An -tu1 -N1 "$wdir/rc.bin" | tr -d ' \t\n')"
                status="EXEC"
            fi ;;
        ppc64le)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=powerpc64le-unknown-linux-gnu -mcpu=pwr8 -fno-pic -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" -T "$ROOT/runtime/ppc64_pseries.ld" "$RT/ppc64le_s.o" "$RT/ppc64le_c.o" "$obj" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_pir_exit_cmd "$wdir" "$(find_tool qemu-system-ppc64)" -M pseries,x-vof=on -nographic -monitor none -no-reboot -kernel "$elf")"
                status="EXEC"
            fi ;;
        ppc64be)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=powerpc64-unknown-freebsd -mcpu=pwr8 -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" -T "$ROOT/runtime/ppc64_pseries.ld" "$RT/ppc64be_s.o" "$RT/ppc64be_c.o" "$obj" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_pir_exit_cmd "$wdir" "$(find_tool qemu-system-ppc64)" -M pseries,x-vof=on -nographic -monitor none -no-reboot -kernel "$elf")"
                status="EXEC"
            fi ;;
        ppc32)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=powerpc-unknown-elf -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" -m elf32ppc -T "$ROOT/runtime/ppc32_bamboo.ld" "$RT/ppc32_s.o" "$RT/ppc32_c.o" "$obj" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rm -f "$wdir/ec.bin"
                "$PIR_TIMEOUT" 15 "$(find_tool qemu-system-ppc)" -M bamboo -display none -no-reboot -bios none \
                    -serial null -serial "file:$wdir/ec.bin" -kernel "$elf" </dev/null >/dev/null 2>"$err_f" || true
                [ -s "$wdir/ec.bin" ] && rc="$(od -An -tu1 -N1 "$wdir/ec.bin" | tr -d ' \t\n')"
                status="EXEC"
            fi ;;
        armv7_hf)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=armv7-unknown-eabihf -march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=hard -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" -T "$ROOT/runtime/arm32_virt.ld" "$RT/armv7_hf_s.o" "$obj" "$RT/armv7_hf_c.o" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_semihost_cmd "$wdir" "$(find_tool qemu-system-arm)" -M virt -cpu cortex-a15 -nographic -monitor none -serial none -semihosting-config enable=on,target=native -kernel "$elf")"
                status="EXEC"
            fi ;;
        armv7_sf)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=armv7-unknown-eabi -march=armv7-a -mfloat-abi=soft -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" -T "$ROOT/runtime/arm32_virt.ld" "$RT/armv7_sf_s.o" "$obj" "$RT/armv7_sf_c.o" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_semihost_cmd "$wdir" "$(find_tool qemu-system-arm)" -M virt -cpu cortex-a15 -nographic -monitor none -serial none -semihosting-config enable=on,target=native -kernel "$elf")"
                status="EXEC"
            fi ;;
        armv6_hf)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=armv6-none-eabihf -march=armv6 -marm -mfpu=vfp -mfloat-abi=hard -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" -T "$ROOT/runtime/arm_versatilepb.ld" "$RT/armv6_hf_s.o" "$obj" "$RT/armv6_hf_c.o" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_semihost_cmd "$wdir" "$(find_tool qemu-system-arm)" -M versatilepb -cpu arm1176 -nographic -monitor none -serial none -semihosting-config enable=on,target=native -kernel "$elf")"
                status="EXEC"
            fi ;;
        armv6_sf)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=armv6-none-eabi -march=armv6 -marm -mfloat-abi=soft -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" -T "$ROOT/runtime/arm_versatilepb.ld" "$RT/armv6_sf_s.o" "$obj" "$RT/armv6_sf_c.o" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_semihost_cmd "$wdir" "$(find_tool qemu-system-arm)" -M versatilepb -cpu arm1176 -nographic -monitor none -serial none -semihosting-config enable=on,target=native -kernel "$elf")"
                status="EXEC"
            fi ;;
        armv5te)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=armv5te-none-eabi -march=armv5te -marm -mfloat-abi=soft -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" -T "$ROOT/runtime/arm_versatilepb.ld" "$RT/armv5te_s.o" "$obj" "$RT/armv5te_c.o" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_semihost_cmd "$wdir" "$(find_tool qemu-system-arm)" -M versatilepb -cpu arm926 -nographic -monitor none -serial none -semihosting-config enable=on,target=native -kernel "$elf")"
                status="EXEC"
            fi ;;
        armv4t)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=armv4t-none-eabi -march=armv4t -marm -mfloat-abi=soft -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" -T "$ROOT/runtime/arm_versatilepb.ld" "$RT/armv4t_s.o" "$obj" "$RT/armv4t_c.o" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_semihost_cmd "$wdir" "$(find_tool qemu-system-arm)" -M versatilepb -cpu ti925t -nographic -monitor none -serial none -semihosting-config enable=on,target=native -kernel "$elf")"
                status="EXEC"
            fi ;;
        thumbv7em)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=thumbv7em-none-eabihf -mcpu=cortex-m7 -mfpu=fpv5-d16 -mfloat-abi=hard -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" -T "$ROOT/runtime/thumb2_mps2_an500.ld" "$RT/thumbv7em_s.o" "$obj" "$RT/thumbv7em_c.o" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_semihost_cmd "$wdir" "$(find_tool qemu-system-arm)" -M mps2-an500 -nographic -monitor none -serial none -semihosting-config enable=on,target=native -kernel "$elf")"
                status="EXEC"
            fi ;;
        thumbv7m)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=thumbv7m-none-eabi -mcpu=cortex-m3 -mthumb -mfloat-abi=soft -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" -T "$ROOT/runtime/thumb2_mps2_an500.ld" "$RT/thumbv7m_s.o" "$obj" "$RT/thumbv7m_c.o" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_semihost_cmd "$wdir" "$(find_tool qemu-system-arm)" -M mps2-an385 -nographic -monitor none -serial none -semihosting-config enable=on,target=native -kernel "$elf")"
                status="EXEC"
            fi ;;
        thumbv8m_main_hf)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=thumbv8m.main-none-eabihf -march=armv8-m.main -mthumb -mfpu=fpv5-d16 -mfloat-abi=hard -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" -T "$ROOT/runtime/thumb2_mps3_an547.ld" "$RT/thumbv8m_main_hf_s.o" "$obj" "$RT/thumbv8m_main_hf_c.o" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_semihost_cmd "$wdir" "$(find_tool qemu-system-arm)" -M mps3-an547 -cpu cortex-m55 -nographic -monitor none -serial none -semihosting-config enable=on,target=native -kernel "$elf")"
                status="EXEC"
            fi ;;
        thumbv8m_main_sf)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=thumbv8m.main-none-eabi -march=armv8-m.main -mthumb -mfloat-abi=soft -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" -T "$ROOT/runtime/thumb2_mps2_an505.ld" "$RT/thumbv8m_main_sf_s.o" "$obj" "$RT/thumbv8m_main_sf_c.o" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_semihost_cmd "$wdir" "$(find_tool qemu-system-arm)" -M mps2-an505 -cpu cortex-m33 -nographic -monitor none -serial none -semihosting-config enable=on,target=native -kernel "$elf")"
                status="EXEC"
            fi ;;
        thumbv8m_base)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=thumbv8m.base-none-eabi -march=armv8-m.base -mthumb -mfloat-abi=soft -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" -T "$ROOT/runtime/thumb2_mps2_an505.ld" "$RT/thumbv8m_base_s.o" "$obj" "$RT/thumbv8m_base_c.o" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_semihost_cmd "$wdir" "$(find_tool qemu-system-arm)" -M mps2-an505 -cpu cortex-m33 -nographic -monitor none -serial none -semihosting-config enable=on,target=native -kernel "$elf")"
                status="EXEC"
            fi ;;
        thumbv6m)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=thumbv6m-none-eabi -mcpu=cortex-m0 -mthumb -mfloat-abi=soft -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" -T "$ROOT/runtime/cortex_m0.ld" "$RT/thumbv6m_s.o" "$obj" "$RT/thumbv6m_c.o" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_semihost_cmd "$wdir" "$(find_tool qemu-system-arm)" -M microbit -nographic -monitor none -serial none -semihosting-config enable=on,target=native -kernel "$elf")"
                status="EXEC"
            fi ;;
        mips64)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=mips64-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" -T "$ROOT/runtime/mips64_malta.ld" "$RT/mips64_s.o" "$RT/mips64_c.o" "$obj" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_pir_exit_cmd "$wdir" "$(find_tool qemu-system-mips64)" -M malta -cpu MIPS64R2-generic -nographic -monitor none -no-reboot -kernel "$elf")"
                status="EXEC"
            fi ;;
        mips64el)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=mips64el-unknown-elf -mcpu=mips64r2 -mabi=64 -mno-abicalls -fno-pic -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" -T "$ROOT/runtime/mips64_malta.ld" "$RT/mips64el_s.o" "$RT/mips64el_c.o" "$obj" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_pir_exit_cmd "$wdir" "$(find_tool qemu-system-mips64el)" -M malta -cpu MIPS64R2-generic -nographic -monitor none -no-reboot -kernel "$elf")"
                status="EXEC"
            fi ;;
        mips32)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=mips-unknown-elf -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" -T "$ROOT/runtime/mips32_malta.ld" "$RT/mips32_s.o" "$RT/mips32_c.o" "$obj" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_pir_exit_cmd "$wdir" "$(find_tool qemu-system-mips)" -M malta -nographic -monitor none -no-reboot -kernel "$elf")"
                status="EXEC"
            fi ;;
        mips32el)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=mipsel-unknown-elf -mcpu=mips32r2 -mabi=32 -mno-abicalls -fno-pic -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" -T "$ROOT/runtime/mips32_malta.ld" "$RT/mips32el_s.o" "$RT/mips32el_c.o" "$obj" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_pir_exit_cmd "$wdir" "$(find_tool qemu-system-mipsel)" -M malta -nographic -monitor none -no-reboot -kernel "$elf")"
                status="EXEC"
            fi ;;
        sparc64)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=sparc64-unknown-elf -mcpu=v9 -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" -T "$ROOT/runtime/sparc64_sun4u.ld" "$RT/sparc64_s.o" "$RT/sparc64_c.o" "$obj" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_pir_exit_cmd "$wdir" "$(find_tool qemu-system-sparc64)" -M sun4u -nographic -monitor none -no-reboot -bios "$RT/sparc64_boot.bin" -device "loader,file=$elf")"
                status="EXEC"
            fi ;;
        sparc32)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=sparc-unknown-elf -mcpu=v8 -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$SPARC32_LD" -o "$elf" "$RT/sparc32_s.o" "$RT/sparc32_c.o" "$obj" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_pir_exit_cmd "$wdir" "$(find_tool qemu-system-sparc)" -M leon3_generic -nographic -monitor none -no-reboot -kernel "$elf")"
                status="EXEC"
            fi ;;
        s390x)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=s390x-unknown-linux-gnu -march=z13 -fno-pic -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$S390_LD" -o "$elf" "$RT/s390x_s.o" "$RT/s390x_c.o" "$obj" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_pir_exit_cmd "$wdir" "$(find_tool qemu-system-s390x)" -M s390-ccw-virtio -cpu max -nographic -monitor none -no-reboot -kernel "$elf")"
                status="EXEC"
            fi ;;
        loongarch64)
            if ! "$PIRC" --target="$tgt" "$OPT" -c "$comb_pir" -o "$obj" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$LD_BIN" -T "$ROOT/runtime/loongarch64_virt.ld" "$RT/la64_s.o" "$RT/la64_c.o" "$obj" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_pir_exit_cmd "$wdir" "$(find_tool qemu-system-loongarch64)" -M virt -nographic -monitor none -no-reboot -kernel "$elf")"
                status="EXEC"
            fi ;;
        m68k)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$M68K_AS" -o "$elf" "$ROOT/runtime/pir_rt_m68k.S" "$RT/m68k_pir.s" "$asm" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_pir_exit_cmd "$wdir" "$(find_tool qemu-system-m68k)" -M virt -cpu m68040 -m 32M -nographic -monitor none -kernel "$elf")"
                status="EXEC"
            fi ;;
        xtensa)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$XT_ASLD" -o "$elf" "$ROOT/runtime/pir_rt_xtensa.S" "$RT/xtensa_pir.s" "$RT/xtensa_sf.s" "$asm" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc="$(run_semihost_cmd "$wdir" "$(find_tool qemu-system-xtensa)" -M sim -cpu dc232b -nographic -monitor none -semihosting -kernel "$elf")"
                status="EXEC"
            fi ;;
        avr)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=avr -mmcu=atmega1280 -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" -T "$ROOT/runtime/avr_mega1280.ld" "$RT/avr_s.o" "$RT/avr_c.o" "$obj" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rm -f "$wdir/avr.out" "$wdir/avr.ec"
                rc=0
                "$PIR_TIMEOUT" --poll-byte 12 "$wdir/avr.ec" "$(find_tool qemu-system-avr)" \
                    -M mega -display none -no-reboot \
                    -serial "file:$wdir/avr.out" -serial "file:$wdir/avr.ec" -bios "$elf" </dev/null || rc=$?
                status="EXEC"
            fi ;;
        msp430)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$CLANG" --target=msp430-unknown-elf -c "$asm" -o "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" --gc-sections -T "$ROOT/runtime/msp430.ld" "$RT/msp430_s.o" "$RT/msp430_c.o" "$obj" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc=0
                "$PIR_TIMEOUT" --devnull --timeout-rc 255 15 "$MSP_SIM" "$elf" </dev/null || rc=$?
                status="EXEC"
            fi ;;
        pic18)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            else
                rc=0
                "$PIR_TIMEOUT" --stdout "$wdir/sim.out" --stderr "$err_f" --timeout-rc 255 20 \
                    "$PIC18_SIM" "$ROOT/runtime/pir_rt_pic18.S" "$RT/pic18_pir.s" "$RT/pic18_sf.s" "$asm" </dev/null || rc=$?
                status="EXEC"
            fi ;;
        pic16)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            else
                rc=0
                "$PIR_TIMEOUT" --stdout "$wdir/sim.out" --stderr "$err_f" --timeout-rc 255 20 \
                    "$PIC16_SIM" "$ROOT/runtime/pir_rt_pic16.S" "$RT/pic16_pir.s" "$RT/pic16_sf.s" "$asm" </dev/null || rc=$?
                status="EXEC"
            fi ;;
        i8051)
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            else
                rc=0
                "$PIR_TIMEOUT" --stdout "$wdir/sim.out" --stderr "$err_f" --timeout-rc 255 20 \
                    "$I8051_SIM" --max-steps 80000000 "$ROOT/runtime/pir_rt_i8051.S" "$RT/i8051_pir.s" "$RT/i8051_sf.s" "$asm" </dev/null || rc=$?
                status="EXEC"
            fi ;;
        z80)
            if [ -z "$UCSIM_Z80" ]; then status="NO_EMU"
            elif ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$Z80_TOOL" asm-gc "$asm" "$obj" >"$err_f" 2>&1; then status="ASM_FAIL"
            elif ! "$LD_BIN" --gc-sections -e _start "$RT/z80_s.o" "$obj" "$RT/z80_pir.o" "$RT/z80_sf.o" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            elif ! "$Z80_TOOL" elf2ihx "$elf" "$wdir/prog.ihx" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rm -f "$wdir/sim.out" "$wdir/ucsim.log"
                printf "run\ndump /x rom 0xfffe 0xfffe\nquit\n" | \
                    "$PIR_TIMEOUT" 15 "$UCSIM_Z80" -t Z80 -q -I "if=rom[0xFFFF],out=$wdir/sim.out" "$wdir/prog.ihx" \
                    >"$wdir/ucsim.log" 2>"$err_f" || true
                local hex_ec
                hex_ec="$(sed -n 's/^0xfffe[[:space:]][[:space:]]*\([0-9a-fA-F][0-9a-fA-F]\).*/\1/p' "$wdir/ucsim.log" | tail -n 1)"
                [ -n "$hex_ec" ] && rc="$((0x$hex_ec))"
                status="EXEC"
            fi ;;
        stm8)
            if [ -z "$UCSIM_STM8" ]; then status="NO_EMU"
            elif ! "$PIRC" --target="$tgt" "$OPT" -c "$comb_pir" -o "$obj" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$LD_BIN" --gc-sections -T "$ROOT/runtime/stm8.ld" "$RT/stm8_crt_i32.o" "$obj" "$RT/stm8_pir.o" "$RT/stm8_sf.o" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            elif ! "$STM8_TOOL" --elf2ihx "$elf" "$wdir/prog.ihx" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rm -f "$wdir/sim.out" "$wdir/ec.bin"
                printf 'sp_limit = 0\nrollover = 0\nrun\nquit\n' | \
                    "$PIR_TIMEOUT" 15 "$UCSIM_STM8" -t STM8S208 -q \
                        -S "uart=1,out=$wdir/sim.out" -S "uart=3,out=$wdir/ec.bin" \
                        "$wdir/prog.ihx" >/dev/null 2>"$err_f" || true
                [ -s "$wdir/ec.bin" ] && rc="$(od -An -tu1 -N1 "$wdir/ec.bin" | tr -d ' \t\r\n')"
                status="EXEC"
            fi ;;
        mos6502|mos65c02|mos65816)
            local mcpu="6502" m_rt="$ROOT/runtime/pir_rt_mos6502.S"
            [ "$key" = "mos65c02" ] && mcpu="65c02"
            [ "$key" = "mos65816" ] && { mcpu="65816"; m_rt="$ROOT/runtime/pir_rt_mos65816.S"; }
            if ! "$PIRC" --target="$tgt" "$OPT" -S "$comb_pir" -o "$asm" >"$err_f" 2>&1; then status="CG_FAIL"
            else
                rc=0
                "$PIR_TIMEOUT" --stdout "$wdir/sim.out" --stderr "$err_f" --timeout-rc 255 20 \
                    "$MOS65_SIM" --cpu="$mcpu" --max-steps 80000000 "$m_rt" "$RT/${key}_pir.s" "$RT/${key}_sf.s" "$asm" </dev/null || rc=$?
                status="EXEC"
            fi ;;
        i8086)
            local q_i86
            q_i86="$(find_tool qemu-system-i386 || true)"
            local crt_i86="$RT/i8086_crt_i32.o"
            if grep -qE '^[[:space:]]*\.proc[[:space:]]+.*@main[[:space:]]*\([^)]*\)[[:space:]]*:[[:space:]]*i32' "$comb_pir" && \
               ! grep -qE '^[[:space:]]*\.proc[[:space:]]+.*@main[[:space:]]*\([^)]*\)[[:space:]]*:[[:space:]]*i32.*cc[[:space:]]+"c"' "$comb_pir"; then
                crt_i86="$RT/i8086_crt_sret.o"
            fi
            if [ -z "$q_i86" ]; then status="NO_EMU"
            elif ! "$PIRC" --target="$tgt" "$OPT" -c "$comb_pir" -o "$obj" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$LD_BIN" --gc-sections -T "$ROOT/runtime/i8086.ld" "$crt_i86" "$obj" "$RT/i8086_pir.o" "$RT/i8086_sf.o" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            elif ! "$I8086_TOOL" --elf2floppy "$elf" "$wdir/prog.img" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rm -f "$wdir/sim.out" "$wdir/ec.bin"
                "$PIR_TIMEOUT" 15 "$q_i86" -M isapc -cpu 486 -m 16M \
                    -display none -monitor none -serial none -no-reboot \
                    -drive "format=raw,file=$wdir/prog.img,if=floppy,index=0" \
                    -chardev "file,id=out0,path=$wdir/sim.out" \
                    -device "isa-debugcon,iobase=0xe9,chardev=out0" \
                    -chardev "file,id=ec0,path=$wdir/ec.bin" \
                    -device "isa-debugcon,iobase=0xea,chardev=ec0" \
                    -device "isa-debug-exit,iobase=0x501,iosize=1" \
                    >/dev/null 2>"$err_f" || true
                [ -s "$wdir/ec.bin" ] && rc="$(od -An -tu1 -N1 "$wdir/ec.bin" | tr -d ' \t\r\n')"
                status="EXEC"
            fi ;;
        pic24)
            local crt_p24="$RT/pic24_crt_i32.o"
            if grep -qE '^[[:space:]]*\.proc[[:space:]]+.*@main[[:space:]]*\([^)]*\)[[:space:]]*:[[:space:]]*i32' "$comb_pir" && \
               ! grep -qE '^[[:space:]]*\.proc[[:space:]]+.*@main[[:space:]]*\([^)]*\)[[:space:]]*:[[:space:]]*i32.*cc[[:space:]]+"c"' "$comb_pir"; then
                crt_p24="$RT/pic24_crt_sret.o"
            fi
            if ! "$PIRC" --target="$tgt" "$OPT" -c "$comb_pir" -o "$obj" >"$err_f" 2>&1; then status="CG_FAIL"
            elif ! "$LD_BIN" --gc-sections -T "$ROOT/runtime/pic24.ld" "$crt_p24" "$obj" "$RT/pic24_pir.o" "$RT/pic24_sf.o" -o "$elf" >"$err_f" 2>&1; then status="LINK_FAIL"
            else
                rc=0
                "$PIR_TIMEOUT" --stdout "$wdir/sim.out" --stderr "$err_f" --timeout-rc 255 20 \
                    "$PIC24_SIM" --max-steps 80000000 "$elf" </dev/null || rc=$?
                status="EXEC"
            fi ;;
        *)
            status="NO_EMU" ;;
    esac

    local msg=""
    if [ "$status" = "EXEC" ] && [ "$rc" = "42" ]; then
        printf '%s|%s|PASS|42|\n' "$fe" "$tgt" > "$res_f"
    else
        msg="$(head -n 2 "$err_f" 2>/dev/null | tr '\n\r|' '   ')"
        printf '%s|%s|%s|%s|%s\n' "$fe" "$tgt" "$status" "$rc" "$msg" > "$res_f"
    fi
    rm -rf "$wdir"
}

# ---------------------------------------------------------------------------
# 8. Dispatch all (target, frontend) jobs across worker pool (bash 3.2 safe)
# ---------------------------------------------------------------------------
TOTAL_JOBS=$(( ${#TARGETS[@]} * ${#FRONTENDS[@]} ))
idx=0
done_cnt=0
ACTIVE_PIDS=()

for tgt in "${TARGETS[@]}"; do
    for fe in "${FRONTENDS[@]}"; do
        idx=$((idx + 1))
        run_one_cell "$fe" "$tgt" "$idx" &
        ACTIVE_PIDS+=("$!")
        if [ "${#ACTIVE_PIDS[@]}" -ge "$JOBS" ]; then
            wait "${ACTIVE_PIDS[0]}" 2>/dev/null || true
            ACTIVE_PIDS=("${ACTIVE_PIDS[@]:1}")
            done_cnt=$((done_cnt + 1))
            if [ $((done_cnt % 100)) -eq 0 ]; then
                echo "  ... progress: $done_cnt / $TOTAL_JOBS completed"
            fi
        fi
    done
done
for pid in "${ACTIVE_PIDS[@]+"${ACTIVE_PIDS[@]}"}"; do
    wait "$pid" 2>/dev/null || true
done

# ---------------------------------------------------------------------------
# 9. Render matrix table & detailed summary (bash 3.2 safe indexed arrays)
# ---------------------------------------------------------------------------
emit_report() {
    local pass=0 fail=0 na=0 noemu=0
    local num_fe="${#FRONTENDS[@]}"
    local fe_pass=() fe_fail=() fe_na=()
    local fi=0
    while [ "$fi" -lt "$num_fe" ]; do
        fe_pass[$fi]=0
        fe_fail[$fi]=0
        fe_na[$fi]=0
        fi=$((fi + 1))
    done

    printf "\n%-34s" "TARGET"
    for fe in "${FRONTENDS[@]}"; do printf " %-6s" "$fe"; done
    printf "\n"
    printf "%-34s" "----------------------------------"
    for fe in "${FRONTENDS[@]}"; do printf " %-6s" "------"; done
    printf "\n"

    local fail_log="$TMP/failures.log"
    : > "$fail_log"
    local cidx=0
    for tgt in "${TARGETS[@]}"; do
        printf "%-34s" "$tgt"
        fi=0
        for fe in "${FRONTENDS[@]}"; do
            cidx=$((cidx + 1))
            local line r_fe r_tgt r_st r_rc r_msg
            line="$(cat "$TMP/res/${cidx}.txt" 2>/dev/null || echo "${fe}|${tgt}|MISSING|1|")"
            IFS='|' read -r r_fe r_tgt r_st r_rc r_msg <<< "$line"
            case "$r_st" in
                PASS)
                    printf " %-6s" "OK"
                    pass=$((pass + 1))
                    fe_pass[$fi]=$(( fe_pass[fi] + 1 ))
                    ;;
                NA)
                    printf " %-6s" "n/a"
                    na=$((na + 1))
                    fe_na[$fi]=$(( fe_na[fi] + 1 ))
                    ;;
                NO_EMU)
                    printf " %-6s" "noemu"
                    noemu=$((noemu + 1))
                    ;;
                EXEC)
                    printf " %-6s" "E:$r_rc"
                    fail=$((fail + 1))
                    fe_fail[$fi]=$(( fe_fail[fi] + 1 ))
                    printf '  FAIL [%-6s @ %-34s] EXEC(rc=%s) %s\n' "$fe" "$tgt" "$r_rc" "$r_msg" >> "$fail_log"
                    ;;
                *)
                    local short="${r_st%_FAIL}"
                    printf " %-6s" "$short"
                    fail=$((fail + 1))
                    fe_fail[$fi]=$(( fe_fail[fi] + 1 ))
                    printf '  FAIL [%-6s @ %-34s] %s: %s\n' "$fe" "$tgt" "$r_st" "$r_msg" >> "$fail_log"
                    ;;
            esac
            fi=$((fi + 1))
        done
        printf "\n"
    done

    echo ""
    echo "Per-Frontend Summary:"
    printf "  %-8s %6s %6s %6s\n" "FRONTEND" "PASS" "FAIL" "N/A"
    printf "  %-8s %6s %6s %6s\n" "--------" "------" "------" "------"
    fi=0
    for fe in "${FRONTENDS[@]}"; do
        printf "  %-8s %6d %6d %6d\n" "$fe" "${fe_pass[$fi]}" "${fe_fail[$fi]}" "${fe_na[$fi]}"
        fi=$((fi + 1))
    done

    if [ -s "$fail_log" ]; then
        echo ""
        echo "Failure Details (showing up to 200; E:1..8 = sub-check 1..8 failed, E:124/255 = timeout/trap):"
        head -n 200 "$fail_log"
        local total_f
        total_f="$(wc -l < "$fail_log" | tr -d ' ')"
        if [ "$total_f" -gt 200 ]; then
            echo "  ... ($((total_f - 200)) more failures omitted)"
        fi
    fi

    echo ""
    echo "[portability-matrix] Summary: $pass passed, $fail failed, $na n/a, $noemu no-emulator (total=$TOTAL_JOBS)"
    [ "$fail" -eq 0 ]
}

if [ -n "$REPORT_FILE" ]; then
    emit_report | tee "$REPORT_FILE"
    exit "${PIPESTATUS[0]}"
else
    emit_report
fi
