#ifndef _SLIMCC_PLAT_MACOS_SYS_TYPES_FD_DEF_H
#define _SLIMCC_PLAT_MACOS_SYS_TYPES_FD_DEF_H

#include_next <sys/_types/_fd_def.h>

#ifdef __DARWIN_FD_ZERO
static __inline void __slimcc_darwin_fd_zero(void *__p, __darwin_size_t __n) {
  unsigned char *__b = (unsigned char *)__p;
  for (__darwin_size_t __i = 0; __i < __n; __i++)
    __b[__i] = 0;
}
# undef __DARWIN_FD_ZERO
# define __DARWIN_FD_ZERO(p) __slimcc_darwin_fd_zero((p), sizeof(*(p)))
#endif

#endif
