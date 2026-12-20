#ifndef _EMB_STDINT_H
#define _EMB_STDINT_H

typedef signed char        int8_t;
typedef unsigned char      uint8_t;
typedef short              int16_t;
typedef unsigned short     uint16_t;

#if defined(__AVR__) || defined(__MSP430__)
typedef long               int32_t;
typedef unsigned long      uint32_t;
typedef int16_t            intptr_t;
typedef uint16_t           uintptr_t;
#elif defined(__LP64__) || (defined(__riscv) && __riscv_xlen == 64)
typedef int                int32_t;
typedef unsigned int       uint32_t;
typedef long               intptr_t;
typedef unsigned long      uintptr_t;
#else
typedef int                int32_t;
typedef unsigned int       uint32_t;
typedef int32_t            intptr_t;
typedef uint32_t           uintptr_t;
#endif

typedef long long          int64_t;
typedef unsigned long long uint64_t;

typedef int8_t             int_least8_t;
typedef uint8_t            uint_least8_t;
typedef int16_t            int_least16_t;
typedef uint16_t           uint_least16_t;
typedef int32_t            int_least32_t;
typedef uint32_t           uint_least32_t;
typedef int64_t            int_least64_t;
typedef uint64_t           uint_least64_t;

typedef int8_t             int_fast8_t;
typedef uint8_t            uint_fast8_t;
typedef int16_t            int_fast16_t;
typedef uint16_t           uint_fast16_t;
typedef int32_t            int_fast32_t;
typedef uint32_t           uint_fast32_t;
typedef int64_t            int_fast64_t;
typedef uint64_t           uint_fast64_t;

#define INT8_MIN   (-128)
#define INT8_MAX   127
#define UINT8_MAX  255U
#define INT16_MIN  (-32768)
#define INT16_MAX  32767
#define UINT16_MAX 65535U
#define INT32_MIN  (-2147483647L - 1L)
#define INT32_MAX  2147483647L
#define UINT32_MAX 4294967295UL
#define INT64_MIN  (-9223372036854775807LL - 1LL)
#define INT64_MAX  9223372036854775807LL
#define UINT64_MAX 18446744073709551615ULL
#define SIZE_MAX   UINT32_MAX

#define INT32_C(x)  ((int32_t)(x##L))
#define UINT32_C(x) ((uint32_t)(x##UL))
#define INT64_C(x)  ((int64_t)(x##LL))
#define UINT64_C(x) ((uint64_t)(x##ULL))

#endif /* _EMB_STDINT_H */
