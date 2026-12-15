module reg_a5_prerelease;

// C4: Global static initializers (unsigned int->float, float->int, int->bool, DESIGNATOR_RANGE)
const double G_U64_TO_F64 = (double)0xFFFFFFFFFFFFFFFFul;
const int G_F64_TO_I32 = (int)42.75;
const bool G_INT_TO_BOOL = (bool)2;
int[6] g_range_arr = { [0] = 1, [1..3] = 77, [4..5] = 9 };

// H7: Bitstruct post-unary & single-eval compound assignment
bitstruct Flags : uint {
    uint low : 0..7;
    int mid  : 8..15;
    uint hi  : 16..23;
}

Flags g_bs;
int g_eval_count = 0;

fn Flags* get_bs() {
    g_eval_count++;
    return &g_bs;
}

// H2: Self-assign aggregate
struct BigAgg {
    long a;
    long b;
    long c;
}

// M7: Over-aligned struct (> 4096)
struct OverAligned @align(8192) {
    int x;
}

fn int test_c3_bf16_f128_builtins() {
    bfloat bf = (bfloat)2.25f;
    bfloat c_bf = $$ceil(bf);
    bfloat r_bf = $$round((bfloat)2.75f);
    bfloat f_bf = $$fma((bfloat)2.0f, (bfloat)3.0f, (bfloat)1.5f);
    if ((float)c_bf != 3.0f) return 101;
    if ((float)r_bf != 3.0f) return 102;
    if ((float)f_bf != 7.5f) return 103;

    float128 q = (float128)2.25;
    float128 c_q = $$ceil(q);
    float128 r_q = $$round((float128)2.75);
    float128 f_q = $$fmuladd((float128)2.0, (float128)4.0, (float128)0.5);
    if ((double)c_q != 3.0) return 104;
    if ((double)r_q != 3.0) return 105;
    if ((double)f_q != 8.5) return 106;
    return 0;
}

fn int test_c4_inits() {
    if (G_U64_TO_F64 < 1.0e19) return 201;
    if (G_F64_TO_I32 != 42) return 202;
    if ((char)G_INT_TO_BOOL != 1) return 203;
    if (g_range_arr[0] != 1 || g_range_arr[1] != 77 || g_range_arr[2] != 77 ||
        g_range_arr[3] != 77 || g_range_arr[4] != 9 || g_range_arr[5] != 9) return 204;

    int[5] local_range = { [1..3] = 55, [4] = 88 };
    if (local_range[0] != 0 || local_range[1] != 55 || local_range[2] != 55 ||
        local_range[3] != 55 || local_range[4] != 88) return 205;
    return 0;
}

fn int test_c5_f128_conversions() {
    // Subnormal f64 -> f128 -> check exponent/mantissa bits (non-zero normalized f128!)
    ulong sub_bits = 1ul; // smallest positive subnormal 2^-1074
    double sub_d = *(double*)&sub_bits;
    float128 sub_q = (float128)sub_d;
    uint128 qbits = *(uint128*)&sub_q;
    ulong qhi = (ulong)(qbits >> 64);
    ulong qexp = (qhi >> 48) & 0x7FFFul;
    // 2^-1074 has unbiased exp -1074 => biased f128 exp = 16383 - 1074 = 15309
    if (qexp != 15309ul) return 301;

    // f128 finite overflow -> f64 must be +Inf (0x7FF0000000000000), NOT NaN!
    // Construct f128 with qexp = 20000 (way above f64 max) and nonzero mantissa
    uint128 huge_bits = (((uint128)20000ul << 48) | (uint128)0x123456ul) << 64;
    float128 huge_q = *(float128*)&huge_bits;
    double huge_d = (double)huge_q;
    ulong huge_dbits = *(ulong*)&huge_d;
    if (huge_dbits != 0x7FF0000000000000ul) return 302;

    // f128 NaN with payload ONLY in low 60 bits -> f64 must remain NaN (exp=0x7FF, frac!=0)
    uint128 nan_bits = ((uint128)0x7FFFul << 112) | (uint128)1ul;
    float128 nan_q = *(float128*)&nan_bits;
    double nan_d = (double)nan_q;
    ulong nan_dbits = *(ulong*)&nan_d;
    if ((nan_dbits & 0x7FF0000000000000ul) != 0x7FF0000000000000ul) return 303;
    if ((nan_dbits & 0x000FFFFFFFFFFFFFul) == 0ul) return 304;
    return 0;
}

