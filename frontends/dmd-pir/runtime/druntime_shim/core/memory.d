module core.memory;

extern (C) nothrow @nogc pure
{
    pragma(mangle, "malloc") void* _gc_malloc(size_t sz);
    pragma(mangle, "calloc") void* _gc_calloc(size_t n, size_t sz);
    pragma(mangle, "realloc") void* _gc_realloc(void* p, size_t sz);
    pragma(mangle, "free") void _gc_free(void* p);
}

struct GC
{
    enum BlkAttr : uint
    {
        NONE       = 0x00,
        FINALIZE   = 0x01,
        NO_SCAN    = 0x02,
        NO_MOVE    = 0x04,
        APPENDABLE = 0x08,
        NO_INTERIOR = 0x10,
    }

    struct BlkInfo
    {
        void* base;
        size_t size;
        uint attr;
    }

    struct Stats
    {
        size_t usedSize;
        size_t freeSize;
        size_t allocatedInCurrentThread;
    }

    struct ProfileStats
    {
        size_t numCollections;
        long totalCollectionTime;
        long totalPauseTime;
        long maxCollectionTime;
        long maxPauseTime;
    }

    static void* malloc(size_t sz, uint ba = 0, const TypeInfo ti = null) pure nothrow @nogc
    {
        return _gc_malloc(sz ? sz : 1);
    }

    static void* calloc(size_t sz, uint ba = 0, const TypeInfo ti = null) pure nothrow @nogc
    {
        return _gc_calloc(1, sz ? sz : 1);
    }

    static void* realloc(void* p, size_t sz, uint ba = 0, const TypeInfo ti = null) pure nothrow @nogc
    {
        return _gc_realloc(p, sz);
    }

    static void free(void* p) pure nothrow @nogc
    {
        _gc_free(p);
    }

    static void disable() nothrow @nogc {}
    static void enable() nothrow @nogc {}
    static void collect() nothrow @nogc {}
    static void minimize() nothrow @nogc {}
    static void addRange(const void* p, size_t sz, const TypeInfo ti = null) nothrow @nogc {}
    static void removeRange(const void* p) nothrow @nogc {}
    static void addRoot(const void* p) nothrow @nogc {}
    static void removeRoot(const void* p) nothrow @nogc {}
    static Stats stats() nothrow @nogc { Stats s; return s; }
    static ProfileStats profileStats() nothrow @nogc { ProfileStats s; return s; }
}
