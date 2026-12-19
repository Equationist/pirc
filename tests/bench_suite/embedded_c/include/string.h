#ifndef _EMB_STRING_H
#define _EMB_STRING_H
#include <stddef.h>
void *memcpy(void *dst, const void *src, size_t n);
void *memmove(void *dst, const void *src, size_t n);
void *memset(void *dst, int v, size_t n);
int   memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
#endif
