#include <stdarg.h>
#include <stdint.h>

typedef struct { int32_t a, b; } Pair8;
typedef struct { int64_t a, b; } Pair16;
typedef struct { int64_t a, b, c; } Big24;

/* Implemented in PIR (c_abi_check.pir) */
extern int64_t pir_mix6(int64_t a, double b, int64_t c, double d, int64_t e, double f);
extern Pair8   pir_add_p8(Pair8 x, Pair8 y);
extern Pair16  pir_add_p16(Pair16 x, Pair16 y);
extern Big24   pir_make_big(int64_t a, int64_t b, int64_t c);
extern int64_t pir_sum_big(Big24 s);
extern int64_t pir_va_mix(int32_t tag, ...);

/* Implemented in C (compiled by clang --target=<arch>-unknown-freebsd / openbsd -O2) */
int64_t c_mix6(int64_t a, double b, int64_t c, double d, int64_t e, double f) {
    return a + (int64_t)b + c + (int64_t)d + e + (int64_t)f;
}

Pair8 c_add_p8(Pair8 x, Pair8 y) {
    Pair8 r = { x.a + y.a, x.b + y.b };
    return r;
}

Pair16 c_add_p16(Pair16 x, Pair16 y) {
    Pair16 r = { x.a + y.a, x.b + y.b };
    return r;
}

Big24 c_make_big(int64_t a, int64_t b, int64_t c) {
    Big24 r = { a + 1, b + 2, c + 3 };
    return r;
}

int64_t c_sum_big(Big24 s) {
    return s.a + s.b * 2 + s.c * 3;
}

int64_t c_va_mix(int32_t tag, ...) {
    va_list ap;
    va_start(ap, tag);
    int64_t a = va_arg(ap, int64_t);
    double  b = va_arg(ap, double);
    int64_t c = va_arg(ap, int64_t);
    double  d = va_arg(ap, double);
    int64_t e = va_arg(ap, int64_t);
    va_end(ap);
    return (int64_t)tag + a + (int64_t)b + c + (int64_t)d + e;
}

extern int32_t pir_check_c_calls(void);

int main(void) {
    if (pir_mix6(10, 20.0, 30, 40.0, 50, 60.0) != 210) return 1;

    Pair8 s1 = { 7, 11 }, s2 = { 13, 19 };
    Pair8 sr = pir_add_p8(s1, s2);
    if (sr.a != 20 || sr.b != 30) return 2;

    Pair16 p1 = { 100, 200 }, p2 = { 300, 400 };
    Pair16 pr = pir_add_p16(p1, p2);
    if (pr.a != 400 || pr.b != 600) return 3;

    Big24 br = pir_make_big(100, 200, 300);
    if (br.a != 101 || br.b != 202 || br.c != 303) return 4;
    if (pir_sum_big(br) != 101 + 404 + 909) return 5;

    if (pir_va_mix(5, (int64_t)10, 20.0, (int64_t)30, 40.0, (int64_t)50) != 155) return 6;

    int32_t rc = pir_check_c_calls();
    if (rc != 0) return 10 + rc;

    return 0;
}
