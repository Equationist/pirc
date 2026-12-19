#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# 7-Target Embedded C Cycle-Accurate Benchmark Suite:
#   1. cortex-m4f  (thumbv7em-none-eabihf,   cm4_cycle_sim    DDI 0439B + FPv4-SP)
#   2. cortex-m0   (thumbv6m-none-eabi,      cm0_cycle_sim    DDI 0432C §3.3.1)
#   3. rv32imac    (riscv32imac-unknown-elf, rv_cycle_sim     5-stage in-order, soft-FP + RVC)
#   4. rv32imafc   (riscv32imafc-unknown-elf,rv_cycle_sim     5-stage in-order, HW f32 + RVC)
#   5. rv32ec      (riscv32ec-unknown-elf,   rv_cycle_sim     5-stage in-order, 16-reg RVC)
#   6. avr         (avr-unknown-elf,         avr_cycle_sim    ATmega1280 DS40002198A)
#   7. msp430      (msp430-unknown-elf,      msp430_cycle_sim TI SLAU144J)
#
# Compares cc-pir + pirc against Clang (all 7 targets) and arm-none-eabi-gcc (M4F, M0),
# measuring Exact Cycles, Benchmark Object Code Size (.text + .rodata), Peak Stack Bytes,
# and Differential Checksums.
#
# Env knobs:
#   OPT=-O2|-O3       Optimization level (default: -O3)
#   TARGETS=all|...   Space-separated subset of:
#                       cortex-m4f cortex-m0 rv32imac rv32imafc rv32ec avr msp430
#   BENCHES=all|...   Space-separated subset of benchmark basenames

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SUITE_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
ROOT="$(cd "$SUITE_DIR/../.." && pwd)"
# shellcheck source=../../lib/host_env.sh
. "$ROOT/tests/lib/host_env.sh"

PIRC="${PIRC:-$ROOT/build/pirc}"
CC_PIR="${CC_PIR:-$ROOT/frontends/cc-pir/cc-pir}"
LD="${PIRLD:-$ROOT/build/pirld}"
OPT="${OPT:--O3}"
TARGETS="${TARGETS:-all}"
BENCHES="${BENCHES:-all}"

CLANG="$(pir_find_tool /opt/homebrew/opt/llvm/bin/clang /usr/local/opt/llvm/bin/clang clang || true)"
ARM_GCC="$(pir_find_tool arm-none-eabi-gcc /opt/homebrew/bin/arm-none-eabi-gcc /usr/local/bin/arm-none-eabi-gcc || true)"

RESULTS_DIR="$SUITE_DIR/results"
mkdir -p "$RESULTS_DIR"
OUT_TSV="${OUT_TSV:-$RESULTS_DIR/embedded_c_${OPT#-}.tsv}"

TMPD="$(mktemp -d "${TMPDIR:-/tmp}/pirc_embc.XXXXXX")"
trap 'rm -rf "$TMPD"' EXIT

want_target() {
    [ "$TARGETS" = "all" ] && return 0
    case " $TARGETS " in *" $1 "*) return 0 ;; *) return 1 ;; esac
}

want_bench() {
    [ "$BENCHES" = "all" ] && return 0
    case " $BENCHES " in *" $1 "*) return 0 ;; *) return 1 ;; esac
}

# Measure benchmark object code + rodata bytes directly from ELF32 section headers
obj_code_bytes() {
    python3 - "$1" <<'PY'
import struct, sys
with open(sys.argv[1], "rb") as f:
    b = f.read()
if len(b) < 52 or b[:4] != b"\x7fELF" or b[4] != 1:
    print(0); sys.exit(0)
e_shoff = struct.unpack_from("<I", b, 32)[0]
e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", b, 46)
shstr_off = struct.unpack_from("<I", b, e_shoff + e_shstrndx * e_shentsize + 16)[0]
total = 0
for i in range(e_shnum):
    off = e_shoff + i * e_shentsize
    sh_name, sh_type, sh_flags, _, _, sh_size = struct.unpack_from("<IIIIII", b, off)
    # SHF_ALLOC (0x2) & not NOBITS (sh_type != 8) & (SHF_EXECINSTR 0x4 or not SHF_WRITE 0x1)
    if (sh_flags & 0x2) and sh_type != 8 and ((sh_flags & 0x4) or not (sh_flags & 0x1)):
        total += sh_size
print(total)
PY
}

