#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Embedded Cycle-Time Benchmark Suite:
#   1. Intel 8051 (i8051-unknown-elf): exact MCS-51 machine cycles via i8051_as_sim --cycles
#   2. ARM Cortex-M4 (thumbv7em-none-eabihf, -mcpu=cortex-m4): deterministic simulated cycles
#      via QEMU -M mps2-an386 -icount shift=0,align=off,sleep=off + SysTick CVR
#   3. ARM Cortex-M0 (thumbv6m-none-eabi): exact ARMv6-M DDI 0432C §3.3.1 cycles via cm0_cycle_sim
#   4. RISC-V RV32EC (riscv32ec-unknown-elf): 5-stage in-order cycles via rv_cycle_sim --arch=rv32ec
#   5. RISC-V RV32IMAFD (riscv32-unknown-elf): 5-stage in-order cycles via rv_cycle_sim --arch=rv32
#   6. RISC-V RV64IMAFD (riscv64-unknown-elf): 5-stage in-order cycles via rv_cycle_sim --arch=rv64
#
# Env knobs:
#   OPT=-O2|-O3        Optimization level (default: -O2)
#   TARGETS=all|...    Space-separated subset of: i8051 cm4 cm0 rv32ec rv32 rv64 (default: all)

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
# shellcheck source=../lib/host_env.sh
. "$ROOT/tests/lib/host_env.sh"

PIRC="${PIRC:-$ROOT/build/pirc}"
OPT="${OPT:--O2}"
TARGETS="${TARGETS:-all}"
T2_CC="${PIRC_THUMB2_CC:-$(pir_find_tool /opt/homebrew/opt/llvm/bin/clang /usr/local/opt/llvm/bin/clang clang || echo clang)}"
T2_LD="${PIRC_THUMB2_LD:-$(pir_find_ld "$ROOT" || echo ld.lld)}"
T2_QEMU="${PIRC_THUMB2_QEMU:-$(pir_find_tool qemu-system-arm /opt/homebrew/bin/qemu-system-arm /usr/local/bin/qemu-system-arm || echo qemu-system-arm)}"
TMPD="$(mktemp -d "${TMPDIR:-/tmp}/pirc_emb_bench.XXXXXX")"
trap 'rm -rf "$TMPD"' EXIT

want_target() {
    [ "$TARGETS" = "all" ] && return 0
    case " $TARGETS " in
        *" $1 "*) return 0 ;;
        *) return 1 ;;
    esac
}

echo "=== Embedded Cycle-Time Benchmark Suite ==="
echo "  pirc: $("$PIRC" --version)"
echo ""

# Shared PIR microbenchmarks for Cortex-M0 and RISC-V targets
SHARED_PIR_TESTS=(
    "tests/interp_exec/03_loop_sum.pir"
    "tests/interp_exec/04_parallel_swap.pir"
    "tests/interp_exec/05_block_args_loop.pir"
    "tests/interp_exec/07_select_and_cmps.pir"
    "tests/interp_exec/08_switch_vm.pir"
    "tests/interp_exec/09_struct_byte_math.pir"
    "tests/interp_exec/10_mem2reg_candidates.pir"
    "tests/interp_exec/14_mul_wide_and_carry.pir"
    "tests/interp_exec/19_quicksort_in_place.pir"
    "tests/interp_exec/20_matmul_4x4_f32.pir"
    "tests/interp_exec/29_shifted_sub_sext_and_cond_store.pir"
)

cat > "$TMPD/bench_kernel_driver.c" <<'EOF'
#include <stdint.h>
extern int putchar(int c);
extern uint64_t bench_run(void);
int main(void) {
    static const char hex[] = "0123456789abcdef";
    uint64_t chk = bench_run();
    putchar('C'); putchar('H'); putchar('K'); putchar('=');
    putchar('0'); putchar('x');
    for (int i = 60; i >= 0; i -= 4) putchar(hex[(chk >> i) & 0xFu]);
    putchar('\n');
    return 0;
}
EOF

# ---------------------------------------------------------------------------
# Part 1: Intel 8051 (MCS-51 exact machine cycles)
# ---------------------------------------------------------------------------
if want_target i8051; then
SIM8051="$TMPD/i8051_as_sim"
cc -std=c99 -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
    "$ROOT/tests/i8051_exec/i8051_as_sim.c" -o "$SIM8051"

RT_8051_S="$TMPD/pir_rt_i8051.s"
SF_8051_S="$TMPD/pir_rt_i8051_sf.s"
"$PIRC" --target=i8051-unknown-elf "$OPT" -S "$ROOT/runtime/pir_rt_i8051.pir" -o "$RT_8051_S"
"$PIRC" --target=i8051-unknown-elf "$OPT" -S "$ROOT/runtime/pir_rt_xtensa_sf.pir" -o "$SF_8051_S"