fn int test_h6_vectors() {
    // Vector int -> bool cast (256 must become 1, not truncated 0!)
    int[<4>] iv = { 0, 2, 256, -5 };
    bool[<4>] bv = (bool[<4>])iv;
    if (bv[0] || !bv[1] || !bv[2] || !bv[3]) return 401;

    // Non-native aggregate 3-element vector element-wise cast (int[<3>] -> float[<3>])
    int[<3>] iv3 = { 1, -2, 7 };
    float[<3>] fv3 = (float[<3>])iv3;
    if (fv3[0] != 1.0f || fv3[1] != -2.0f || fv3[2] != 7.0f) return 402;

    // Vector builtins (fshl, sat_add, sat_mul, sat_shl)
    uint[<4>] va = { 1, 2, 3, 4 };
    uint[<4>] vs = { 1, 2, 3, 4 };
    uint[<4>] vr = $$fshl(va, va, vs);
    if (vr[0] != 2 || vr[1] != 8 || vr[2] != 24 || vr[3] != 64) return 403;

    int[<4>] sm1 = { 100000, -100000, 10, 0 };
    int[<4>] sm2 = { 100000, 100000, 20, 5 };
    int[<4>] smr = $$sat_mul(sm1, sm2);
    if (smr[0] != 0x7FFFFFFF || smr[1] != (int)0x80000000u || smr[2] != 200 || smr[3] != 0) return 404;

    int[<4>] sl1 = { 1, 0x40000000, -0x40000000, 3 };
    int[<4>] sl2 = { 3, 2, 2, 1 };
    int[<4>] slr = $$sat_shl(sl1, sl2);
    if (slr[0] != 8 || slr[1] != 0x7FFFFFFF || slr[2] != (int)0x80000000u || slr[3] != 6) return 405;
    return 0;
}

fn int test_h7_bitstruct_ops() {
    g_bs.low = 10;
    g_bs.mid = -3;
    g_bs.hi = 20;

    uint old_low = g_bs.low++;
    if (old_low != 10 || g_bs.low != 11) return 501;

    int old_mid = g_bs.mid--;
    if (old_mid != -3 || g_bs.mid != -4) return 502;

    g_eval_count = 0;
    get_bs().hi += 7;
    if (g_eval_count != 1 || g_bs.hi != 27) return 503;

    g_eval_count = 0;
    uint old_hi = get_bs().hi++;
    if (g_eval_count != 1 || old_hi != 27 || g_bs.hi != 28) return 504;
    return 0;
}

fn int test_h2_and_f16_rne() {
    BigAgg a = { 10, 20, 30 };
    a = a;
    if (a.a != 10 || a.b != 20 || a.c != 30) return 601;

    // f16 RNE: 1.0 + 2^-11 (exact tie, even LSB=0) -> 0x3C00; 1.0 + 2^-10 + 2^-11 (exact tie, odd LSB=1) -> 0x3C02
    float16 h_tie_even = (float16)1.00048828125f;
    float16 h_tie_odd  = (float16)1.00146484375f;
    ushort be = *(ushort*)&h_tie_even;
    ushort bo = *(ushort*)&h_tie_odd;
    if (be != 0x3C00 || bo != 0x3C02) return 602;
    return 0;
}

fn int main() {
    int rc = test_c3_bf16_f128_builtins();
    if (rc != 0) return rc;
    rc = test_c4_inits();
    if (rc != 0) return rc;
    rc = test_c5_f128_conversions();
    if (rc != 0) return rc;
    rc = test_h6_vectors();
    if (rc != 0) return rc;
    rc = test_h7_bitstruct_ops();
    if (rc != 0) return rc;
    rc = test_h2_and_f16_rne();
    if (rc != 0) return rc;

    OverAligned oa;
    oa.x = 7;
    if (oa.x != 7) return 701;
    return 0;
}
