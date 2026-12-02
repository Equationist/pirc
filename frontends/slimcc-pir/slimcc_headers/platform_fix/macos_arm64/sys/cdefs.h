#ifndef _SLIMCC_PLAT_MACOS_SYS_CDEFS_H
#define _SLIMCC_PLAT_MACOS_SYS_CDEFS_H

#if !defined(__GNUC__)
# define __GNUC__ 4
# define __GNUC_MINOR__ 2
# define __SLIMCC_FAKE_GNUC_SYS_CDEFS__
#endif

#include_next <sys/cdefs.h>

#ifdef __SLIMCC_FAKE_GNUC_SYS_CDEFS__
# undef __SLIMCC_FAKE_GNUC_SYS_CDEFS__
# undef __GNUC__
# undef __GNUC_MINOR__
#endif

/*
 * Apple's <sys/cdefs.h> defines __header_inline as
 * `extern __inline __attribute__((__gnu_inline__))` when __GNUC__ is set.
 * Because slimcc-pir does not force-inline in the frontend, that would turn
 * macOS SDK helpers (such as __sigbits in <signal.h>) into external references
 * that fail to link. Fall back to `static __inline`, matching Apple's own
 * non-GNU fallback branch.
 */
#ifdef __header_inline
# undef __header_inline
# define __header_inline static __inline
#endif
#ifdef __header_always_inline
# undef __header_always_inline
# define __header_always_inline static __inline
#endif

#endif