# Build all 5 exact cycle simulators
echo "=== 7-Target Embedded C Cycle-Accurate Benchmark Suite (${OPT}) ==="
echo "  pirc   : $("$PIRC" --version)"
echo "  clang  : ${CLANG:-none}"
echo "  arm-gcc: ${ARM_GCC:-none}"
echo "  linker : $LD"
echo ""

SIM_CM4="$TMPD/cm4_cycle_sim"
SIM_CM0="$TMPD/cm0_cycle_sim"
SIM_RV="$TMPD/rv_cycle_sim"
SIM_AVR="$TMPD/avr_cycle_sim"
SIM_MSP="$TMPD/msp430_cycle_sim"

cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
    "$SUITE_DIR/sim/cm4_cycle_sim.c" -o "$SIM_CM4" -lm
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
    "$ROOT/tests/benchmarks_embedded/cm0_cycle_sim.c" -o "$SIM_CM0"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
    "$ROOT/tests/benchmarks_embedded/rv_cycle_sim.c" -o "$SIM_RV"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
    "$SUITE_DIR/sim/avr_cycle_sim.c" -o "$SIM_AVR"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
    "$SUITE_DIR/sim/msp430_cycle_sim.c" -o "$SIM_MSP"

printf "target\tbenchmark\tcompiler\tcycles\tinsns\tcode_bytes\tstack_peak\tchecksum\tstatus\n" > "$OUT_TSV"

INC_EMB="$SCRIPT_DIR/include"
INC_SLIM="$ROOT/frontends/cc-pir/slimcc_headers/include"

# Run one compiled ELF in a simulator and record metrics
run_sim_record() {
    local tgt="$1"
    local bname="$2"
    local comp="$3"
    local obj="$4"
    local elf="$5"
    local ref_chk_file="$6"
    shift 6
    local sim_cmd=("$@")

    local sz
    sz="$(obj_code_bytes "$obj")"

    set +e
    "${sim_cmd[@]}" "$elf" >"$TMPD/sim.out" 2>"$TMPD/sim.err"
    local rc=$?
    set -e

    local cyc ins spk chk st
    cyc="$(awk '{for(i=1;i<=NF;i++) if($i~/^CYCLES=/){sub(/^CYCLES=/,"",$i); print $i; exit}}' "$TMPD/sim.err")"
    ins="$(awk '{for(i=1;i<=NF;i++) if($i~/^INSNS=/){sub(/^INSNS=/,"",$i); print $i; exit}}' "$TMPD/sim.err")"
    spk="$(awk '{for(i=1;i<=NF;i++) if($i~/^STACK_PEAK=/){sub(/^STACK_PEAK=/,"",$i); print $i; exit}}' "$TMPD/sim.err")"
    chk="$(LC_ALL=C awk -F= '/^CHK=/{print $2; exit}' "$TMPD/sim.out" | tr -d '\r\n')"
    st="OK"
    if [ "$rc" -ne 0 ] || [ -z "$cyc" ] || [ -z "$chk" ]; then
        st="RUN_FAIL(rc=$rc)"
    else
        if [ ! -s "$ref_chk_file" ]; then
            printf '%s' "$chk" > "$ref_chk_file"
        else
            local ref
            ref="$(cat "$ref_chk_file")"
            if [ "$chk" != "$ref" ]; then
                st="CHK_MISMATCH"
            fi
        fi
    fi

    printf "  %-22s %-6s %10s cyc  %9s ins  %6s B  stk=%5s B  %s  [%s]\n" \
        "$bname" "$comp" "${cyc:-ERR}" "${ins:-ERR}" "$sz" "${spk:-0}" "${chk:-NONE}" "$st"
    printf "%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n" \
        "$tgt" "$bname" "$comp" "${cyc:-0}" "${ins:-0}" "$sz" "${spk:-0}" "${chk:-}" "$st" >> "$OUT_TSV"
}

