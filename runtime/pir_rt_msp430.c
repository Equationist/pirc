/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Freestanding C99 runtime for bare-metal TI MSP430 (16-bit Von Neumann).
 */

#include <stdint.h>

extern void __pir_msp430_exit(int16_t code) __attribute__((noreturn));
extern void __pir_msp430_putc(int16_t ch);

static inline uint16_t pir_msp430_irq_save(void) {
    uint16_t sr;
    __asm__ volatile("mov r2, %0\n\tdint\n\tnop" : "=r"(sr) :: "memory");
    return sr;
}

static inline void pir_msp430_irq_restore(uint16_t sr) {
    __asm__ volatile("mov %0, r2\n\tnop" :: "r"(sr) : "memory");
}

#define PIR_RT_PUTC(ch)         __pir_msp430_putc((int16_t)(ch))
#define PIR_RT_EXIT(code)       __pir_msp430_exit((int16_t)(code))
#define PIR_RT_LONGJMP_VAL_T    int16_t
#define PIR_RT_INT_IS_I32       1
#define PIR_RT_EXC_JB_BYTES     32u
#define PIR_RT_HEAP_ALIGN       2u
#define PIR_RT_HEAP_HDR_SZ      2u
#define PIR_RT_NEED_HI3         1
#define PIR_RT_NEED_SI3         1
#define PIR_RT_NEED_DI3         1
#define PIR_RT_NEED_MUL32_64    1
#define PIR_RT_MUL32(a, b)      __mulsi3((a), (b))
#define PIR_RT_MUL64(a, b)      __muldi3((a), (b))
#define PIR_RT_NEED_SOFTFP      1
#define PIR_RT_SOFT_FLOAT       1
#define PIR_RT_NEED_ATOMIC4     1
#define PIR_RT_NEED_ATOMIC8     1
#define PIR_RT_ATOMIC_LOCK(p)   (void)(p); uint16_t pir_sr_ = pir_msp430_irq_save()
#define PIR_RT_ATOMIC_UNLOCK()  pir_msp430_irq_restore(pir_sr_)

#include "pir_rt_bare_common.h"

/* TI MSP430 ABI runtime aliases used by clang --target=msp430-unknown-elf */
uint32_t __mspabi_mpyl(uint32_t a, uint32_t b);
int16_t  __mspabi_divi(int16_t a, int16_t b);
uint16_t __mspabi_divu(uint16_t a, uint16_t b);
int16_t  __mspabi_remi(int16_t a, int16_t b);
uint16_t __mspabi_remu(uint16_t a, uint16_t b);
int32_t  __mspabi_divli(int32_t a, int32_t b);
uint32_t __mspabi_divlu(uint32_t a, uint32_t b);
int32_t  __mspabi_remli(int32_t a, int32_t b);
uint32_t __mspabi_remlu(uint32_t a, uint32_t b);
uint16_t __mspabi_slli(uint16_t x, uint16_t n);
uint16_t __mspabi_srli(uint16_t x, uint16_t n);
int16_t  __mspabi_srai(int16_t x, uint16_t n);
uint32_t __mspabi_slll(uint32_t x, uint16_t n);
uint32_t __mspabi_srll(uint32_t x, uint16_t n);
int32_t  __mspabi_sral(int32_t x, uint16_t n);
uint64_t __mspabi_sllll(uint64_t x, uint16_t n);
uint64_t __mspabi_srlll(uint64_t x, uint16_t n);
int64_t  __mspabi_srall(int64_t x, uint16_t n);

uint32_t __mspabi_mpyl(uint32_t a, uint32_t b)  { return __mulsi3(a, b); }
int16_t  __mspabi_divi(int16_t a, int16_t b)    { return __divhi3(a, b); }
uint16_t __mspabi_divu(uint16_t a, uint16_t b)  { return __udivhi3(a, b); }
int16_t  __mspabi_remi(int16_t a, int16_t b)    { return __modhi3(a, b); }
uint16_t __mspabi_remu(uint16_t a, uint16_t b)  { return __umodhi3(a, b); }
int32_t  __mspabi_divli(int32_t a, int32_t b)   { return __divsi3(a, b); }
uint32_t __mspabi_divlu(uint32_t a, uint32_t b) { return __udivsi3(a, b); }
int32_t  __mspabi_remli(int32_t a, int32_t b)   { return __modsi3(a, b); }
uint32_t __mspabi_remlu(uint32_t a, uint32_t b) { return __umodsi3(a, b); }
uint16_t __mspabi_slli(uint16_t x, uint16_t n)  { while (n--) x = (uint16_t)(x << 1u); return x; }
uint16_t __mspabi_srli(uint16_t x, uint16_t n)  { while (n--) x = (uint16_t)(x >> 1u); return x; }
int16_t  __mspabi_srai(int16_t x, uint16_t n)   { while (n--) x = (int16_t)(x >> 1); return x; }
uint32_t __mspabi_slll(uint32_t x, uint16_t n)  { while (n--) x <<= 1u; return x; }
uint32_t __mspabi_srll(uint32_t x, uint16_t n)  { while (n--) x >>= 1u; return x; }
int32_t  __mspabi_sral(int32_t x, uint16_t n)   { while (n--) x >>= 1; return x; }
uint64_t __mspabi_sllll(uint64_t x, uint16_t n) { while (n--) x <<= 1u; return x; }
uint64_t __mspabi_srlll(uint64_t x, uint16_t n) { while (n--) x >>= 1u; return x; }
int64_t  __mspabi_srall(int64_t x, uint16_t n)  { while (n--) x >>= 1; return x; }
