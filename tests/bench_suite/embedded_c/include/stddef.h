#ifndef _EMB_STDDEF_H
#define _EMB_STDDEF_H

#if defined(__AVR__) || defined(__MSP430__)
typedef unsigned int size_t;
typedef int          ptrdiff_t;
#elif defined(__LP64__) || (defined(__riscv) && __riscv_xlen == 64)
typedef unsigned long size_t;
typedef long          ptrdiff_t;
#else
typedef unsigned int size_t;
typedef int          ptrdiff_t;
#endif

#ifndef NULL
#define NULL ((void *)0)
#endif

#ifndef offsetof
#define offsetof(type, member) ((size_t)&(((type *)0)->member))
#endif

#endif /* _EMB_STDDEF_H */
