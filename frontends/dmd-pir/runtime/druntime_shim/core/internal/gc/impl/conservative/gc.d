module core.internal.gc.impl.conservative.gc;

import core.gc.gcinterface : GC, BlkInfo, Stats, ProfileStats, Root, Range, RootIterator, RangeIterator;
import core.stdc.stdlib : c_malloc = malloc, c_calloc = calloc, c_realloc = realloc, c_free = free;
import core.thread.threadbase : ThreadBase;

class ConservativeGC : GC
{
    this() nothrow {}
    void enable() {}
    void disable() {}
    void collect() nothrow {}
    void minimize() nothrow {}
    uint getAttr(void* p) nothrow { return 0; }
    uint setAttr(void* p, uint mask) nothrow { return 0; }
    uint clrAttr(void* p, uint mask) nothrow { return 0; }
    void* malloc(size_t size, uint bits, const TypeInfo ti) nothrow { return c_malloc(size ? size : 1); }
    BlkInfo qalloc(size_t size, uint bits, scope const TypeInfo ti) nothrow { BlkInfo b; b.base = c_malloc(size ? size : 1); b.size = size; b.attr = bits; return b; }
    void* calloc(size_t size, uint bits, const TypeInfo ti) nothrow { return c_calloc(1, size ? size : 1); }
    void* realloc(void* p, size_t size, uint bits, const TypeInfo ti) nothrow { return c_realloc(p, size); }
    size_t extend(void* p, size_t minsize, size_t maxsize, const TypeInfo ti) nothrow { return 0; }
    size_t reserve(size_t size) nothrow { return 0; }
    void free(void* p) nothrow { c_free(p); }
    void* addrOf(void* p) nothrow { return p; }
    size_t sizeOf(void* p) nothrow { return 0; }
    BlkInfo query(void* p) nothrow { BlkInfo b; return b; }
    Stats stats() nothrow { Stats s; return s; }
    ProfileStats profileStats() nothrow { ProfileStats s; return s; }
    void addRoot(void* p) nothrow @nogc {}
    void removeRoot(void* p) nothrow @nogc {}
    RootIterator rootIter() @nogc { return null; }
    void addRange(void* p, size_t sz, const TypeInfo ti = null) nothrow @nogc {}
    void removeRange(void* p) nothrow @nogc {}
    RangeIterator rangeIter() @nogc { return null; }
    void runFinalizers(const scope void[] segment) nothrow {}
    bool inFinalizer() nothrow @nogc @safe { return false; }
    ulong allocatedInCurrentThread() nothrow { return 0; }
    void[] getArrayUsed(void* ptr, bool atomic = false) nothrow { return null; }
    bool expandArrayUsed(void[] slice, size_t newUsed, bool atomic = false) nothrow @safe { return false; }
    size_t reserveArrayCapacity(void[] slice, size_t request, bool atomic = false) nothrow @safe { return 0; }
    bool shrinkArrayUsed(void[] slice, size_t existingUsed, bool atomic = false) nothrow { return false; }
    void initThread(ThreadBase thread) nothrow @nogc {}
    void cleanupThread(ThreadBase thread) nothrow @nogc {}
}
