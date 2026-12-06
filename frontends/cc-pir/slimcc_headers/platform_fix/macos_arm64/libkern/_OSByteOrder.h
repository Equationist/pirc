#ifndef _SLIMCC_PLAT_MACOS_LIBKERN_OSBYTEORDER_H
#define _SLIMCC_PLAT_MACOS_LIBKERN_OSBYTEORDER_H

/*
 * On arm64, Apple's <libkern/_OSByteOrder.h> omits _OSSwapInt16/32/64 in its
 * `!__GNUC__` branch (defining them only for i386/x86_64), while its `__GNUC__`
 * arm64 header (<libkern/arm/_OSByteOrder.h>) uses portable pure C when
 * `__llvm__` is unset. On x86_64, keep `!__GNUC__` so Apple's pure-C fallback
 * is selected instead of <libkern/i386/_OSByteOrder.h> inline assembly.
 */
#if (defined(__arm__) || defined(__arm64__)) && !defined(__GNUC__)
# define __GNUC__ 4
# define __GNUC_MINOR__ 2
# define __SLIMCC_FAKE_GNUC_OSBYTEORDER__
#endif

#include_next <libkern/_OSByteOrder.h>

#ifdef __SLIMCC_FAKE_GNUC_OSBYTEORDER__
# undef __SLIMCC_FAKE_GNUC_OSBYTEORDER__
# undef __GNUC__
# undef __GNUC_MINOR__
#endif

#endif
