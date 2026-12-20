#ifndef _EMB_STDLIB_H
#define _EMB_STDLIB_H
#include <stddef.h>
static inline int abs(int x) { return x < 0 ? -x : x; }
#endif
