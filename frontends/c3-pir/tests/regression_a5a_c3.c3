// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: BSD-3-Clause
//
// Regression tests for Track A5a fixes in c3-pir.

module reg_a5a;

// 1. ptr <-> i8 / i16 / i128 casts
fn int test_ptr_int_casts() {
    int local = 77;
    void* p = &local;
    uint128 wide = (uint128)p;
    if ((uptr)wide != (uptr)p) return 103;
    int128 swide = (int128)p;
    if ((uptr)swide != (uptr)p) return 104;
    void* from8 = (void*)(char)0x40;
    if ((uptr)from8 != 0x40) return 105;
    void* from16 = (void*)(ushort)0x1230;
    if ((uptr)from16 != 0x1230) return 106;
    return 0;
}

// 2. Static global EXPR_INT_TO_BOOL normalization
bool g_bool_42 = (bool)42;
bool g_bool_0  = (bool)0;
bool g_bool_neg = (bool)-5;

fn int test_static_int_to_bool() {
    char raw42 = *(char*)&g_bool_42;
    char raw0  = *(char*)&g_bool_0;
    char rawneg = *(char*)&g_bool_neg;
    if (raw42 != 1) return 201;
    if (raw0 != 0) return 202;
    if (rawneg != 1) return 203;
    return 0;
}

// 3. Byte-array-backed >64-bit bitstruct
bitstruct WideArrBS : char[16] {
    uint128 lo100 : 0..99;
    uint hi28 : 100..127;
}

bitstruct SignedArrBS : char[16] {
    int128 sval : 0..79;
    ulong tag : 80..127;
}

fn int test_wide_array_bitstruct() {
    WideArrBS w;
    w.lo100 = (((uint128)0x123456789UL) << 64) | 0xFEDCBA9876543210UL;
    w.hi28 = 0xABCDE12;
    if (w.lo100 != ((((uint128)0x123456789UL) << 64) | 0xFEDCBA9876543210UL)) return 301;
    if (w.hi28 != 0xABCDE12) return 302;

    SignedArrBS s;
    s.sval = -1234567890123456789L;
    s.tag = 0x55AA11223344UL;
    if (s.sval != -1234567890123456789L) return 303;
    if (s.tag != 0x55AA11223344UL) return 304;
    return 0;
}

// 4. Atomic fetch_add / fetch_sub & float atomic helpers
fn int test_ptr_atomic_rmw() {
    char[64] buf;
    char* p = &buf[16];
    uptr prev = $$atomic_fetch_add((void*)&p, (uptr)8, false, 6, 0);
    if ((char*)prev != &buf[16]) return 401;
    if (p != &buf[24]) return 402;
    uptr prev2 = $$atomic_fetch_sub((void*)&p, (uptr)4, false, 6, 0);
    if ((char*)prev2 != &buf[24]) return 403;
    if (p != &buf[20]) return 404;
    float fv = 1.5f;
    float oldf = $$atomic_fetch_exchange(&fv, 3.25f, false, 6, 4);
    if (oldf != 1.5f || fv != 3.25f) return 405;
    return 0;
}

// 5. Extern aligned global
extern int ext_aligned_var @align(64);
fn void* get_ext_aligned() { return &ext_aligned_var; }

fn int main() {
    int rc;
    rc = test_ptr_int_casts();
    if (rc != 0) return rc;
    rc = test_static_int_to_bool();
    if (rc != 0) return rc;
    rc = test_wide_array_bitstruct();
    if (rc != 0) return rc;
    rc = test_ptr_atomic_rmw();
    if (rc != 0) return rc;
    return 0;
}