SRET_STUB="$TMPD/call_main_sret.s"
cat > "$SRET_STUB" <<'EOF'
	.text
	.globl __pir_i8051_call_main
	.type __pir_i8051_call_main, @function
__pir_i8051_call_main:
	MOV A, 0x0C
	ADD A, #0xFC
	MOV 0x0C, A
	MOV R0, A
	MOV A, 0x0D
	ADDC A, #0xFF
	MOV 0x0D, A
	MOV R1, A
	MOV R2, #0
	MOV R3, #0
	LCALL main
	MOV DPL, 0x0C
	MOV DPH, 0x0D
	MOVX A, @DPTR
	MOV R0, A
	INC DPTR
	MOVX A, @DPTR
	MOV R1, A
	MOV A, 0x0C
	ADD A, #4
	MOV 0x0C, A
	MOV A, 0x0D
	ADDC A, #0
	MOV 0x0D, A
	RET
	.size __pir_i8051_call_main, .-__pir_i8051_call_main
EOF

is_sret_main() {
    if grep -qE '^[[:space:]]*\.proc[[:space:]]+.*@main[[:space:]]*\([^)]*\)[[:space:]]*:[[:space:]]*i32.*cc[[:space:]]+"c"' "$1"; then
        return 1
    elif grep -qE '^[[:space:]]*\.proc[[:space:]]+.*@main[[:space:]]*\([^)]*\)[[:space:]]*:[[:space:]]*i32' "$1"; then
        return 0
    else
        return 1
    fi
}

I8051_TESTS=(
    "tests/i8051_exec/01_i8051_comprehensive.pir"
    "tests/interp_exec/03_loop_sum.pir"
    "tests/interp_exec/04_parallel_swap.pir"
    "tests/interp_exec/05_block_args_loop.pir"
    "tests/interp_exec/07_select_and_cmps.pir"
    "tests/interp_exec/08_switch_vm.pir"
    "tests/interp_exec/09_struct_byte_math.pir"
    "tests/interp_exec/10_mem2reg_candidates.pir"
    "tests/interp_exec/14_mul_wide_and_carry.pir"
    "tests/interp_exec/19_quicksort_in_place.pir"
    "tests/interp_exec/20_matmul_4x4_f32.pir"
    "tests/interp_exec/29_shifted_sub_sext_and_cond_store.pir"
)

echo "--- Intel 8051 (i8051-unknown-elf, ${OPT}, exact MCS-51 machine cycles) ---"
printf "%-36s | %12s | %8s | %s\n" "Benchmark" "Cycles" "ASM ln" "Status"
echo "----------------------------------------------------------------------------"

i8051_total=0
for rel in "${I8051_TESTS[@]}"; do
    f="$ROOT/$rel"
    base="$(basename "$f" .pir)"
    asm="$TMPD/i8051_${base}.s"
    "$PIRC" --target=i8051-unknown-elf "$OPT" -S "$f" -o "$asm"
    asmln="$(wc -l < "$asm" | tr -d ' ')"

    set +e
    "$PIRC" --interp --target=i8051-unknown-elf -O0 "$f" >"$TMPD/ref.out" 2>/dev/null
    ref_rc=$?
    if is_sret_main "$f"; then
        "$SIM8051" --cycles --max-steps 80000000 "$ROOT/runtime/pir_rt_i8051.S" "$SRET_STUB" "$RT_8051_S" "$SF_8051_S" "$asm" \
            >"$TMPD/sim.out" 2>"$TMPD/sim.err"
    else
        "$SIM8051" --cycles --max-steps 80000000 "$ROOT/runtime/pir_rt_i8051.S" "$RT_8051_S" "$SF_8051_S" "$asm" \
            >"$TMPD/sim.out" 2>"$TMPD/sim.err"
    fi
    sim_rc=$?
    set -e

    cyc="$(awk -F= '/^CYCLES=/{print $2; exit}' "$TMPD/sim.err")"
    st="OK"
    if [ "$sim_rc" -ne "$ref_rc" ] || ! cmp -s "$TMPD/ref.out" "$TMPD/sim.out"; then
        st="FAIL (rc=$sim_rc vs $ref_rc)"
    fi
    printf "%-36s | %12s | %8s | %s\n" "$base" "${cyc:-ERR}" "$asmln" "$st"
    i8051_total=$((i8051_total + ${cyc:-0}))
done
echo "----------------------------------------------------------------------------"
printf "%-36s | %12d |\n\n" "TOTAL I8051 CYCLES" "$i8051_total"
fi

