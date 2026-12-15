module core.checkedint;

nothrow @nogc pure @safe:

int adds(int x, int y, ref bool overflow)
{
    long r = cast(long)x + cast(long)y;
    if (r < int.min || r > int.max) overflow = true;
    return cast(int)r;
}

long adds(long x, long y, ref bool overflow)
{
    long r = cast(long)(cast(ulong)x + cast(ulong)y);
    if ((y > 0 && x > long.max - y) || (y < 0 && x < long.min - y)) overflow = true;
    return r;
}

uint addu(uint x, uint y, ref bool overflow)
{
    uint r = x + y;
    if (r < x) overflow = true;
    return r;
}

ulong addu(ulong x, ulong y, ref bool overflow)
{
    ulong r = x + y;
    if (r < x) overflow = true;
    return r;
}

int subs(int x, int y, ref bool overflow)
{
    long r = cast(long)x - cast(long)y;
    if (r < int.min || r > int.max) overflow = true;
    return cast(int)r;
}

long subs(long x, long y, ref bool overflow)
{
    long r = cast(long)(cast(ulong)x - cast(ulong)y);
    if ((y < 0 && x > long.max + y) || (y > 0 && x < long.min + y)) overflow = true;
    return r;
}

uint subu(uint x, uint y, ref bool overflow)
{
    uint r = x - y;
    if (x < y) overflow = true;
    return r;
}

ulong subu(ulong x, ulong y, ref bool overflow)
{
    ulong r = x - y;
    if (x < y) overflow = true;
    return r;
}

int negs(int x, ref bool overflow)
{
    if (x == int.min) overflow = true;
    return -x;
}

long negs(long x, ref bool overflow)
{
    if (x == long.min) overflow = true;
    return -x;
}

int muls(int x, int y, ref bool overflow)
{
    long r = cast(long)x * cast(long)y;
    if (r < int.min || r > int.max) overflow = true;
    return cast(int)r;
}

long muls(long x, long y, ref bool overflow)
{
    long r = cast(long)(cast(ulong)x * cast(ulong)y);
    if (x != 0 && y != 0)
    {
        if (x == long.min && y == -1) overflow = true;
        else if (r / x != y) overflow = true;
    }
    return r;
}

uint mulu(uint x, uint y, ref bool overflow)
{
    ulong r = cast(ulong)x * cast(ulong)y;
    if (r > uint.max) overflow = true;
    return cast(uint)r;
}

ulong mulu(ulong x, ulong y, ref bool overflow)
{
    ulong r = x * y;
    if (x != 0 && r / x != y) overflow = true;
    return r;
}
