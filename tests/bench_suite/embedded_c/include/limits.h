#ifndef _EMB_LIMITS_H
#define _EMB_LIMITS_H
#define CHAR_BIT   8
#define SCHAR_MIN  (-128)
#define SCHAR_MAX  127
#define UCHAR_MAX  255
#define SHRT_MIN   (-32768)
#define SHRT_MAX   32767
#define USHRT_MAX  65535U
#if defined(__AVR__) || defined(__MSP430__)
#define INT_MIN    (-32767 - 1)
#define INT_MAX    32767
#define UINT_MAX   65535U
#else
#define INT_MIN    (-2147483647 - 1)
#define INT_MAX    2147483647
#define UINT_MAX   4294967295U
#endif
#define LONG_MIN   (-2147483647L - 1L)
#define LONG_MAX   2147483647L
#define ULONG_MAX  4294967295UL
#endif