# ---------------------------------------------------------------------------
# 1. ARM Cortex-M4F (thumbv7em-none-eabihf)
# ---------------------------------------------------------------------------
if want_target cortex-m4f; then
    echo "--- [1/7] ARM Cortex-M4F (thumbv7em-none-eabihf, cm4_cycle_sim DDI 0439B + FPv4-SP) ---"
    "$CLANG" --target=thumbv7em-none-eabihf -mcpu=cortex-m4 -mfpu=fpv4-sp-d16 -mfloat-abi=hard \
        -c "$ROOT/runtime/pir_rt_thumb2.S" -o "$TMPD/m4_rt_s.o"
    "$CLANG" --target=thumbv7em-none-eabihf -mcpu=cortex-m4 -mfpu=fpv4-sp-d16 -mfloat-abi=hard \
        -ffreestanding -O2 -I"$INC_EMB" -c "$SCRIPT_DIR/rt/m4_rt_min.c" -o "$TMPD/m4_rt_c.o"

    for src in "$SCRIPT_DIR"/[0-9][0-9]_*.c; do
        bname="$(basename "$src" .c)"
        want_bench "$bname" || continue
        rm -f "$TMPD/ref_chk.txt"

        # pirc
        if "$CC_PIR" --pirc="$PIRC" --target=thumbv7em-none-eabihf -I"$INC_EMB" -I"$INC_SLIM" \
            --emit-pir -S "$src" -o "$TMPD/m4_${bname}.pir" 2>"$TMPD/cerr.txt" && \
           "$PIRC" --target=thumbv7em-none-eabihf "$OPT" -c "$TMPD/m4_${bname}.pir" -o "$TMPD/m4_${bname}_pirc.o" 2>"$TMPD/cerr.txt" && \
           "$LD" -T "$ROOT/runtime/thumb2_mps2_an500.ld" "$TMPD/m4_rt_s.o" "$TMPD/m4_rt_c.o" "$TMPD/m4_${bname}_pirc.o" -o "$TMPD/m4_${bname}_pirc.elf" 2>"$TMPD/cerr.txt"; then
            run_sim_record cortex-m4f "$bname" pirc "$TMPD/m4_${bname}_pirc.o" "$TMPD/m4_${bname}_pirc.elf" "$TMPD/ref_chk.txt" \
                "$SIM_CM4" --cycles --max-steps 50000000
        else
            echo "  [$bname/pirc] BUILD FAIL"; head -n 5 "$TMPD/cerr.txt" | sed 's/^/    /'
            printf "cortex-m4f\t%s\tpirc\t0\t0\t0\t0\t\tBUILD_FAIL\n" "$bname" >> "$OUT_TSV"
        fi

        # clang
        if [ -n "$CLANG" ]; then
            if "$CLANG" --target=thumbv7em-none-eabihf -mcpu=cortex-m4 -mfpu=fpv4-sp-d16 -mfloat-abi=hard \
                -ffreestanding -fno-builtin "$OPT" -I"$INC_EMB" -c "$src" -o "$TMPD/m4_${bname}_clang.o" 2>"$TMPD/cerr.txt" && \
               "$LD" -T "$ROOT/runtime/thumb2_mps2_an500.ld" "$TMPD/m4_rt_s.o" "$TMPD/m4_rt_c.o" "$TMPD/m4_${bname}_clang.o" -o "$TMPD/m4_${bname}_clang.elf" 2>"$TMPD/cerr.txt"; then
                run_sim_record cortex-m4f "$bname" clang "$TMPD/m4_${bname}_clang.o" "$TMPD/m4_${bname}_clang.elf" "$TMPD/ref_chk.txt" \
                    "$SIM_CM4" --cycles --max-steps 50000000
            else
                echo "  [$bname/clang] BUILD FAIL"; head -n 5 "$TMPD/cerr.txt" | sed 's/^/    /'
                printf "cortex-m4f\t%s\tclang\t0\t0\t0\t0\t\tBUILD_FAIL\n" "$bname" >> "$OUT_TSV"
            fi
        fi

        # arm-none-eabi-gcc
        if [ -n "$ARM_GCC" ]; then
            if "$ARM_GCC" -mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard \
                -ffreestanding -fno-builtin "$OPT" -I"$INC_EMB" -c "$src" -o "$TMPD/m4_${bname}_gcc.o" 2>"$TMPD/cerr.txt" && \
               "$LD" -T "$ROOT/runtime/thumb2_mps2_an500.ld" "$TMPD/m4_rt_s.o" "$TMPD/m4_rt_c.o" "$TMPD/m4_${bname}_gcc.o" -o "$TMPD/m4_${bname}_gcc.elf" 2>"$TMPD/cerr.txt"; then
                run_sim_record cortex-m4f "$bname" gcc "$TMPD/m4_${bname}_gcc.o" "$TMPD/m4_${bname}_gcc.elf" "$TMPD/ref_chk.txt" \
                    "$SIM_CM4" --cycles --max-steps 50000000
            else
                echo "  [$bname/gcc] BUILD FAIL"; head -n 5 "$TMPD/cerr.txt" | sed 's/^/    /'
                printf "cortex-m4f\t%s\tgcc\t0\t0\t0\t0\t\tBUILD_FAIL\n" "$bname" >> "$OUT_TSV"
            fi
        fi
    done
    echo ""