# ---------------------------------------------------------------------------
# Part 2: ARM Cortex-M4 (thumbv7em-none-eabihf, QEMU mps2-an386 -icount shift=0)
# ---------------------------------------------------------------------------
if want_target cm4; then
echo "--- ARM Cortex-M4 (thumbv7em-none-eabihf, -mcpu=cortex-m4, ${OPT}, QEMU mps2-an386) ---"

cat > "$TMPD/m4_harness.c" <<'EOF'
#include <stdint.h>
#include <stddef.h>

extern void __pir_t2_putc(int c);
extern int __real_main(int argc, char **argv);

static volatile uint32_t *const SYST_CSR = (volatile uint32_t *)0xE000E010u;
static volatile uint32_t *const SYST_RVR = (volatile uint32_t *)0xE000E014u;
static volatile uint32_t *const SYST_CVR = (volatile uint32_t *)0xE000E018u;

/* Minimal freestanding helpers needed by PIR tests on Cortex-M4 (no double VFP) */
extern uint8_t __heap_start[];
extern uint8_t __heap_end[];
static uintptr_t heap_cur = 0;

void *malloc(size_t n) {
    if (!heap_cur) heap_cur = ((uintptr_t)__heap_start + 7u) & ~(uintptr_t)7u;
    size_t an = (n + 7u) & ~(size_t)7u;
    if (heap_cur + an > (uintptr_t)__heap_end) return 0;
    void *p = (void *)heap_cur;
    heap_cur += an;
    return p;
}
void free(void *p) { (void)p; }
void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst; const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}
void *memset(void *dst, int v, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) d[i] = (uint8_t)v;
    return dst;
}
int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *pa = (const uint8_t *)a, *pb = (const uint8_t *)b;
    for (size_t i = 0; i < n; ++i) if (pa[i] != pb[i]) return (int)pa[i] - (int)pb[i];
    return 0;
}
size_t strlen(const char *s) {
    size_t n = 0; while (s[n]) n++; return n;
}
int putchar(int c) { (void)c; return c; }
int printf(const char *fmt, ...) { (void)fmt; return 0; }
int puts(const char *s) { (void)s; return 0; }

static void print_str(const char *s) { while (*s) __pir_t2_putc(*s++); }
static void print_u64(uint64_t v) {
    char buf[24]; int n = 0;
    if (!v) { __pir_t2_putc('0'); return; }
    while (v) {
        uint64_t q = 0, r = 0;
        for (int b = 63; b >= 0; --b) {
            r = (r << 1) | ((v >> b) & 1u);
            if (r >= 10u) { r -= 10u; q |= (UINT64_C(1) << b); }
        }
        buf[n++] = (char)('0' + r);
        v = q;
    }
    while (n > 0) __pir_t2_putc(buf[--n]);
}

#ifndef M4_REPS
#define M4_REPS 50
#endif

int __wrap_main(int argc, char **argv) {
    *SYST_RVR = 0x00FFFFFFu;
    *SYST_CVR = 0;
    *SYST_CSR = 5u;

    uint32_t s_prev = *SYST_CVR;
    uint64_t total_ticks = 0;
    int rc = 0;
    for (int rep = 0; rep < M4_REPS; ++rep) {
        heap_cur = 0;
        s_prev = *SYST_CVR;
        rc = __real_main(argc, argv);
        uint32_t s_now = *SYST_CVR;
        uint32_t dt = (s_prev >= s_now) ? (s_prev - s_now) : (0x01000000u + s_prev - s_now);
        total_ticks += dt;
    }
    /* At -icount shift=0, virtual clock = 1ns/insn, MPS2-AN386 SysTick = 25MHz (40ns/tick). */
    print_str("M4_CYCLES=");
    print_u64(total_ticks * 40u);
    __pir_t2_putc('\n');
    return rc;
}
EOF

"$T2_CC" --target=thumbv7em-none-eabihf -mcpu=cortex-m4 -mfpu=fpv4-sp-d16 -mfloat-abi=hard \
    -c "$ROOT/runtime/pir_rt_thumb2.S" -o "$TMPD/rt_s.o"

# Cortex-M4 bench_kernel runner for heavy M7 benchmarks (quicksort, switch_vm, wyhash, matmul)
cat > "$TMPD/m4_kernel_driver.c" <<'EOF'
#include <stdint.h>
#include <stddef.h>
extern void __pir_t2_putc(int c);
extern uint64_t bench_run(void);

static volatile uint32_t *const SYST_CSR = (volatile uint32_t *)0xE000E010u;
static volatile uint32_t *const SYST_RVR = (volatile uint32_t *)0xE000E014u;
static volatile uint32_t *const SYST_CVR = (volatile uint32_t *)0xE000E018u;

