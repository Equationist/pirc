#ifndef _SLIMCC_PLAT_MACOS_LIBKERN_MACHINE_OSBYTEORDER_H
#define _SLIMCC_PLAT_MACOS_LIBKERN_MACHINE_OSBYTEORDER_H

/*
 * Match libkern/_OSByteOrder.h:
 * - On arm64, fake __GNUC__ so <libkern/machine/OSByteOrder.h> delegates to
 *   <libkern/arm/OSByteOrder.h> instead of redefining _OSSwapInt16/32/64.
 * - On x86_64 (where !__GNUC__ is kept to avoid i386 inline asm), Apple's
 *   <libkern/_OSByteOrder.h> and <libkern/machine/OSByteOrder.h> both define
 *   _OSSwapInt16/32/64 in their !__GNUC__ branches; rename the duplicate static
 *   helpers if _OS__OSBYTEORDER_H was already included.
 */
#if (defined(__arm__) || defined(__arm64__)) && !defined(__GNUC__)
# define __GNUC__ 4
# define __GNUC_MINOR__ 2
# define __SLIMCC_FAKE_GNUC_MACH_OSBYTEORDER__
#elif (defined(__i386__) || defined(__x86_64__)) && !defined(__GNUC__) && defined(_OS__OSBYTEORDER_H)
# define _OSSwapInt16 __slimcc_mach_OSSwapInt16
# define _OSSwapInt32 __slimcc_mach_OSSwapInt32
# define _OSSwapInt64 __slimcc_mach_OSSwapInt64
# define __SLIMCC_RENAME_MACH_OSBYTEORDER__
#endif

#include_next <libkern/machine/OSByteOrder.h>

#ifdef __SLIMCC_FAKE_GNUC_MACH_OSBYTEORDER__
# undef __SLIMCC_FAKE_GNUC_MACH_OSBYTEORDER__
# undef __GNUC__
# undef __GNUC_MINOR__
#endif

#ifdef __SLIMCC_RENAME_MACH_OSBYTEORDER__
# undef __SLIMCC_RENAME_MACH_OSBYTEORDER__
# undef _OSSwapInt16
# undef _OSSwapInt32
# undef _OSSwapInt64
#endif

#endif
