// Test 20: Permanent regression suite covering all confirmed dmd-pir bugs.
module bugfix_regressions;

import core.stdc.stdio : printf;
import core.stdc.string : memcpy;
import core.stdc.stdarg;

// ---- Bug 1 & Bug 2 & Bug 4: Inherited interfaces, base-interface dynamic cast, dynamic typeid ----
interface IBase
{
    int baseVal();
}

interface IDerived : IBase
{
    int derivedVal();
}

interface IExtra
{
    int extraVal();
}

class BaseImpl : IDerived
{
    int seed = 10;
    int baseVal() { return seed + 1; }
    int derivedVal() { return seed + 2; }
}

class ChildImpl : BaseImpl, IExtra
{
    int bonus = 200;
    override int baseVal() { return seed + bonus + 3; }
    override int derivedVal() { return seed + bonus + 4; }
    int extraVal() { return bonus + 5; }
}

int testInterfacesAndTypeid()
{
    ChildImpl c = new ChildImpl();
    // Bug 1: Derived class inheriting base class's interface
    IDerived id = c;
    int v1 = id.baseVal();    // 10 + 200 + 3 = 213
    int v2 = id.derivedVal(); // 10 + 200 + 4 = 214
    // Bug 2: Dynamic cast to inherited base interface
    Object o = c;
    IBase ib = cast(IBase)o;
    int v3 = (ib !is null) ? ib.baseVal() : -1; // 213
    IExtra ie = cast(IExtra)ib;
    int v4 = (ie !is null) ? ie.extraVal() : -1; // 205
    // Bug 4: typeid(expr) dynamic ClassInfo on both class and interface refs
    BaseImpl b = c;
    int t1 = (typeid(b) is typeid(ChildImpl)) ? 1 : 0;
    int t2 = (typeid(ib) is typeid(ChildImpl)) ? 1 : 0;
    int t3 = (typeid(b) !is typeid(BaseImpl)) ? 1 : 0;
    return v1 + v2 + v3 + v4 + t1 * 1000 + t2 * 100 + t3 * 10; // 845 + 1110 = 1955
}

// ---- Bug 3: @__d_ci_<C> vtable header & populated @__d_init_<C> field defaults ----
class InitDefaults
{
    int a = 0x12345678;
    short b = 321;
    double d = 3.5;
}

int testClassInitializer()
{
    const(void)[] blob = typeid(InitDefaults).initializer();
    if (blob.length != __traits(classInstanceSize, InitDefaults))
        return -1;
    // Verify field default values are present in initializer bytes
    auto inst = new InitDefaults();
    int aVal = 0;
    memcpy(&aVal, cast(const(ubyte)*)blob.ptr + InitDefaults.a.offsetof, int.sizeof);
    double dVal = 0.0;
    memcpy(&dVal, cast(const(ubyte)*)blob.ptr + InitDefaults.d.offsetof, double.sizeof);
    int okA = (aVal == 0x12345678 && inst.a == 0x12345678) ? 1 : 0;
    int okD = (dVal == 3.5 && inst.d == 3.5) ? 1 : 0;
    return okA * 10 + okD; // 11
}

// ---- Bug 5: catch(Exception e) variable captured by closure ----
string delegate() makeCatchClosure()
{
    try
    {
        throw new Exception("caught_closure");
    }
    catch (Exception e)
    {
        return () => e.msg;
    }
}

int testCatchClosure()
{
    auto dg = makeCatchClosure();
    return (dg() == "caught_closure") ? 1 : 0;
}

// ---- Bug 6: Nested struct vthis & outer variable lookup ----
int testNestedStruct(int x)
{
    int factor = 3;
    struct Adder
    {
        int y;
        int compute()
        {
            return x * factor + y;
        }
    }
    Adder a1;
    a1.y = 5;
    Adder a2 = Adder(7);
    Adder* a3 = new Adder(9);
    // (10*3+5) + (10*3+7) + (10*3+9) = 35 + 37 + 39 = 111
    return a1.compute() + a2.compute() + a3.compute();
}

// ---- Bug 7: runActiveFinallies restoring unwindDepth ----
int innerReturnThrowFinally(ref int log)
{
    try
    {
        try
        {
            log += 1;
            return 99;
        }
        finally
        {
            log += 10;
            throw new Exception("from_finally");
        }
    }
    catch (Exception e)
    {
        log += 100;
        return (e.msg == "from_finally") ? 42 : -1;
    }
}

