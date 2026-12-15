module core.time;

extern (C) nothrow @nogc long __dmd_pir_monotime_ns();

struct Duration
{
    long hnsecs;
    long total(string units)() const nothrow @nogc
    {
        static if (units == "usecs") return hnsecs / 10;
        else static if (units == "msecs") return hnsecs / 10_000;
        else static if (units == "nsecs") return hnsecs * 100;
        else return hnsecs / 10_000_000;
    }
}

struct MonoTime
{
    long _ticks;

    static MonoTime currTime() nothrow @nogc
    {
        MonoTime t;
        t._ticks = __dmd_pir_monotime_ns();
        return t;
    }

    static long ticksPerSecond() nothrow @nogc
    {
        return 1_000_000_000L;
    }

    long ticks() const nothrow @nogc
    {
        return _ticks;
    }
}