extern uint8_t __heap_start[];
extern uint8_t __heap_end[];
static uintptr_t heap_cur = 0;
void *malloc(size_t n) {
    if (!heap_cur) heap_cur = ((uintptr_t)__heap_start + 7u) & ~(uintptr_t)7u;
    size_t an = (n + 7u) & ~(size_t)7u;
    if (heap_cur + an > (uintptr_t)__heap_end) return 0;
    void *p = (void *)heap_cur; heap_cur += an; return p;
}
void free(void *p) { (void)p; }
void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst; const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}
void *memset(void *dst, int v, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) d[i] = (uint8_t)v;
    return dst;
}

static void print_str(const char *s) { while (*s) __pir_t2_putc(*s++); }
static void print_u64(uint64_t v) {
    char buf[24]; int n = 0;
    if (!v) { __pir_t2_putc('0'); return; }
    while (v) {
        uint64_t q = 0, r = 0;
        for (int b = 63; b >= 0; --b) {
            r = (r << 1) | ((v >> b) & 1u);
            if (r >= 10u) { r -= 10u; q |= (UINT64_C(1) << b); }
        }
        buf[n++] = (char)('0' + r);
        v = q;
    }
    while (n > 0) __pir_t2_putc(buf[--n]);
}
static void print_hex64(uint64_t v) {
    static const char hex[] = "0123456789abcdef";
    for (int i = 60; i >= 0; i -= 4) __pir_t2_putc(hex[(v >> i) & 0xFu]);
}

int main(void) {
    *SYST_RVR = 0x00FFFFFFu;
    *SYST_CVR = 0;
    *SYST_CSR = 5u;
    uint32_t s0 = *SYST_CVR;
    uint64_t chk = bench_run();
    uint32_t s1 = *SYST_CVR;
    uint32_t dt = (s0 >= s1) ? (s0 - s1) : (0x01000000u + s0 - s1);
    print_str("CHK=0x"); print_hex64(chk);
    print_str(" M4_CYCLES="); print_u64((uint64_t)dt * 40u);
    __pir_t2_putc('\n');
    return 0;
}
EOF

"$T2_CC" --target=thumbv7em-none-eabihf -mcpu=cortex-m4 -mfpu=fpv4-sp-d16 -mfloat-abi=hard \
    -ffreestanding -fno-builtin -O2 -DM4_REPS=100 -c "$TMPD/m4_harness.c" -o "$TMPD/m4_h.o"
"$T2_CC" --target=thumbv7em-none-eabihf -mcpu=cortex-m4 -mfpu=fpv4-sp-d16 -mfloat-abi=hard \
    -ffreestanding -fno-builtin -O2 -c "$TMPD/m4_kernel_driver.c" -o "$TMPD/m4_kd.o"

M4_PIR_TESTS=(
    "tests/interp_exec/03_loop_sum.pir"
    "tests/interp_exec/04_parallel_swap.pir"
    "tests/interp_exec/05_block_args_loop.pir"
    "tests/interp_exec/07_select_and_cmps.pir"
    "tests/interp_exec/08_switch_vm.pir"
    "tests/interp_exec/09_struct_byte_math.pir"
    "tests/interp_exec/10_mem2reg_candidates.pir"
    "tests/interp_exec/14_mul_wide_and_carry.pir"
    "tests/interp_exec/19_quicksort_in_place.pir"
    "tests/interp_exec/29_shifted_sub_sext_and_cond_store.pir"
)

printf "%-36s | %12s | %8s | %s\n" "Benchmark" "Sim Cycles" "ASM ln" "Status"
echo "----------------------------------------------------------------------------"

m4_total=0
for rel in "${M4_PIR_TESTS[@]}"; do
    f="$ROOT/$rel"
    base="$(basename "$f" .pir)"
    asm="$TMPD/m4_${base}.s"
    obj="$TMPD/m4_${base}.o"
    elf="$TMPD/m4_${base}.elf"
    "$PIRC" --target=thumbv7em-none-eabihf "$OPT" -S "$f" -o "$asm"
    asmln="$(wc -l < "$asm" | tr -d ' ')"
    "$T2_CC" --target=thumbv7em-none-eabihf -mcpu=cortex-m4 -mfpu=fpv4-sp-d16 -mfloat-abi=hard \
        -c "$asm" -o "$obj"
    "$T2_LD" -T "$ROOT/runtime/thumb2_mps2_an500.ld" --wrap=main \
        "$TMPD/rt_s.o" "$TMPD/m4_h.o" "$obj" -o "$elf"

    set +e
    "$PIRC" --interp --target=thumbv7em-none-eabihf -O0 "$f" >/dev/null 2>&1
    ref_rc=$?
    qout="$("$T2_QEMU" -M mps2-an386 -icount shift=0,align=off,sleep=off -nographic -monitor none -serial none \
        -semihosting-config enable=on,target=native -kernel "$elf" 2>&1)"
    qrc=$?
    set -e

    cyc="$(echo "$qout" | awk -F= '/M4_CYCLES=/{print $2; exit}')"
    st="OK"
    if [ "$qrc" -ne "$ref_rc" ] || [ -z "$cyc" ]; then
        st="FAIL (rc=$qrc vs $ref_rc)"
    fi
    printf "%-36s | %12s | %8s | %s\n" "${base} (x100)" "${cyc:-ERR}" "$asmln" "$st"
    m4_total=$((m4_total + ${cyc:-0}))
