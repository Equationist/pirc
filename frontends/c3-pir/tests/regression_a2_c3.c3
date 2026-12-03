// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: BSD-3-Clause
//
// Regression tests for Track Fix_A2_zig_c3 (c3-pir).

module reg_a2;

// 1. Bitstruct: signed field in unsigned container, uint128 bitstruct, char[N] designated init.
bitstruct SignedInU16 : ushort {
    int x : 0..11;
    uint y : 12..15;
}

bitstruct Wide128 : uint128 {
    ulong lo : 0..63;
    ulong hi : 64..127;
}

bitstruct ArrBS : char[4] {
    uint a : 0..11;
    uint b : 12..23;
    uint c : 24..31;
}

fn int test_bitstructs(uint va, uint vb) {
    SignedInU16 s;
    s.x = -1;
    s.y = 5;
    if (s.x != -1) return 101;
    if (s.y != 5) return 102;
    s.x = -2048;
    if (s.x != -2048) return 103;
    s.x = 2047;
    if (s.x != 2047) return 104;

    Wide128 w;
    w.hi = 0x123456789ABCDEF0UL;
    w.lo = 0xFEDCBA9876543210UL;
    if (w.hi != 0x123456789ABCDEF0UL) return 105;
    if (w.lo != 0xFEDCBA9876543210UL) return 106;
    w.hi = 42;
    if (w.lo != 0xFEDCBA9876543210UL) return 107;
    if (w.hi != 42) return 108;

    ArrBS ab = { .a = va, .b = vb, .c = 0xAB };
    if (ab.a != va) return 109;
    if (ab.b != vb) return 110;
    if (ab.c != 0xAB) return 111;
    return 0;
}

// 2. bfloat / float16 / float128 width, static init, bitcast, and f16 atomics.
struct BfAdjacent {
    bfloat a;
    short b;
}

float16 g_f16_from_int = 1;
bfloat g_bf16_from_int = 2;

fn int test_floats() {
    BfAdjacent s;
    s.b = 42;
    s.a = 1.0;
    if (s.b != 42) return 201;
    if ((float)s.a != 1.0f) return 202;
    ushort raw_bf = *(ushort*)&s.a;
    if (raw_bf != 0x3f80) return 203;

    bfloat b2 = s.a + (bfloat)2.0;
    if ((float)b2 != 3.0f) return 204;
    bfloat bneg = -b2;
    if ((float)bneg != -3.0f) return 205;

    if ((float)g_f16_from_int != 1.0f) return 206;
    if ((float)g_bf16_from_int != 2.0f) return 207;

    float16 f16v = 1.5;
    $$atomic_store(&f16v, (float16)2.5, false, 6, 2);
    float16 f16l = $$atomic_load(&f16v, false, 6, 2);
    if ((float)f16l != 2.5f) return 208;
    float16 old16 = $$compare_exchange(&f16v, (float16)2.5, (float16)4.0, false, false, 6, 6, 2);
    if ((float)old16 != 2.5f) return 209;
    if ((float)f16v != 4.0f) return 210;

    return 0;
}

// 3. EXPR_TRY with stale TLS @__c3_current_fault from discarded optional call.
faultdef REG_FAIL;

fn int? always_fail() {
    return REG_FAIL~;
}

fn int test_try_stale_fault() {
    int? a = 42;
    (void)always_fail();
    if (try z = a) {
        if (z != 42) return 301;
    } else {
        return 302;
    }
    int? b = REG_FAIL~;
    if (try w = b) {
        return 303;
    }
    return 0;
}

// 4. eval_const_i64 unsigned constant expressions in static initializers.
ulong g_ushr = 0x8000000000000000UL >> 1;
ulong g_udiv = 0xFFFFFFFFFFFFFFFFUL / 2;
ulong g_umod = 0xFFFFFFFFFFFFFFFFUL % 10;

fn int test_const_eval() {
    if (g_ushr != 0x4000000000000000UL) return 401;
    if (g_udiv != 0x7FFFFFFFFFFFFFFFUL) return 402;
    if (g_umod != 5UL) return 403;
    return 0;
}

fn int main() {
    int rc;
    rc = test_bitstructs(0x321, 0x654);
    if (rc != 0) return rc;
    rc = test_floats();
    if (rc != 0) return rc;
    rc = test_try_stale_fault();
    if (rc != 0) return rc;
    rc = test_const_eval();
    if (rc != 0) return rc;
    return 0;
}