int testFinallyUnwindDepth()
{
    int log = 0;
    int r = innerReturnThrowFinally(log);
    return r * 1000 + log; // 42111
}

// ---- Bug 9 & Bug 10: SymOffExp integer cast & commutative int + ptr ----
int testSymOffAndCommPtr()
{
    int[4] arr = [11, 22, 33, 44];
    size_t addr1 = cast(size_t)&arr[0];
    int* p = arr.ptr;
    size_t addr2 = cast(size_t)p;
    int okAddr = (addr1 != 0 && addr1 == addr2) ? 1 : 0;
    int v = *(2 + arr.ptr); // 33
    return okAddr * 100 + v; // 133
}

// ---- Bug 11: ThrowExp mid-block terminator ----
int sinkInt(int x) { return x + 1; }

int testThrowExpMidBlock()
{
    int caught = 0;
    int[3] arr = [1, 2, 3];
    try { int x = 1 + throw new Exception("bin"); caught += x; }
    catch (Exception e) { caught += 1; }
    try { int x = -(cast(int)(throw new Exception("un"))); caught += x; }
    catch (Exception e) { caught += 2; }
    try { int x = sinkInt(throw new Exception("arg")); caught += x; }
    catch (Exception e) { caught += 4; }
    try { int x = arr[throw new Exception("idx")]; caught += x; }
    catch (Exception e) { caught += 8; }
    try { if (throw new Exception("cond")) caught += 99; }
    catch (Exception e) { caught += 16; }
    try { assert(throw new Exception("asrt")); }
    catch (Exception e) { caught += 32; }
    return caught; // 63
}

// ---- Bug 14: Local extern(C) declaration inside function body ----
int testLocalExternC()
{
    extern (C) size_t strlen(const(char)* s);
    return cast(int)strlen("hello_local_c"); // 13
}

// ---- Bug 15: Mangling collisions (sibling static locals, real vs double, template value args) ----
int ovRealDouble(double x) { return cast(int)(x * 10.0) + 1; }
int ovRealDouble(real x)   { return cast(int)(x * 10.0) + 2; }

struct TPt { int x; int y; }

int tmplReal(double V)() { return cast(int)(V * 10.0); }
int tmplArr(alias A)() { return A[0] + A[1]; }
int tmplStruct(alias S)() { return S.x * 10 + S.y; }
int tmplNull(alias P)()
{
    static if (is(typeof(P) == typeof(null)))
        return 7;
    else
        return cast(int)P;
}

int testMangling()
{
    int sum = 0;
    {
        static int s = 10;
        s += 1;
        sum += s; // 11
    }
    {
        static int s = 100;
        s += 2;
        sum += s; // 102
    }
    int o1 = ovRealDouble(1.0);          // 11
    int o2 = ovRealDouble(cast(real)1.0); // 12
    int r1 = tmplReal!(1.5)();           // 15
    int r2 = tmplReal!(2.5)();           // 25
    int a1 = tmplArr!([1, 2])();         // 3
    int a2 = tmplArr!([3, 4])();         // 7
    int u1 = tmplStruct!(TPt(1, 2))();   // 12
    int u2 = tmplStruct!(TPt(3, 4))();   // 34
    int n1 = tmplNull!(null)();          // 7
    int n2 = tmplNull!(5)();             // 5
    return sum + o1 + o2 + r1 + r2 + a1 + a2 + u1 + u2 + n1 + n2; // 113+23+40+10+46+12 = 244
}

// ---- Bug 16: User functions named va_start/va_arg/va_end/va_copy not hijacked ----
int va_start(int x) { return x + 1; }
int va_arg(int x)   { return x + 2; }
int va_end(int x)   { return x + 3; }
int va_copy(int a, int b) { return a + b; }

int testUserVaNames()
{
    return va_start(10) + va_arg(10) + va_end(10) + va_copy(5, 6); // 11+12+13+11 = 47
}

