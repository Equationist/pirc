#ifndef _SLIMCC_PLAT_MACOS_STDLIB_H
#define _SLIMCC_PLAT_MACOS_STDLIB_H

#include_next <stdlib.h>

#ifndef alloca
#define alloca(sz) __builtin_alloca(sz)
#endif

/*
 * Ensure 0-length realloc frees any non-null pointer and returns NULL
 * (rather than returning a non-null 0-byte allocation as Darwin libc does).
 *
 * NOTE: Do NOT define a function-like `#define realloc(p, sz)` macro here,
 * because that breaks struct member allocator hooks like `alloc.realloc(...)`
 * (e.g. yyjson). Instead, slimcc-pir's funcall() redirects direct calls to
 * global extern `realloc` to `__slimcc_realloc` when this helper is in scope.
 */
static __inline__ void *__slimcc_realloc(void *__p, size_t __sz) {
  if (__sz == 0) {
    free(__p);
    return (void *)0;
  }
  return realloc(__p, __sz);
}

#endif