done

# Heavy integer benchmarks (02_quicksort, 03_wyhash_i128, 05_switch_vm) on Cortex-M4
for bk in 02_quicksort 03_wyhash_i128 05_switch_vm; do
    f="$ROOT/tests/benchmarks/${bk}/impl.pir"
    asm="$TMPD/m4_bk_${bk}.s"
    obj="$TMPD/m4_bk_${bk}.o"
    elf="$TMPD/m4_bk_${bk}.elf"
    "$PIRC" --target=thumbv7em-none-eabihf "$OPT" -S "$f" -o "$asm"
    asmln="$(wc -l < "$asm" | tr -d ' ')"
    "$T2_CC" --target=thumbv7em-none-eabihf -mcpu=cortex-m4 -mfpu=fpv4-sp-d16 -mfloat-abi=hard \
        -c "$asm" -o "$obj"
    "$T2_LD" -T "$ROOT/runtime/thumb2_mps2_an500.ld" \
        "$TMPD/rt_s.o" "$TMPD/m4_kd.o" "$obj" -o "$elf"

    set +e
    qout="$("$T2_QEMU" -M mps2-an386 -icount shift=0,align=off,sleep=off -nographic -monitor none -serial none \
        -semihosting-config enable=on,target=native -kernel "$elf" 2>&1)"
    qrc=$?
    set -e
    cyc="$(echo "$qout" | awk '{for(i=1;i<=NF;i++) if($i~/^M4_CYCLES=/){sub(/^M4_CYCLES=/,"",$i); print $i}}')"
    chk="$(echo "$qout" | awk '{for(i=1;i<=NF;i++) if($i~/^CHK=/){print $i}}')"
    st="OK ($chk)"
    if [ "$qrc" -ne 0 ] || [ -z "$cyc" ]; then
        st="FAIL (rc=$qrc)"
    fi
    printf "%-36s | %12s | %8s | %s\n" "bench_${bk}" "${cyc:-ERR}" "$asmln" "$st"
    m4_total=$((m4_total + ${cyc:-0}))
done

echo "----------------------------------------------------------------------------"
printf "%-36s | %12d |\n\n" "TOTAL M4 CYCLES" "$m4_total"
fi

# ---------------------------------------------------------------------------
# Part 3: ARM Cortex-M0 (thumbv6m-none-eabi, exact ARM DDI 0432C §3.3.1 cycles)
# ---------------------------------------------------------------------------
if want_target cm0; then
echo "--- ARM Cortex-M0 (thumbv6m-none-eabi, ${OPT}, cm0_cycle_sim DDI 0432C §3.3.1) ---"

SIM_CM0="$TMPD/cm0_cycle_sim"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
    "$ROOT/tests/benchmarks_embedded/cm0_cycle_sim.c" -o "$SIM_CM0"

"$T2_CC" --target=thumbv6m-none-eabi -mcpu=cortex-m0 -mthumb -mfloat-abi=soft \
    -c "$ROOT/runtime/pir_rt_thumb1.S" -o "$TMPD/cm0_rt_s.o"
"$T2_CC" --target=thumbv6m-none-eabi -mcpu=cortex-m0 -mthumb -mfloat-abi=soft \
    -ffreestanding -fno-builtin -O2 -c "$ROOT/runtime/pir_rt_thumb1.c" -o "$TMPD/cm0_rt_c.o"
"$T2_CC" --target=thumbv6m-none-eabi -mcpu=cortex-m0 -mthumb -mfloat-abi=soft \
    -ffreestanding -fno-builtin -O2 -c "$TMPD/bench_kernel_driver.c" -o "$TMPD/cm0_kd.o"

