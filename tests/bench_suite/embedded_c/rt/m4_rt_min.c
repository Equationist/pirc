/*
 * Minimal freestanding runtime for ARM Cortex-M4F (FPv4-SP single-precision only).
 */
#include <stdint.h>
#include <stddef.h>

extern void __pir_t2_putc(int c);

int putchar(int c) {
    __pir_t2_putc(c);
    return c;
}

void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d < s) {
        for (size_t i = 0; i < n; ++i) d[i] = s[i];
    } else if (d > s) {
        for (size_t i = n; i > 0; --i) d[i - 1] = s[i - 1];
    }
    return dst;
}

void *memset(void *dst, int v, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) d[i] = (uint8_t)v;
    return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (size_t i = 0; i < n; ++i) {
        if (pa[i] != pb[i]) return (int)pa[i] - (int)pb[i];
    }
    return 0;
}

size_t strlen(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

void __aeabi_memcpy(void *d, const void *s, size_t n)  { (void)memcpy(d, s, n); }
void __aeabi_memcpy4(void *d, const void *s, size_t n) { (void)memcpy(d, s, n); }
void __aeabi_memcpy8(void *d, const void *s, size_t n) { (void)memcpy(d, s, n); }
void __aeabi_memmove(void *d, const void *s, size_t n) { (void)memmove(d, s, n); }
void __aeabi_memset(void *d, size_t n, int c)          { (void)memset(d, c, n); }
void __aeabi_memset4(void *d, size_t n, int c)         { (void)memset(d, c, n); }
void __aeabi_memclr(void *d, size_t n)                 { (void)memset(d, 0, n); }
void __aeabi_memclr4(void *d, size_t n)                { (void)memset(d, 0, n); }
void __aeabi_memclr8(void *d, size_t n)                { (void)memset(d, 0, n); }
