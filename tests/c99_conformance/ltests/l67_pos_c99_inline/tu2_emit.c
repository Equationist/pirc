#include "inline_hdr.h"

/* Emits the single external definition per C99 §6.7.4p6 */
extern int c99_add3(int a, int b, int c);

int call_via_fp(int (*fn)(int, int, int), int x) {
    return fn(x, x + 1, x + 2);
}
