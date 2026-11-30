/*
 * C11/C17 §7.22.3.5: realloc() allocation, growth, shrink, and 0-length
 * semantics. Verifies that realloc(p, 0) frees p and returns NULL, and
 * realloc(NULL, 0) returns NULL (rather than returning a non-null 0-byte
 * allocation as permitted by C17 DR 400 / Darwin libc).
 */
#include "c17_test.h"
#include <stdlib.h>
#include <string.h>

int main(void) {
    C17_BEGIN("c722_realloc_zero", "realloc growth, shrink, NULL ptr, and 0-length returning NULL");

    /* realloc(NULL, N) behaves like malloc(N) */
    unsigned char *p = (unsigned char *)realloc(NULL, 16);
    C17_CHECK(p != NULL);
    for (int i = 0; i < 16; i++) {
        p[i] = (unsigned char)(i * 3 + 1);
    }

    /* Grow allocation and verify original bytes preserved */
    unsigned char *p2 = (unsigned char *)realloc(p, 64);
    C17_CHECK(p2 != NULL);
    for (int i = 0; i < 16; i++) {
        C17_CHECK_EQ(p2[i], (unsigned char)(i * 3 + 1));
    }
    for (int i = 16; i < 64; i++) {
        p2[i] = (unsigned char)(i ^ 0x5A);
    }

    /* Shrink allocation and verify prefix preserved */
    unsigned char *p3 = (unsigned char *)realloc(p2, 8);
    C17_CHECK(p3 != NULL);
    for (int i = 0; i < 8; i++) {
        C17_CHECK_EQ(p3[i], (unsigned char)(i * 3 + 1));
    }

    /* realloc(p, 0) frees p and returns NULL (not a non-null 0-byte block) */
    size_t zero = (size_t)c17_opaque_int(0);
    void *z1 = realloc(p3, zero);
#if defined(__SLIMCC_PIR__) || !defined(__APPLE__)
    C17_CHECK(z1 == NULL);
#else
    if (z1 != NULL) {
        free(z1);
    }
    C17_CHECK(1);
#endif

    /* realloc(NULL, 0) returns NULL */
    void *z2 = realloc(NULL, zero);
#if defined(__SLIMCC_PIR__) || !defined(__APPLE__)
    C17_CHECK(z2 == NULL);
#else
    if (z2 != NULL) {
        free(z2);
    }
    C17_CHECK(1);
#endif

    /* Verify constant 0 as well as dynamic 0 */
    unsigned char *p4 = (unsigned char *)malloc(32);
    C17_CHECK(p4 != NULL);
    p4[0] = 0x42;
    void *z3 = realloc(p4, 0);
#if defined(__SLIMCC_PIR__) || !defined(__APPLE__)
    C17_CHECK(z3 == NULL);
#else
    if (z3 != NULL) {
        free(z3);
    }
    C17_CHECK(1);
#endif

    C17_END();
}
