module core.cpuid;

@safe pure nothrow @nogc:

@property bool mmx() { return false; }
@property bool sse() { return false; }
@property bool sse2() { return false; }
@property bool sse3() { return false; }
@property bool ssse3() { return false; }
@property bool sse41() { return false; }
@property bool sse42() { return false; }
@property bool avx() { return false; }
@property bool avx2() { return false; }
@property bool avx512f() { return false; }
