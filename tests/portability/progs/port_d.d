// Copyright (c) 2026 Ummon Karpe - SPDX-License-Identifier: MIT
// Cross-platform portability probe for D2 (dmd-pir).
// Returns 42 on full pass, or 1..8 identifying the failing sub-check.
module port_d;

struct Rec {
    byte  tag;
    int   val;
    short half;
    ubyte flag;
    int   tail;
}

struct Item {
    int  k;
    byte c;
}

struct Pair {
    int  a;
    int  b;
    byte tag;
}

int[4] g_tab = [ 11, -22, 33, -44 ];
int g_acc = 100;

void mutateRec(Rec* p) {
    if (p.tag != -17 || p.val != 1193046 || p.half != -321 ||
        p.flag != 99 || p.tail != -77777) {
        p.val = -1;
        return;
    }
    p.tag = 23;
    p.val += 1000;
    p.half = 456;
    p.flag = 7;
    p.tail -= 223;
}

int sumItems(const Item* arr, int n) {
    int total = 0;
    for (int i = 0; i < n; i++) {
        total += arr[i].k + cast(int)arr[i].c;
    }
    return total;
}

int sum10(byte a0, int a1, short a2, int a3, byte a4,
          int a5, short a6, int a7, byte a8, int a9) {
    return cast(int)a0 * 1 + a1 * 2 + cast(int)a2 * 3 + a3 * 4 + cast(int)a4 * 5 +
           a5 * 6 + cast(int)a6 * 7 + a7 * 8 + cast(int)a8 * 9 + a9 * 10;
}

Pair transformPair(Pair p) {
    Pair outp = Pair(p.a + 10, p.b - 5, cast(byte)(p.tag + 1));
    p.a = 999;
    p.b = -999;
    p.tag = 99;
    return outp;
}

int recMix(int n, int x) {
    if (n <= 0) return x;
    int a = x + n * 3;
    int b = x - n * 2;
    int c = sum10(1, -2, 3, -4, 5, -6, 7, -8, 9, -10);
    int sub = recMix(n - 1, x + 1);
    return sub + a * 2 - b + (c + 55);
}

void bumpGlobal(int idx, int delta) {
    g_acc += g_tab[idx] + delta;
    g_tab[idx] += 1;
}

int dispatch(int k) {
    switch (k) {
        case 0:  return 3;
        case 1:  return 7;
        case 2:  return -5;
        case 5:  return 19;
        case 10: return 31;
        default: return k * 2;
    }
}

int checkWidening(byte sb, ubyte ub, short sh, ushort uh, int nv, int dv, uint uv) {
    if (cast(int)sb + cast(int)ub != 245) return 0;
    if (cast(int)sh + cast(int)uh != 39700) return 0;
    if (nv / dv != -3 || nv % dv != -2) return 0;
    if (((uv >> 8) & 0xFFu) != 0x56u) return 0;
    return 1;
}

int main() {
    Rec r = Rec(-17, 1193046, -321, 99, -77777);
    mutateRec(&r);
    if (r.tag != 23 || r.val != 1194046 || r.half != 456 ||
        r.flag != 7 || r.tail != -78000) return 1;

    Item[4] items;
    for (int i = 0; i < 4; i++) {
        items[i].k = (i + 1) * 1000;
        items[i].c = cast(byte)((i + 1) * 10);
    }
    if (sumItems(&items[0], 4) != 10100) return 2;

    if (sum10(1, -2, 3, -4, 5, -6, 7, -8, 9, -10) != -55) return 3;

    Pair p = Pair(100, -30, 5);
    Pair q = transformPair(p);
    if (q.a != 110 || q.b != -35 || q.tag != 6 ||
        p.a != 100 || p.b != -30 || p.tag != 5) return 4;

    if (recMix(5, 10) != 195) return 5;

    if (checkWidening(-5, 250, -300, 40000, -17, 5, 0x12345678u) == 0) return 6;

    bumpGlobal(0, 5);
    bumpGlobal(1, 10);
    bumpGlobal(3, 44);
    if (g_acc != 104 || g_tab[0] + g_tab[1] + g_tab[2] + g_tab[3] != -19) return 7;

    int sw = 0;
    for (int k = 0; k <= 10; k++) sw += dispatch(k);
    if (sw != 129) return 8;

    return 42;
}