fi

# ---------------------------------------------------------------------------
# 2. ARM Cortex-M0 (thumbv6m-none-eabi)
# ---------------------------------------------------------------------------
if want_target cortex-m0; then
    echo "--- [2/7] ARM Cortex-M0 (thumbv6m-none-eabi, cm0_cycle_sim DDI 0432C §3.3.1) ---"
    sed 's/LENGTH = 16K/LENGTH = 512K/; s/LENGTH = 256K/LENGTH = 512K/' \
        "$ROOT/runtime/cortex_m0.ld" > "$TMPD/cm0_bench.ld"
    "$CLANG" --target=thumbv6m-none-eabi -mcpu=cortex-m0 -mthumb -mfloat-abi=soft \
        -c "$ROOT/runtime/pir_rt_thumb1.S" -o "$TMPD/cm0_rt_s.o"
    "$CLANG" --target=thumbv6m-none-eabi -mcpu=cortex-m0 -mthumb -mfloat-abi=soft \
        -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_thumb1.c" -o "$TMPD/cm0_rt_c.o"

    for src in "$SCRIPT_DIR"/[0-9][0-9]_*.c; do
        bname="$(basename "$src" .c)"
        want_bench "$bname" || continue
        rm -f "$TMPD/ref_chk.txt"

        if "$CC_PIR" --pirc="$PIRC" --target=thumbv6m-none-eabi -I"$INC_EMB" -I"$INC_SLIM" \
            --emit-pir -S "$src" -o "$TMPD/cm0_${bname}.pir" 2>"$TMPD/cerr.txt" && \
           "$PIRC" --target=thumbv6m-none-eabi "$OPT" -c "$TMPD/cm0_${bname}.pir" -o "$TMPD/cm0_${bname}_pirc.o" 2>"$TMPD/cerr.txt" && \
           "$LD" -T "$TMPD/cm0_bench.ld" "$TMPD/cm0_rt_s.o" "$TMPD/cm0_${bname}_pirc.o" "$TMPD/cm0_rt_c.o" -o "$TMPD/cm0_${bname}_pirc.elf" 2>"$TMPD/cerr.txt"; then
            run_sim_record cortex-m0 "$bname" pirc "$TMPD/cm0_${bname}_pirc.o" "$TMPD/cm0_${bname}_pirc.elf" "$TMPD/ref_chk.txt" \
                "$SIM_CM0" --cycles --max-steps 100000000
        else
            echo "  [$bname/pirc] BUILD FAIL"; head -n 5 "$TMPD/cerr.txt" | sed 's/^/    /'
            printf "cortex-m0\t%s\tpirc\t0\t0\t0\t0\t\tBUILD_FAIL\n" "$bname" >> "$OUT_TSV"
        fi

        if [ -n "$CLANG" ]; then
            if "$CLANG" --target=thumbv6m-none-eabi -mcpu=cortex-m0 -mthumb -mfloat-abi=soft \
                -ffreestanding -fno-builtin "$OPT" -I"$INC_EMB" -c "$src" -o "$TMPD/cm0_${bname}_clang.o" 2>"$TMPD/cerr.txt" && \
               "$LD" -T "$TMPD/cm0_bench.ld" "$TMPD/cm0_rt_s.o" "$TMPD/cm0_${bname}_clang.o" "$TMPD/cm0_rt_c.o" -o "$TMPD/cm0_${bname}_clang.elf" 2>"$TMPD/cerr.txt"; then
                run_sim_record cortex-m0 "$bname" clang "$TMPD/cm0_${bname}_clang.o" "$TMPD/cm0_${bname}_clang.elf" "$TMPD/ref_chk.txt" \
                    "$SIM_CM0" --cycles --max-steps 100000000
            else
                echo "  [$bname/clang] BUILD FAIL"; head -n 5 "$TMPD/cerr.txt" | sed 's/^/    /'
                printf "cortex-m0\t%s\tclang\t0\t0\t0\t0\t\tBUILD_FAIL\n" "$bname" >> "$OUT_TSV"
            fi
        fi

        if [ -n "$ARM_GCC" ]; then
            if "$ARM_GCC" -mcpu=cortex-m0 -mthumb -mfloat-abi=soft \
                -ffreestanding -fno-builtin "$OPT" -I"$INC_EMB" -c "$src" -o "$TMPD/cm0_${bname}_gcc.o" 2>"$TMPD/cerr.txt" && \
               "$LD" -T "$TMPD/cm0_bench.ld" "$TMPD/cm0_rt_s.o" "$TMPD/cm0_${bname}_gcc.o" "$TMPD/cm0_rt_c.o" -o "$TMPD/cm0_${bname}_gcc.elf" 2>"$TMPD/cerr.txt"; then
                run_sim_record cortex-m0 "$bname" gcc "$TMPD/cm0_${bname}_gcc.o" "$TMPD/cm0_${bname}_gcc.elf" "$TMPD/ref_chk.txt" \
                    "$SIM_CM0" --cycles --max-steps 100000000
            else
                echo "  [$bname/gcc] BUILD FAIL"; head -n 5 "$TMPD/cerr.txt" | sed 's/^/    /'
                printf "cortex-m0\t%s\tgcc\t0\t0\t0\t0\t\tBUILD_FAIL\n" "$bname" >> "$OUT_TSV"
            fi
        fi
    done
    echo ""
