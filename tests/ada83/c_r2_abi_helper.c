/* Round-2 C ABI Helper: tests H9 (signext/zeroext), H10 (byval structs),
 * H11 (SM_REP enum encode/decode), H12 (rep'd HFA layout), and pragma Export(C). */
#include <stdint.h>

typedef struct { double x; double y; } Hfa2;
typedef struct { float a; float b; } Vec2;
typedef struct { int32_t k; int64_t v; } Pair;

int32_t r2_c_check_short(int16_t s, uint8_t b) {
    return (int32_t)s * 2 + (int32_t)b;
}

Hfa2 r2_c_make_hfa(Hfa2 in_h, double scale) {
    Hfa2 out;
    out.x = in_h.x * scale;
    out.y = in_h.y * scale;
    return out;
}

int64_t r2_c_sum_pair(Pair p) {
    return (int64_t)p.k + p.v;
}

uint8_t r2_c_next_color(uint8_t c) {
    if (c == 10) return 20;
    if (c == 20) return 30;
    return 10;
}

extern uint8_t r2_ada_score(uint8_t c, Vec2 v, int16_t s);

int32_t r2_c_call_ada_export(void) {
    Vec2 v = { 1.5f, 2.5f };
    uint8_t r1 = r2_ada_score(20, v, -5); /* Green, v.x+v.y=4.0, s=-5 -> Blue (30) */
    uint8_t r2 = r2_ada_score(10, v, 3);  /* Red -> Red (10) */
    return (r1 == 30 && r2 == 10) ? 1 : 0;
}
