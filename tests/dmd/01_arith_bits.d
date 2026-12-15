module t01_arith_bits;

// Test 01: Signed/unsigned arithmetic, bitwise ops, shifts, overflow wrap, ternary, short-circuit
import core.stdc.stdio : printf;

int g_side = 0;
bool sideEffect(bool r) {
    g_side += 1;
    return r;
}

int main() {
    int a = 42, b = -7;
    printf("add=%d sub=%d mul=%d div=%d mod=%d\n", a + b, a - b, a * b, a / b, a % b);

    uint ua = 0xFFFFFFF0u, ub = 32u;
    uint wrap = ua + ub;
    printf("uwrap=%u udiv=%u umod=%u\n", wrap, ua / 16u, ua % 16u);

    uint x = 0xA5A5_1234u;
    printf("bits=%08x %08x %08x %08x\n", x & 0xFF00FF00u, x | 0x00FF0000u, x ^ 0xFFFF0000u, ~x);

    int neg = -16;
    printf("shl=%d sar=%d shr=%u\n", 3 << 4, neg >> 2, cast(uint)neg >>> 2);

    // Narrow integer compound assignments
    ushort bf = 0;
    bf |= cast(ushort)(1 << 8);
    bf |= cast(ushort)(3 << 2);
    bf &= cast(ushort)~(1 << 2);
    ubyte c = 10;
    c += 5;
    c -= 3;
    printf("narrow=%u %u\n", cast(uint)bf, cast(uint)c);

    // Short-circuit && and ||
    g_side = 0;
    bool r1 = false && sideEffect(true);
    bool r2 = true || sideEffect(false);
    bool r3 = true && sideEffect(true);
    bool r4 = false || sideEffect(false);
    printf("sc=%d %d %d %d side=%d\n", r1 ? 1 : 0, r2 ? 1 : 0, r3 ? 1 : 0, r4 ? 1 : 0, g_side);

    int t = (a > b) ? (b < 0 ? 100 : 200) : 300;
    printf("tern=%d\n", t);
    return 0;
}