# Cortex-M0 benchmark linker script with 512 KiB SRAM (within cm0_cycle_sim's 4 MiB SRAM)
# so heavy benchmarks like bench_02_quicksort (64 KiB array) fit comfortably.
sed 's/LENGTH = 16K/LENGTH = 512K/; s/LENGTH = 256K/LENGTH = 512K/' \
    "$ROOT/runtime/cortex_m0.ld" > "$TMPD/cm0_bench.ld"

printf "%-36s | %12s | %12s | %5s | %7s | %s\n" "Benchmark" "Cycles" "Insns" "CPI" "ASM ln" "Status"
echo "----------------------------------------------------------------------------------------------"

cm0_total=0
for rel in "${SHARED_PIR_TESTS[@]}"; do
    f="$ROOT/$rel"
    base="$(basename "$f" .pir)"
    asm="$TMPD/cm0_${base}.s"
    obj="$TMPD/cm0_${base}.o"
    elf="$TMPD/cm0_${base}.elf"
    "$PIRC" --target=thumbv6m-none-eabi "$OPT" -S "$f" -o "$asm"
    asmln="$(wc -l < "$asm" | tr -d ' ')"
    "$T2_CC" --target=thumbv6m-none-eabi -mcpu=cortex-m0 -mthumb -mfloat-abi=soft \
        -c "$asm" -o "$obj"
    "$T2_LD" -T "$ROOT/runtime/cortex_m0.ld" "$TMPD/cm0_rt_s.o" "$obj" "$TMPD/cm0_rt_c.o" -o "$elf"

    set +e
    "$PIRC" --interp --target=thumbv6m-none-eabi -O0 "$f" >"$TMPD/ref.out" 2>/dev/null
    ref_rc=$?
    "$SIM_CM0" --cycles --max-steps 500000000 "$elf" >"$TMPD/sim.out" 2>"$TMPD/sim.err"
    sim_rc=$?
    set -e

    cyc="$(awk '{for(i=1;i<=NF;i++) if($i~/^CYCLES=/){sub(/^CYCLES=/,"",$i); print $i; exit}}' "$TMPD/sim.err")"
    ins="$(awk '{for(i=1;i<=NF;i++) if($i~/^INSNS=/){sub(/^INSNS=/,"",$i); print $i; exit}}' "$TMPD/sim.err")"
    cpi="$(awk '{for(i=1;i<=NF;i++) if($i~/^CPI=/){sub(/^CPI=/,"",$i); print $i; exit}}' "$TMPD/sim.err")"
    st="OK"
    if [ "$sim_rc" -ne "$ref_rc" ] || ! cmp -s "$TMPD/ref.out" "$TMPD/sim.out" || [ -z "$cyc" ]; then
        st="FAIL (rc=$sim_rc vs $ref_rc)"
    fi
    printf "%-36s | %12s | %12s | %5s | %7s | %s\n" "$base" "${cyc:-ERR}" "${ins:-ERR}" "${cpi:-ERR}" "$asmln" "$st"
    cm0_total=$((cm0_total + ${cyc:-0}))
done

for bk in 02_quicksort 03_wyhash_i128 05_switch_vm; do
    f="$ROOT/tests/benchmarks/${bk}/impl.pir"
    asm="$TMPD/cm0_bk_${bk}.s"
    obj="$TMPD/cm0_bk_${bk}.o"
    elf="$TMPD/cm0_bk_${bk}.elf"
    "$PIRC" --target=thumbv6m-none-eabi "$OPT" -S "$f" -o "$asm"
    asmln="$(wc -l < "$asm" | tr -d ' ')"
    "$T2_CC" --target=thumbv6m-none-eabi -mcpu=cortex-m0 -mthumb -mfloat-abi=soft \
        -c "$asm" -o "$obj"
    "$T2_LD" -T "$TMPD/cm0_bench.ld" "$TMPD/cm0_rt_s.o" "$TMPD/cm0_kd.o" "$obj" "$TMPD/cm0_rt_c.o" -o "$elf"

    set +e
    "$SIM_CM0" --cycles --max-steps 0 "$elf" >"$TMPD/sim.out" 2>"$TMPD/sim.err"
    sim_rc=$?
    set -e

    cyc="$(awk '{for(i=1;i<=NF;i++) if($i~/^CYCLES=/){sub(/^CYCLES=/,"",$i); print $i; exit}}' "$TMPD/sim.err")"
    ins="$(awk '{for(i=1;i<=NF;i++) if($i~/^INSNS=/){sub(/^INSNS=/,"",$i); print $i; exit}}' "$TMPD/sim.err")"
    cpi="$(awk '{for(i=1;i<=NF;i++) if($i~/^CPI=/){sub(/^CPI=/,"",$i); print $i; exit}}' "$TMPD/sim.err")"
    chk="$(tr -d '\r\n' < "$TMPD/sim.out")"
    st="OK ($chk)"
    if [ "$sim_rc" -ne 0 ] || [ -z "$cyc" ] || [ -z "$chk" ]; then
        st="FAIL (rc=$sim_rc)"
    fi
    printf "%-36s | %12s | %12s | %5s | %7s | %s\n" "bench_${bk}" "${cyc:-ERR}" "${ins:-ERR}" "${cpi:-ERR}" "$asmln" "$st"
    cm0_total=$((cm0_total + ${cyc:-0}))
