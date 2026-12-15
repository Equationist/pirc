module core.bitop;

nothrow @nogc pure @safe:

int bsf(uint v)
{
    if (v == 0) return 0;
    int i = 0;
    while ((v & 1u) == 0) { v >>>= 1; i++; }
    return i;
}

int bsf(ulong v)
{
    if (v == 0) return 0;
    int i = 0;
    while ((v & 1UL) == 0) { v >>>= 1; i++; }
    return i;
}

int bsr(uint v)
{
    if (v == 0) return 0;
    int i = 31;
    while ((v & (1u << 31)) == 0) { v <<= 1; i--; }
    return i;
}

int bsr(ulong v)
{
    if (v == 0) return 0;
    int i = 63;
    while ((v & (1UL << 63)) == 0) { v <<= 1; i--; }
    return i;
}

int popcnt(uint x)
{
    int c = 0;
    while (x) { x &= x - 1; c++; }
    return c;
}

int popcnt(ulong x)
{
    int c = 0;
    while (x) { x &= x - 1; c++; }
    return c;
}

uint bswap(uint v)
{
    return ((v & 0x000000FFu) << 24) |
           ((v & 0x0000FF00u) << 8)  |
           ((v & 0x00FF0000u) >>> 8) |
           ((v & 0xFF000000u) >>> 24);
}

ulong bswap(ulong v)
{
    uint lo = cast(uint)v;
    uint hi = cast(uint)(v >>> 32);
    return (cast(ulong)bswap(lo) << 32) | cast(ulong)bswap(hi);
}

uint rol(uint v, uint n)
{
    n &= 31u;
    if (n == 0) return v;
    return (v << n) | (v >>> (32u - n));
}

ulong rol(ulong v, uint n)
{
    n &= 63u;
    if (n == 0) return v;
    return (v << n) | (v >>> (64u - n));
}

uint ror(uint v, uint n)
{
    n &= 31u;
    if (n == 0) return v;
    return (v >>> n) | (v << (32u - n));
}

ulong ror(ulong v, uint n)
{
    n &= 63u;
    if (n == 0) return v;
    return (v >>> n) | (v << (64u - n));
}

@system int bt(const size_t* p, size_t bitnum)
{
    enum bits = size_t.sizeof * 8;
    return (p[bitnum / bits] & (cast(size_t)1 << (bitnum % bits))) != 0 ? 1 : 0;
}

@system int bts(size_t* p, size_t bitnum)
{
    enum bits = size_t.sizeof * 8;
    size_t idx = bitnum / bits;
    size_t mask = cast(size_t)1 << (bitnum % bits);
    int old = (p[idx] & mask) != 0 ? 1 : 0;
    p[idx] |= mask;
    return old;
}

@system int btr(size_t* p, size_t bitnum)
{
    enum bits = size_t.sizeof * 8;
    size_t idx = bitnum / bits;
    size_t mask = cast(size_t)1 << (bitnum % bits);
    int old = (p[idx] & mask) != 0 ? 1 : 0;
    p[idx] &= ~mask;
    return old;
}

@system int btc(size_t* p, size_t bitnum)
{
    enum bits = size_t.sizeof * 8;
    size_t idx = bitnum / bits;
    size_t mask = cast(size_t)1 << (bitnum % bits);
    int old = (p[idx] & mask) != 0 ? 1 : 0;
    p[idx] ^= mask;
    return old;
}
