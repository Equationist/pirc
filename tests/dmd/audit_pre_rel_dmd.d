module audit_pre_rel_dmd;

import core.stdc.stdarg;
import core.stdc.stdio;

// 1.1: AA tombstone stress test (insert/delete many cycles)
int testAATombstones()
{
    int[int] aa;
    for (int round = 0; round < 50; round++)
    {
        aa[round] = round * 3;
        aa.remove(round);
    }
    aa[7] = 77;
    aa[8] = 88;
    return cast(int)aa.length * 1000 + aa[7] + aa[8];
}

// 1.2: Struct & class member function pointer & delegate calls
int mulBy2(int x) { return x * 2; }

struct Holder
{
    int function(int) fp;
    int delegate(int) dg;
}

class ClsHolder
{
    int function(int) fp;
    int delegate(int) dg;
}

int testMemberCalls()
{
    int bias = 5;
    auto addBias = (int x) => x + bias;
    Holder h;
    h.fp = &mulBy2;
    h.dg = addBias;
    auto c = new ClsHolder();
    c.fp = &mulBy2;
    c.dg = addBias;
    return h.fp(3) + h.dg(4) + c.fp(5) + c.dg(6); // 6 + 9 + 10 + 11 = 36
}

// 1.3: C va_list (va_start, va_copy, va_arg, va_end, vsnprintf)
extern (C) int sumVarArgs(int count, ...)
{
    va_list ap;
    va_list ap2;
    va_start(ap, count);
    va_copy(ap2, ap);
    int s1 = 0;
    for (int i = 0; i < count; i++)
        s1 += va_arg!int(ap);
    va_end(ap);
    int s2 = 0;
    for (int i = 0; i < count; i++)
        s2 += va_arg!int(ap2);
    va_end(ap2);
    return s1 + s2;
}

extern (C) int fmtViaVsnprintf(char* buf, size_t n, const(char)* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(buf, n, fmt, ap);
    va_end(ap);
    return r;
}

// 1.4: _d_aaEqual real key/value comparison
int testAAEqual()
{
    int[string] a;
    int[string] b;
    int[string] c;
    int[string] d;
    a["x"] = 1; a["y"] = 2;
    b["y"] = 2; b["x"] = 1;
    c["x"] = 1; c["y"] = 9;
    d["x"] = 1; d["z"] = 2;
    int r = 0;
    if (a == b) r += 1000;
    if (a != c) r += 100;
    if (a != d) r += 10;
    if (c != d) r += 1;
    return r; // 1111
}

// 1.5 & 1.25: Typed array & static array ordering comparisons
int testArrayCmp()
{
    int[] a = [256];
    int[] b = [1];
    int[] neg = [-5];
    int[] pos = [1];
    double[] fa = [-2.5, 1.0];
    double[] fb = [0.5, 1.0];
    int[3] sa = [-10, 2, 3];
    int[3] sb = [1, 2, 3];
    int[3] sc = [256, 0, 0];
    int[3] sd = [1, 0, 0];
    int r = 0;
    if (a > b) r += 1;
    if (neg < pos) r += 2;
    if (fa < fb) r += 4;
    if (sa < sb) r += 8;
    if (sc > sd) r += 16;
    return r; // 31
}

// 1.6: LogicalExp & CondExp lvalue with throwing branch
int testLogicalCondThrow()
{
    int x = 10;
    int y = 20;
    int hit = 0;
    bool rtTrue = (x == 10);
    bool rtFalse = (x == 99);
    try
    {
        bool b = rtFalse && throw new Exception("no");
        if (!b) hit += 1;
        bool b2 = rtTrue || throw new Exception("no2");
        if (b2) hit += 2;
        (rtTrue ? x : y) = 99;
        *(rtTrue ? &x : throw new Exception("no3")) = 99;
        if (x == 99) hit += 4;
        bool b3 = rtTrue && throw new Exception("yes");
        if (b3) hit += 100;
    }
    catch (Exception e)
    {
        hit += 8;
    }
    // Also exercise constant-folded ThrowExp in initializer
    try
    {
        bool b4 = true && throw new Exception("cf");
        if (b4) hit += 200;
    }
    catch (Exception e)
    {
        hit += 16;
    }
    return hit; // 31
}

