/*
 * TI MSP430 EABI soft-float & multiply wrappers forwarding __mspabi_*
 * to pir_rt_msp430.c's identical IEEE-754 soft-float helpers so pirc and clang
 * share the exact same soft-float library on MSP430.
 */
#include <stdint.h>

extern uint32_t __addsf3(uint32_t a, uint32_t b);
extern uint32_t __subsf3(uint32_t a, uint32_t b);
extern uint32_t __mulsf3(uint32_t a, uint32_t b);
extern uint32_t __divsf3(uint32_t a, uint32_t b);
extern uint32_t __floatsisf(int32_t v);
extern uint32_t __floatunsisf(uint32_t v);
extern int32_t  __fixsfsi(uint32_t a);
extern uint32_t __fixunssfsi(uint32_t a);
extern int8_t   __pir_fcmp_sf(uint32_t a, uint32_t b);
extern uint32_t __mspabi_divlu(uint32_t a, uint32_t b);
extern uint32_t __mspabi_remlu(uint32_t a, uint32_t b);

uint32_t __mspabi_divul(uint32_t a, uint32_t b) { return __mspabi_divlu(a, b); }
uint32_t __mspabi_remul(uint32_t a, uint32_t b) { return __mspabi_remlu(a, b); }

uint32_t __mspabi_addf(uint32_t a, uint32_t b)  { return __addsf3(a, b); }
uint32_t __mspabi_subf(uint32_t a, uint32_t b)  { return __subsf3(a, b); }
uint32_t __mspabi_mpyf(uint32_t a, uint32_t b)  { return __mulsf3(a, b); }
uint32_t __mspabi_divf(uint32_t a, uint32_t b)  { return __divsf3(a, b); }
uint32_t __mspabi_fltif(int16_t v)              { return __floatsisf((int32_t)v); }
uint32_t __mspabi_fltuf(uint16_t v)             { return __floatunsisf((uint32_t)v); }
uint32_t __mspabi_fltlif(int32_t v)             { return __floatsisf(v); }
uint32_t __mspabi_fltulf(uint32_t v)            { return __floatunsisf(v); }
int16_t  __mspabi_fixfi(uint32_t a)             { return (int16_t)__fixsfsi(a); }
uint16_t __mspabi_fixfu(uint32_t a)             { return (uint16_t)__fixunssfsi(a); }
int32_t  __mspabi_fixfli(uint32_t a)            { return __fixsfsi(a); }
uint32_t __mspabi_fixful(uint32_t a)            { return __fixunssfsi(a); }
int16_t  __mspabi_cmpf(uint32_t a, uint32_t b) {
    int8_t c = __pir_fcmp_sf(a, b);
    return (c == 2) ? 1 : (int16_t)c;
}
