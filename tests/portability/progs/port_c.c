/* Copyright (c) 2026 Ummon Karpe - SPDX-License-Identifier: MIT
 * Cross-platform portability probe for C (cc-pir).
 * Returns 42 on full pass, or 1..8 identifying the failing sub-check.
 */
#if __SIZEOF_INT__ == 2
typedef signed char s8;
typedef unsigned char u8;
typedef int s16;
typedef unsigned int u16;
typedef long s32;
typedef unsigned long u32;
#else
typedef signed char s8;
typedef unsigned char u8;
typedef short s16;
typedef unsigned short u16;
typedef int s32;
typedef unsigned int u32;
#endif

typedef struct {
    s8  tag;
    s32 val;
    s16 half;
    u8  flag;
    s32 tail;
} Rec;

typedef struct {
    s32 k;
    s8  c;
} Item;

typedef struct {
    s32 a;
    s32 b;
    s8  tag;
} Pair;

static s32 g_tab[4] = { 11, -22, 33, -44 };
static s32 g_acc = 100;

static void mutate_rec(Rec *p) {
    if (p->tag != -17 || p->val != 1193046 || p->half != -321 ||
        p->flag != 99 || p->tail != -77777) {
        p->val = -1;
        return;
    }
    p->tag = 23;
    p->val += 1000;
    p->half = 456;
    p->flag = 7;
    p->tail -= 223;
}

static s32 sum_items(const Item *arr, s32 n) {
    s32 total = 0;
    for (s32 i = 0; i < n; i++) {
        total += arr[i].k + (s32)arr[i].c;
    }
    return total;
}

static s32 sum10(s8 a0, s32 a1, s16 a2, s32 a3, s8 a4,
                 s32 a5, s16 a6, s32 a7, s8 a8, s32 a9) {
    return (s32)a0 * 1 + a1 * 2 + (s32)a2 * 3 + a3 * 4 + (s32)a4 * 5 +
           a5 * 6 + (s32)a6 * 7 + a7 * 8 + (s32)a8 * 9 + a9 * 10;
}

static Pair transform_pair(Pair p) {
    Pair out;
    out.a = p.a + 10;
    out.b = p.b - 5;
    out.tag = (s8)(p.tag + 1);
    /* Mutate by-value parameter to verify caller isolation */
    p.a = 999;
    p.b = -999;
    p.tag = 99;
    return out;
}

static s32 rec_mix(s32 n, s32 x) {
    if (n <= 0) return x;
    s32 a = x + n * 3;
    s32 b = x - n * 2;
    s32 c = sum10(1, -2, 3, -4, 5, -6, 7, -8, 9, -10);
    s32 sub = rec_mix(n - 1, x + 1);
    return sub + a * 2 - b + (c + 55);
}

static void bump_global(s32 idx, s32 delta) {
    g_acc += g_tab[idx] + delta;
    g_tab[idx] += 1;
}

static s32 dispatch(s32 k) {
    switch (k) {
        case 0:  return 3;
        case 1:  return 7;
        case 2:  return -5;
        case 5:  return 19;
        case 10: return 31;
        default: return k * 2;
    }
}

s32 port_test(void) {
    /* 1. Mixed-width struct layout, padding & by-ref mutation */
    Rec r;
    r.tag = -17;
    r.val = 1193046;
    r.half = -321;
    r.flag = 99;
    r.tail = -77777;
    mutate_rec(&r);
    if (r.tag != 23 || r.val != 1194046 || r.half != 456 ||
        r.flag != 7 || r.tail != -78000)
        return 1;

    /* 2. Array of structs (tail padding & stride) */
    Item items[4];
    for (s32 i = 0; i < 4; i++) {
        items[i].k = (i + 1) * 1000;
        items[i].c = (s8)((i + 1) * 10);
    }
    if (sum_items(items, 4) != 10100)
        return 2;

    /* 3. 10-arg calling convention with mixed widths */
    if (sum10(1, -2, 3, -4, 5, -6, 7, -8, 9, -10) != -55)
        return 3;

    /* 4. Struct by-value passing, isolation, & struct return */
    Pair p;
    p.a = 100;
    p.b = -30;
    p.tag = 5;
    Pair q = transform_pair(p);
    if (q.a != 110 || q.b != -35 || q.tag != 6 ||
        p.a != 100 || p.b != -30 || p.tag != 5)
        return 4;

    /* 5. Recursion & callee-saved register preservation */
    if (rec_mix(5, 10) != 195)
        return 5;

    /* 6. Sub-word signed/unsigned widening, negative div/mod, shifts */
    volatile s8  sb = -5;
    volatile u8  ub = 250;
    volatile s16 sh = -300;
    volatile u16 uh = 40000;
    volatile s32 nv = -17;
    volatile s32 dv = 5;
    volatile u32 uv = 0x12345678UL;
    if ((s32)sb + (s32)ub != 245) return 6;
    if ((s32)sh + (s32)uh != 39700) return 6;
    if (nv / dv != -3 || nv % dv != -2) return 6;
    if (((uv >> 8) & 0xFFUL) != 0x56UL) return 6;

    /* 7. Globals / static initialization & cross-call mutation */
    bump_global(0, 5);
    bump_global(1, 10);
    bump_global(3, 44);
    if (g_acc != 104 ||
        g_tab[0] + g_tab[1] + g_tab[2] + g_tab[3] != -19)
        return 7;

    /* 8. Switch/case dispatch */
    s32 sw = 0;
    for (s32 k = 0; k <= 10; k++) sw += dispatch(k);
    if (sw != 129)
        return 8;

    return 42;
}