fi

# ---------------------------------------------------------------------------
# 3-5. RISC-V RV32IMAC, RV32IMAFC, RV32EC
# ---------------------------------------------------------------------------
run_rv_target() {
    local idx_lbl="$1"
    local tname="$2"
    local ptgt="$3"
    local march="$4"
    local mabi="$5"
    local rt_s="$6"
    local rt_c="$7"

    echo "--- [${idx_lbl}] RISC-V ${tname} (${ptgt}, rv_cycle_sim 5-stage in-order) ---"
    "$CLANG" --target=riscv32-unknown-elf -march="$march" -mabi="$mabi" -mno-relax \
        -c "$ROOT/$rt_s" -o "$TMPD/${tname}_rt_s.o"
    "$CLANG" --target=riscv32-unknown-elf -march="$march" -mabi="$mabi" -mno-relax \
        -ffreestanding -fno-builtin -O2 -DPIR_RT_NEED_GCC_FCMP=1 -c "$ROOT/$rt_c" -o "$TMPD/${tname}_rt_c.o"

    for src in "$SCRIPT_DIR"/[0-9][0-9]_*.c; do
        bname="$(basename "$src" .c)"
        want_bench "$bname" || continue
        rm -f "$TMPD/ref_chk.txt"

        if "$CC_PIR" --pirc="$PIRC" --target="$ptgt" -I"$INC_EMB" -I"$INC_SLIM" \
            --emit-pir -S "$src" -o "$TMPD/${tname}_${bname}.pir" 2>"$TMPD/cerr.txt" && \
           "$PIRC" --target="$ptgt" "$OPT" -c "$TMPD/${tname}_${bname}.pir" -o "$TMPD/${tname}_${bname}_pirc.o" 2>"$TMPD/cerr.txt" && \
           "$LD" -m elf32lriscv -T "$ROOT/runtime/rv32_virt.ld" "$TMPD/${tname}_rt_s.o" "$TMPD/${tname}_rt_c.o" "$TMPD/${tname}_${bname}_pirc.o" -o "$TMPD/${tname}_${bname}_pirc.elf" 2>"$TMPD/cerr.txt"; then
            run_sim_record "$tname" "$bname" pirc "$TMPD/${tname}_${bname}_pirc.o" "$TMPD/${tname}_${bname}_pirc.elf" "$TMPD/ref_chk.txt" \
                "$SIM_RV" --cycles --arch="$tname" --max-steps 100000000
        else
            echo "  [$bname/pirc] BUILD FAIL"; head -n 5 "$TMPD/cerr.txt" | sed 's/^/    /'
            printf "%s\t%s\tpirc\t0\t0\t0\t0\t\tBUILD_FAIL\n" "$tname" "$bname" >> "$OUT_TSV"
        fi

        if [ -n "$CLANG" ]; then
            if "$CLANG" --target=riscv32-unknown-elf -march="$march" -mabi="$mabi" -mno-relax \
                -ffreestanding -fno-builtin "$OPT" -I"$INC_EMB" -c "$src" -o "$TMPD/${tname}_${bname}_clang.o" 2>"$TMPD/cerr.txt" && \
               "$LD" -m elf32lriscv -T "$ROOT/runtime/rv32_virt.ld" "$TMPD/${tname}_rt_s.o" "$TMPD/${tname}_rt_c.o" "$TMPD/${tname}_${bname}_clang.o" -o "$TMPD/${tname}_${bname}_clang.elf" 2>"$TMPD/cerr.txt"; then
                run_sim_record "$tname" "$bname" clang "$TMPD/${tname}_${bname}_clang.o" "$TMPD/${tname}_${bname}_clang.elf" "$TMPD/ref_chk.txt" \
                    "$SIM_RV" --cycles --arch="$tname" --max-steps 100000000
            else
                echo "  [$bname/clang] BUILD FAIL"; head -n 5 "$TMPD/cerr.txt" | sed 's/^/    /'
                printf "%s\t%s\tclang\t0\t0\t0\t0\t\tBUILD_FAIL\n" "$tname" "$bname" >> "$OUT_TSV"
            fi
        fi
    done
    echo ""
}