// 1.19 & 1.21: break/continue/goto out of try/finally + LabelStatement inside cloned finally
int testFinalliesAndLabels()
{
    int finLog = 0;
    for (int i = 0; i < 5; i++)
    {
        try
        {
            if (i == 1) continue;
            if (i == 3) break;
            finLog += 1;
        }
        finally
        {
            goto Lfin_done;
        Lfin_done:
            finLog += 10;
        }
    }
    // Forward goto out of try/finally
    try
    {
        goto Lafter;
    }
    finally
    {
        finLog += 100;
    }
Lafter:
    return finLog; // iterations 0(+1,+10), 1(+10), 2(+1,+10), 3(+10) = 42, plus +100 = 142
}

// 1.20: Float-to-bool on NaN
int testNanBool()
{
    double z = 0.0;
    double n = z / z; // NaN
    int r = 0;
    if (n) r += 1;
    if (!z) r += 2;
    return r; // 3
}

// 1.22: extern(C) struct-by-value param and aggregate return
struct Vec2
{
    long x;
    long y;
}

extern (C) Vec2 cAddVec(Vec2 a, Vec2 b)
{
    Vec2 r;
    r.x = a.x + b.x;
    r.y = a.y + b.y;
    return r;
}

// 1.24: CatExp with null
int testNullCat()
{
    int[] arr = [10, 20];
    int[] c1 = null ~ arr;
    int[] c2 = arr ~ null;
    return cast(int)(c1.length * 100 + c2.length * 10 + (c1[0] == 10 ? 1 : 0)); // 221
}

// P2: memmove on overlapping slice copy
int testOverlapSlice()
{
    int[5] a = [1, 2, 3, 4, 5];
    a[1 .. 5] = a[0 .. 4];
    return a[0] * 10000 + a[1] * 1000 + a[2] * 100 + a[3] * 10 + a[4]; // 11234
}

// P2: pragma(mangle) with non-identifier characters
pragma(mangle, "audit.mangled-fn")
extern (C) int nonIdentMangled(int x)
{
    return x + 100;
}

// 1.23: Multiple interfaces + dynamic interface cast
interface IA { int fa(); }
interface IB { int fb(); }
class MultiAB : IA, IB
{
    int base = 10;
    int fa() { return base + 1; }
    int fb() { return base + 2; }
}

int testMultiIface()
{
    auto m = new MultiAB();
    IA a = m;
    IB b = m;
    Object o = cast(Object)b;
    IA a2 = cast(IA)o;
    return a.fa() * 100 + b.fb() * 10 + (a2 !is null ? a2.fa() : 0); // 1100 + 120 + 11 = 1231
}

int main()
{
    printf("aa=%d\n", testAATombstones());
    printf("mem=%d\n", testMemberCalls());
    printf("va=%d\n", sumVarArgs(4, 10, 20, 30, 40));
    char[64] buf;
    fmtViaVsnprintf(buf.ptr, buf.length, "%s=%d", "vsn".ptr, 77);
    printf("vsn=%s\n", buf.ptr);
    printf("aaeq=%d\n", testAAEqual());
    printf("acmp=%d\n", testArrayCmp());
    printf("lct=%d\n", testLogicalCondThrow());
    printf("fin=%d\n", testFinalliesAndLabels());
    printf("nan=%d\n", testNanBool());
    Vec2 va = Vec2(3, 4);
    Vec2 vb = Vec2(10, 20);
    Vec2 vc = cAddVec(va, vb);
    printf("cvec=%lld,%lld\n", vc.x, vc.y);
    printf("ncat=%d\n", testNullCat());
    printf("ovlp=%d\n", testOverlapSlice());
    printf("mng=%d\n", nonIdentMangled(23));
    printf("ifc=%d\n", testMultiIface());
    return 0;
}
