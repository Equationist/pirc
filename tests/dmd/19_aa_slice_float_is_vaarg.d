module t19_aa_slice_float_is_vaarg;

// Regression tests for:
//   1. Non-byte slice keys in associative arrays (int[], wstring, dstring, static arrays)
//   2. Float identity (`is` / `!is`) for NaN, +0.0 vs -0.0, f32 and f64
//   3. Two-argument core.stdc.stdarg.va_arg(ap, outVar) for scalars and structs
import core.stdc.stdio : printf;
import core.stdc.stdarg;

struct Pair {
    int a;
    int b;
}

extern(C) int readTwoArgVa(int tag, ...) {
    va_list ap;
    va_start(ap, tag);
    int x = 0;
    double d = 0.0;
    Pair p;
    va_arg(ap, x);
    va_arg(ap, d);
    va_arg(ap, p);
    va_end(ap);
    return tag + x + cast(int)d + p.a * 10 + p.b;
}

int testFloatIs(double a, double b, float fa, float fb) {
    int r = 0;
    if (a is b) r |= 1;
    if (a !is b) r |= 2;
    if (fa is fb) r |= 4;
    if (fa !is fb) r |= 8;
    return r;
}

int main() {
    // 1. int[immutable(int)[]] — distinct slices with same first byte (e.g. [1, 2] vs [1, 3])
    int[immutable(int)[]] iaa;
    immutable(int)[] k1 = [1, 2];
    immutable(int)[] k2 = [1, 3];
    int[] k1_copy = [1, 2];
    int[] k_miss = [1, 999];
    iaa[k1] = 100;
    iaa[k2] = 200;
    auto p1 = k1_copy in iaa;
    auto p2 = k2 in iaa;
    auto p3 = k_miss in iaa;
    int remOk = iaa.remove(k2) ? 1 : 0;
    printf("intSliceAA=%d %d %d %d %d\n",
        cast(int)iaa.length, p1 ? *p1 : -1, p2 ? *p2 : -1, p3 ? 1 : 0, remOk);

    // 2. int[wstring] & int[dstring] — keys differing in high bytes/later code units
    int[wstring] waa = ["ab"w: 11, "ac"w: 22];
    int[dstring] daa = ["xy"d: 33, "xz"d: 44];
    printf("wideStrAA=%d %d %d %d\n",
        waa["ab"w], waa["ac"w], daa["xy"d], daa["xz"d]);

    // 3. Static array key int[int[2]] must NOT be treated as a slice
    int[int[2]] saa;
    int[2] sk1 = [5, 6];
    int[2] sk2 = [5, 7];
    saa[sk1] = 56;
    saa[sk2] = 57;
    printf("sarrAA=%d %d\n", saa[sk1], saa[sk2]);

    // 4. Float identity: NaN is NaN (true), +0.0 is -0.0 (false), +0.0 is +0.0 (true)
    double dnan = double.nan;
    float fnan = float.nan;
    double pz = 0.0;
    double nz = -0.0;
    float fpz = 0.0f;
    float fnz = -0.0f;
    int rNan = testFloatIs(dnan, dnan, fnan, fnan); // 1 | 4 = 5
    int rZero = testFloatIs(pz, nz, fpz, fnz);      // 2 | 8 = 10
    int rSame = testFloatIs(pz, pz, 1.5f, 1.5f);    // 1 | 4 = 5
    printf("floatIs=%d %d %d\n", rNan, rZero, rSame);

    // 5. Two-argument va_arg(ap, outVar) for int, double, and struct Pair
    Pair pr = Pair(4, 7);
    int vaSum = readTwoArgVa(1, 20, 3.0, pr); // 1 + 20 + 3 + 40 + 7 = 71
    printf("va2=%d\n", vaSum);
    return 0;
}