if want_target rv32imac; then
    run_rv_target "3/7" "rv32imac" "riscv32imac-unknown-elf" "rv32imac" "ilp32" \
        "runtime/pir_rt_rv32.S" "runtime/pir_rt_rv32.c"
fi
if want_target rv32imafc; then
    run_rv_target "4/7" "rv32imafc" "riscv32imafc-unknown-elf" "rv32imafc" "ilp32f" \
        "runtime/pir_rt_rv32.S" "runtime/pir_rt_rv32.c"
fi
if want_target rv32ec; then
    run_rv_target "5/7" "rv32ec" "riscv32ec-unknown-elf" "rv32ec" "ilp32e" \
        "runtime/pir_rt_rv32ec.S" "runtime/pir_rt_rv32ec.c"
fi

# ---------------------------------------------------------------------------
# 6. AVR ATmega1280 (avr-unknown-elf)
# ---------------------------------------------------------------------------
if want_target avr; then
    echo "--- [6/7] AVR ATmega1280 (avr-unknown-elf, avr_cycle_sim DS40002198A) ---"
    "$CLANG" --target=avr -mmcu=atmega1280 -c "$ROOT/runtime/pir_rt_avr.S" -o "$TMPD/avr_rt_s.o"
    "$CLANG" --target=avr -mmcu=atmega1280 -mdouble=64 -ffreestanding -fno-builtin -O2 -DPIR_RT_NEED_GCC_FCMP=1 \
        -c "$ROOT/runtime/pir_rt_avr.c" -o "$TMPD/avr_rt_c.o"

    for src in "$SCRIPT_DIR"/[0-9][0-9]_*.c; do
        bname="$(basename "$src" .c)"
        want_bench "$bname" || continue
        rm -f "$TMPD/ref_chk.txt"

        if "$CC_PIR" --pirc="$PIRC" --target=avr-unknown-elf -I"$INC_EMB" -I"$INC_SLIM" \
            --emit-pir -S "$src" -o "$TMPD/avr_${bname}.pir" 2>"$TMPD/cerr.txt" && \
           "$PIRC" --target=avr-unknown-elf "$OPT" -c "$TMPD/avr_${bname}.pir" -o "$TMPD/avr_${bname}_pirc.o" 2>"$TMPD/cerr.txt" && \
           "$LD" -T "$ROOT/runtime/avr_mega1280.ld" "$TMPD/avr_rt_s.o" "$TMPD/avr_${bname}_pirc.o" "$TMPD/avr_rt_c.o" -o "$TMPD/avr_${bname}_pirc.elf" 2>"$TMPD/cerr.txt"; then
            run_sim_record avr "$bname" pirc "$TMPD/avr_${bname}_pirc.o" "$TMPD/avr_${bname}_pirc.elf" "$TMPD/ref_chk.txt" \
                "$SIM_AVR" --cycles --max-steps 100000000
        else
            echo "  [$bname/pirc] BUILD FAIL"; head -n 5 "$TMPD/cerr.txt" | sed 's/^/    /'
            printf "avr\t%s\tpirc\t0\t0\t0\t0\t\tBUILD_FAIL\n" "$bname" >> "$OUT_TSV"
        fi

        if [ -n "$CLANG" ]; then
            if "$CLANG" --target=avr -mmcu=atmega1280 -mdouble=64 -ffreestanding -fno-builtin "$OPT" \
                -I"$INC_EMB" -c "$src" -o "$TMPD/avr_${bname}_clang.o" 2>"$TMPD/cerr.txt" && \
               "$LD" -T "$ROOT/runtime/avr_mega1280.ld" "$TMPD/avr_rt_s.o" "$TMPD/avr_${bname}_clang.o" "$TMPD/avr_rt_c.o" -o "$TMPD/avr_${bname}_clang.elf" 2>"$TMPD/cerr.txt"; then
                run_sim_record avr "$bname" clang "$TMPD/avr_${bname}_clang.o" "$TMPD/avr_${bname}_clang.elf" "$TMPD/ref_chk.txt" \
                    "$SIM_AVR" --cycles --max-steps 100000000
            else
                echo "  [$bname/clang] BUILD FAIL"; head -n 5 "$TMPD/cerr.txt" | sed 's/^/    /'
                printf "avr\t%s\tclang\t0\t0\t0\t0\t\tBUILD_FAIL\n" "$bname" >> "$OUT_TSV"
            fi
        fi
    done
    echo ""