done
echo "----------------------------------------------------------------------------------------------"
printf "%-36s | %12d |\n\n" "TOTAL CM0 CYCLES" "$cm0_total"
fi

# ---------------------------------------------------------------------------
# Parts 4-6: RISC-V 5-Stage In-Order Simulator (RV32EC, RV32IMAFD, RV64IMAFD)
# ---------------------------------------------------------------------------
if want_target rv32ec || want_target rv32 || want_target rv64; then
    SIM_RV="$TMPD/rv_cycle_sim"
    cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
        "$ROOT/tests/benchmarks_embedded/rv_cycle_sim.c" -o "$SIM_RV"
fi

run_rv_bench_suite() {
    local label="$1"
    local arch_flag="$2"
    local pirc_target="$3"
    local cc_target="$4"
    local march="$5"
    local mabi="$6"
    local cc_extra="$7"
    local as_extra="$8"
    local ld_emul="$9"
    local ld_script="${10}"
    local rt_s="${11}"
    local rt_c="${12}"
    local total_label="${13}"
    shift 13
    local heavy_benches=("$@")

    echo "--- ${label} (${pirc_target}, ${OPT}, rv_cycle_sim 5-stage in-order) ---"

    local tag="${arch_flag}"
    # shellcheck disable=SC2086
    "$T2_CC" --target="$cc_target" -march="$march" -mabi="$mabi" $as_extra \
        -c "$ROOT/$rt_s" -o "$TMPD/${tag}_rt_s.o"
    # shellcheck disable=SC2086
    "$T2_CC" --target="$cc_target" -march="$march" -mabi="$mabi" $cc_extra \
        -ffreestanding -O2 -c "$ROOT/$rt_c" -o "$TMPD/${tag}_rt_c.o"
    # shellcheck disable=SC2086
    "$T2_CC" --target="$cc_target" -march="$march" -mabi="$mabi" $cc_extra \
        -ffreestanding -O2 -c "$TMPD/bench_kernel_driver.c" -o "$TMPD/${tag}_kd.o"

    printf "%-36s | %12s | %12s | %5s | %7s | %s\n" "Benchmark" "Cycles" "Insns" "IPC" "ASM ln" "Status"
    echo "----------------------------------------------------------------------------------------------"

    local rv_total=0
    for rel in "${SHARED_PIR_TESTS[@]}"; do
        local f="$ROOT/$rel"
        local base
        base="$(basename "$f" .pir)"
        local asm="$TMPD/${tag}_${base}.s"
        local obj="$TMPD/${tag}_${base}.o"
        local elf="$TMPD/${tag}_${base}.elf"
        "$PIRC" --target="$pirc_target" "$OPT" -S "$f" -o "$asm"
        local asmln
        asmln="$(wc -l < "$asm" | tr -d ' ')"
        # shellcheck disable=SC2086
        "$T2_CC" --target="$cc_target" -march="$march" -mabi="$mabi" $as_extra -c "$asm" -o "$obj"
        "$T2_LD" -m "$ld_emul" -T "$ROOT/$ld_script" \
            "$TMPD/${tag}_rt_s.o" "$TMPD/${tag}_rt_c.o" "$obj" -o "$elf"

        set +e
        "$PIRC" --interp --target="$pirc_target" -O0 "$f" >"$TMPD/ref.out" 2>/dev/null
        local ref_rc=$?
        "$SIM_RV" --cycles --arch="$arch_flag" --max-steps 500000000 "$elf" >"$TMPD/sim.out" 2>"$TMPD/sim.err"
        local sim_rc=$?
        set -e

        local cyc ins ipc st
        cyc="$(awk '{for(i=1;i<=NF;i++) if($i~/^CYCLES=/){sub(/^CYCLES=/,"",$i); print $i; exit}}' "$TMPD/sim.err")"
        ins="$(awk '{for(i=1;i<=NF;i++) if($i~/^INSNS=/){sub(/^INSNS=/,"",$i); print $i; exit}}' "$TMPD/sim.err")"
        ipc="$(awk '{for(i=1;i<=NF;i++) if($i~/^IPC=/){sub(/^IPC=/,"",$i); print $i; exit}}' "$TMPD/sim.err")"
        st="OK"
        if [ "$sim_rc" -ne "$ref_rc" ] || ! cmp -s "$TMPD/ref.out" "$TMPD/sim.out" || [ -z "$cyc" ]; then
            st="FAIL (rc=$sim_rc vs $ref_rc)"
        fi
        printf "%-36s | %12s | %12s | %5s | %7s | %s\n" "$base" "${cyc:-ERR}" "${ins:-ERR}" "${ipc:-ERR}" "$asmln" "$st"
        rv_total=$((rv_total + ${cyc:-0}))
    done

    for bk in "${heavy_benches[@]}"; do
        local f="$ROOT/tests/benchmarks/${bk}/impl.pir"
        local asm="$TMPD/${tag}_bk_${bk}.s"
        local obj="$TMPD/${tag}_bk_${bk}.o"
        local elf="$TMPD/${tag}_bk_${bk}.elf"
        "$PIRC" --target="$pirc_target" "$OPT" -S "$f" -o "$asm"
        local asmln
        asmln="$(wc -l < "$asm" | tr -d ' ')"
        # shellcheck disable=SC2086
        "$T2_CC" --target="$cc_target" -march="$march" -mabi="$mabi" $as_extra -c "$asm" -o "$obj"
        "$T2_LD" -m "$ld_emul" -T "$ROOT/$ld_script" \
            "$TMPD/${tag}_rt_s.o" "$TMPD/${tag}_rt_c.o" "$TMPD/${tag}_kd.o" "$obj" -o "$elf"

        set +e
        "$SIM_RV" --cycles --arch="$arch_flag" --max-steps 0 "$elf" >"$TMPD/sim.out" 2>"$TMPD/sim.err"
        local sim_rc=$?
        set -e

        local cyc ins ipc chk st
        cyc="$(awk '{for(i=1;i<=NF;i++) if($i~/^CYCLES=/){sub(/^CYCLES=/,"",$i); print $i; exit}}' "$TMPD/sim.err")"
        ins="$(awk '{for(i=1;i<=NF;i++) if($i~/^INSNS=/){sub(/^INSNS=/,"",$i); print $i; exit}}' "$TMPD/sim.err")"
        ipc="$(awk '{for(i=1;i<=NF;i++) if($i~/^IPC=/){sub(/^IPC=/,"",$i); print $i; exit}}' "$TMPD/sim.err")"
        chk="$(tr -d '\r\n' < "$TMPD/sim.out")"
        st="OK ($chk)"
        if [ "$sim_rc" -ne 0 ] || [ -z "$cyc" ] || [ -z "$chk" ]; then
            st="FAIL (rc=$sim_rc)"
        fi
        printf "%-36s | %12s | %12s | %5s | %7s | %s\n" "bench_${bk}" "${cyc:-ERR}" "${ins:-ERR}" "${ipc:-ERR}" "$asmln" "$st"
        rv_total=$((rv_total + ${cyc:-0}))
    done

    echo "----------------------------------------------------------------------------------------------"
    printf "%-36s | %12d |\n\n" "$total_label" "$rv_total"
}