// ---- Bug 17: Slice boolean conversion (check .ptr, not .length) ----
int testSliceBool()
{
    string emptyNonNull = "";
    string nullStr = null;
    int r = 0;
    if (emptyNonNull) r += 1;
    if (!nullStr) r += 2;
    char[2] buf = ['a', 'b'];
    char[] zeroSlice = buf[0 .. 0];
    if (zeroSlice) r += 4;
    return r; // 7
}

// ---- Bug 18: Non-zero .init (NaN, char 0xFF, wchar/dchar 0xFFFF, union init, new T[](n), arr.length = n) ----
double gDefDouble;
float gDefFloat;
char gDefChar;
wchar gDefWchar;
dchar gDefDchar;

union InitUnion
{
    int a = 77;
    float b;
}

int testNonZeroInit()
{
    double ld;
    float lf;
    char lc;
    wchar lw;
    dchar ldc;
    InitUnion u;
    int r = 0;
    if (gDefDouble != gDefDouble && gDefFloat != gDefFloat) r += 1;
    if (gDefChar == 0xFF && gDefWchar == 0xFFFF && gDefDchar == 0xFFFF) r += 2;
    if (ld != ld && lf != lf) r += 4;
    if (lc == 0xFF && lw == 0xFFFF && ldc == 0xFFFF) r += 8;
    if (u.a == 77) r += 16;

    double[] da = new double[](3);
    char[] ca = new char[](3);
    if (da[0] != da[0] && da[2] != da[2] && ca[0] == 0xFF && ca[2] == 0xFF) r += 32;

    double[] d2;
    d2.length = 2;
    char[] c2;
    c2.length = 2;
    if (d2[1] != d2[1] && c2[1] == 0xFF) r += 64;
    return r; // 127
}

// ---- Bug 19: Narrow unsigned right-shift compound assign (byte/short >>>=) ----
int testNarrowUshrAssign()
{
    byte b = -2;
    b >>>= 1;
    short s = -2;
    s >>>= 1;
    return cast(int)b * 100000 + cast(int)s; // 12732767
}

// ---- Bug 20: Array & Struct equality (==) and float array ordering (<= / >= with NaN) ----
struct Padded
{
    byte a;
    long b;
}

int testEqAndFloatOrder()
{
    int r = 0;
    double[] pz = [+0.0];
    double[] nz = [-0.0];
    double[] na = [double.nan];
    if (pz == nz) r += 1;
    if (na != na) r += 2;

    string[] s1 = ["abc".dup, "xyz".dup];
    string[] s2 = ["abc".dup, "xyz".dup];
    if (s1 == s2) r += 4;

    Padded p1;
    Padded p2;
    ubyte* bp1 = cast(ubyte*)&p1;
    ubyte* bp2 = cast(ubyte*)&p2;
    for (size_t i = 0; i < Padded.sizeof; i++)
    {
        bp1[i] = 0xAA;
        bp2[i] = 0x55;
    }
    p1.a = 7; p1.b = 999;
    p2.a = 7; p2.b = 999;
    if (p1 == p2) r += 8;
    Padded[] pa1 = [p1];
    Padded[] pa2 = [p2];
    if (pa1 == pa2) r += 16;

    double[] one = [1.0];
    if (!(na <= one) && !(na >= one) && !(na < one) && !(na > one)) r += 32;
    if (one <= one && one >= one) r += 64;
    return r; // 127
}

// ---- Bug 21: AA custom toHash/opEquals in AA literals + -0.0/+0.0 float keys ----
struct CustomKey
{
    int id;
    int tag; // ignored by hash/equals
    size_t toHash() const nothrow @safe { return cast(size_t)(id * 31); }
    bool opEquals(const ref CustomKey rhs) const nothrow @safe { return id == rhs.id; }
}

int testAALiteralAndZeroFloat()
{
    int[CustomKey] caa = [CustomKey(1, 10): 100, CustomKey(2, 20): 200];
    int v1 = caa[CustomKey(1, 999)]; // 100
    int v2 = caa[CustomKey(2, 888)]; // 200

    double[double] faa;
    double neg0 = -0.0;
    double pos0 = +0.0;
    faa[neg0] = 5.0;
    int len1 = cast(int)faa.length; // 1
    int v3 = cast(int)faa[pos0];     // 5

    int[double] lit = [-0.0: 9];
    int v4 = lit[+0.0];              // 9
    return v1 + v2 + len1 * 10 + v3 + v4; // 324
}