fi

# ---------------------------------------------------------------------------
# 7. TI MSP430 (msp430-unknown-elf)
# ---------------------------------------------------------------------------
if want_target msp430; then
    echo "--- [7/7] TI MSP430 (msp430-unknown-elf, msp430_cycle_sim TI SLAU144J) ---"
    "$CLANG" --target=msp430-unknown-elf -c "$ROOT/runtime/pir_rt_msp430.S" -o "$TMPD/msp_rt_s.o"
    "$CLANG" --target=msp430-unknown-elf -ffreestanding -fno-builtin -Os -ffunction-sections -fdata-sections \
        -c "$ROOT/runtime/pir_rt_msp430.c" -o "$TMPD/msp_rt_c.o"
    "$CLANG" --target=msp430-unknown-elf -ffreestanding -fno-builtin -Os -I"$INC_EMB" \
        -c "$SCRIPT_DIR/rt/msp430_fp_abi.c" -o "$TMPD/msp_fp.o"

    for src in "$SCRIPT_DIR"/[0-9][0-9]_*.c; do
        bname="$(basename "$src" .c)"
        want_bench "$bname" || continue
        rm -f "$TMPD/ref_chk.txt"

        if "$CC_PIR" --pirc="$PIRC" --target=msp430-unknown-elf -I"$INC_EMB" -I"$INC_SLIM" \
            --emit-pir -S "$src" -o "$TMPD/msp_${bname}.pir" 2>"$TMPD/cerr.txt" && \
           "$PIRC" --target=msp430-unknown-elf "$OPT" -c "$TMPD/msp_${bname}.pir" -o "$TMPD/msp_${bname}_pirc.o" 2>"$TMPD/cerr.txt" && \
           "$LD" --gc-sections -T "$ROOT/runtime/msp430.ld" "$TMPD/msp_rt_s.o" "$TMPD/msp_${bname}_pirc.o" "$TMPD/msp_rt_c.o" "$TMPD/msp_fp.o" -o "$TMPD/msp_${bname}_pirc.elf" 2>"$TMPD/cerr.txt"; then
            run_sim_record msp430 "$bname" pirc "$TMPD/msp_${bname}_pirc.o" "$TMPD/msp_${bname}_pirc.elf" "$TMPD/ref_chk.txt" \
                "$SIM_MSP" --cycles --max-steps 100000000
        else
            echo "  [$bname/pirc] BUILD FAIL"; head -n 5 "$TMPD/cerr.txt" | sed 's/^/    /'
            printf "msp430\t%s\tpirc\t0\t0\t0\t0\t\tBUILD_FAIL\n" "$bname" >> "$OUT_TSV"
        fi

        if [ -n "$CLANG" ]; then
            if "$CLANG" --target=msp430-unknown-elf -ffreestanding -fno-builtin "$OPT" \
                -I"$INC_EMB" -c "$src" -o "$TMPD/msp_${bname}_clang.o" 2>"$TMPD/cerr.txt" && \
               "$LD" --gc-sections -T "$ROOT/runtime/msp430.ld" "$TMPD/msp_rt_s.o" "$TMPD/msp_${bname}_clang.o" "$TMPD/msp_rt_c.o" "$TMPD/msp_fp.o" -o "$TMPD/msp_${bname}_clang.elf" 2>"$TMPD/cerr.txt"; then
                run_sim_record msp430 "$bname" clang "$TMPD/msp_${bname}_clang.o" "$TMPD/msp_${bname}_clang.elf" "$TMPD/ref_chk.txt" \
                    "$SIM_MSP" --cycles --max-steps 100000000
            else
                echo "  [$bname/clang] BUILD FAIL"; head -n 5 "$TMPD/cerr.txt" | sed 's/^/    /'
                printf "msp430\t%s\tclang\t0\t0\t0\t0\t\tBUILD_FAIL\n" "$bname" >> "$OUT_TSV"
            fi
        fi
    done
    echo ""
fi

python3 "$SUITE_DIR/lib/stats_report.py" embedded "$OUT_TSV" clang
echo ""
echo "Results written to: $OUT_TSV"