if want_target rv32ec; then
    run_rv_bench_suite \
        "RISC-V RV32EC" "rv32ec" "riscv32ec-unknown-elf" "riscv32-unknown-elf" \
        "rv32ec" "ilp32e" "-mno-relax" "-mno-relax" "elf32lriscv" "runtime/rv32_virt.ld" \
        "runtime/pir_rt_rv32ec.S" "runtime/pir_rt_rv32ec.c" "TOTAL RV32EC CYCLES" \
        02_quicksort 03_wyhash_i128 05_switch_vm
fi

if want_target rv32; then
    run_rv_bench_suite \
        "RISC-V RV32IMAFD" "rv32" "riscv32-unknown-elf" "riscv32-unknown-elf" \
        "rv32imafd" "ilp32d" "" "" "elf32lriscv" "runtime/rv32_virt.ld" \
        "runtime/pir_rt_rv32.S" "runtime/pir_rt_rv32.c" "TOTAL RV32 CYCLES" \
        01_matmul 02_quicksort 03_wyhash_i128 05_switch_vm
fi

if want_target rv64; then
    run_rv_bench_suite \
        "RISC-V RV64IMAFD" "rv64" "riscv64-unknown-elf" "riscv64-unknown-elf" \
        "rv64imafd" "lp64d" "-mcmodel=medany" "" "elf64lriscv" "runtime/rv64_virt.ld" \
        "runtime/pir_rt_rv64.S" "runtime/pir_rt_rv64.c" "TOTAL RV64 CYCLES" \
        01_matmul 02_quicksort 03_wyhash_i128 05_switch_vm
fi