// ---- Bug 22: string ~= dchar UTF-8 & wstring ~= dchar UTF-16 encoding ----
int testDcharAppend()
{
    string s = "";
    dchar c1 = 'A';
    dchar c2 = 0x00E9;
    dchar c3 = 0x20AC;
    dchar c4 = 0x1F600;
    s ~= c1;                  // 1 byte: 0x41
    s ~= c2;                  // 2 bytes: 0xC3 0xA9 ('é')
    s ~= c3;                  // 3 bytes: 0xE2 0x82 0xAC ('€')
    s ~= c4;                  // 4 bytes: 0xF0 0x9F 0x98 0x80 ('😀')
    int okUtf8 = (s.length == 10 &&
                  cast(ubyte)s[0] == 0x41 &&
                  cast(ubyte)s[1] == 0xC3 && cast(ubyte)s[2] == 0xA9 &&
                  cast(ubyte)s[3] == 0xE2 && cast(ubyte)s[4] == 0x82 && cast(ubyte)s[5] == 0xAC &&
                  cast(ubyte)s[6] == 0xF0 && cast(ubyte)s[7] == 0x9F && cast(ubyte)s[8] == 0x98 && cast(ubyte)s[9] == 0x80) ? 1 : 0;

    wstring ws = "";
    ws ~= c3;                 // BMP: 0x20AC
    ws ~= c4;                 // surrogate pair: 0xD83D 0xDE00
    int okUtf16 = (ws.length == 3 && ws[0] == 0x20AC && ws[1] == 0xD83D && ws[2] == 0xDE00) ? 1 : 0;
    return okUtf8 * 10 + okUtf16; // 11
}

// ---- Bug 23: align(N) on structs ----
align(64) struct Aligned64
{
    int v;
}

Aligned64 gAligned64;

int testAlign64()
{
    Aligned64 loc;
    loc.v = 1;
    gAligned64.v = 2;
    size_t a1 = cast(size_t)&loc;
    size_t a2 = cast(size_t)&gAligned64;
    return ((a1 % 64) == 0 ? 10 : 0) + ((a2 % 64) == 0 ? 1 : 0); // 11
}

// ---- Bug 12 (for -g debug check): function with va_list parameter ----
extern (C) int readTwoViaVaList(va_list ap)
{
    int a = core.stdc.stdarg.va_arg!int(ap);
    int b = core.stdc.stdarg.va_arg!int(ap);
    return a + b;
}

extern (C) int forwardVaList(int dummy, ...)
{
    va_list ap;
    core.stdc.stdarg.va_start(ap, dummy);
    int r = readTwoViaVaList(ap);
    core.stdc.stdarg.va_end(ap);
    return r;
}

// ---- Bug 26: NaN/Inf constants ----
int testNanInfConst()
{
    double pinf = double.infinity;
    double ninf = -double.infinity;
    double qnan = double.nan;
    int r = 0;
    if (pinf > 1e300 && ninf < -1e300 && qnan != qnan) r = 1;
    return r;
}

int main()
{
    printf("iface_tid=%d\n", testInterfacesAndTypeid());
    printf("ci_init=%d\n", testClassInitializer());
    printf("catch_cl=%d\n", testCatchClosure());
    printf("nested_st=%d\n", testNestedStruct(10));
    printf("fin_uw=%d\n", testFinallyUnwindDepth());
    printf("symoff_ptr=%d\n", testSymOffAndCommPtr());
    printf("throw_mid=%d\n", testThrowExpMidBlock());
    printf("local_c=%d\n", testLocalExternC());
    printf("mangle=%d\n", testMangling());
    printf("user_va=%d\n", testUserVaNames());
    printf("slice_bool=%d\n", testSliceBool());
    printf("nz_init=%d\n", testNonZeroInit());
    printf("ushr_ass=%d\n", testNarrowUshrAssign());
    printf("eq_fcmp=%d\n", testEqAndFloatOrder());
    printf("aa_lit_f0=%d\n", testAALiteralAndZeroFloat());
    printf("dchar_cat=%d\n", testDcharAppend());
    printf("align64=%d\n", testAlign64());
    printf("va_param=%d\n", forwardVaList(0, 17, 25));
    printf("nan_inf=%d\n", testNanInfConst());
    return 0;
}
