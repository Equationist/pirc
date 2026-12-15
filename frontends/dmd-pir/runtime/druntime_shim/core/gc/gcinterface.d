module core.gc.gcinterface;

import core.memory : MemGC = GC;
import core.thread.threadbase : ThreadBase;

alias BlkInfo = MemGC.BlkInfo;
alias Stats = MemGC.Stats;
alias ProfileStats = MemGC.ProfileStats;

struct Root { void* proot; alias proot this; }
struct Range { void* pbot; void* ptop; TypeInfo ti; }
alias RootIterator = int delegate(ref Root) nothrow;
alias RangeIterator = int delegate(ref Range) nothrow;

interface GC
{
    void enable();
    void disable();
    void collect() nothrow;
    void minimize() nothrow;
    uint getAttr(void* p) nothrow;
    uint setAttr(void* p, uint mask) nothrow;
    uint clrAttr(void* p, uint mask) nothrow;
    void* malloc(size_t size, uint bits, const TypeInfo ti) nothrow;
    BlkInfo qalloc(size_t size, uint bits, scope const TypeInfo ti) nothrow;
    void* calloc(size_t size, uint bits, const TypeInfo ti) nothrow;
    void* realloc(void* p, size_t size, uint bits, const TypeInfo ti) nothrow;
    size_t extend(void* p, size_t minsize, size_t maxsize, const TypeInfo ti) nothrow;
    size_t reserve(size_t size) nothrow;
    void free(void* p) nothrow;
    void* addrOf(void* p) nothrow;
    size_t sizeOf(void* p) nothrow;
    BlkInfo query(void* p) nothrow;
    Stats stats() nothrow;
    ProfileStats profileStats() nothrow;
    void addRoot(void* p) nothrow @nogc;
    void removeRoot(void* p) nothrow @nogc;
    RootIterator rootIter() @nogc;
    void addRange(void* p, size_t sz, const TypeInfo ti = null) nothrow @nogc;
    void removeRange(void* p) nothrow @nogc;
    RangeIterator rangeIter() @nogc;
    void runFinalizers(const scope void[] segment) nothrow;
    bool inFinalizer() nothrow @nogc @safe;
    ulong allocatedInCurrentThread() nothrow;
    void[] getArrayUsed(void* ptr, bool atomic = false) nothrow;
    bool expandArrayUsed(void[] slice, size_t newUsed, bool atomic = false) nothrow @safe;
    size_t reserveArrayCapacity(void[] slice, size_t request, bool atomic = false) nothrow @safe;
    bool shrinkArrayUsed(void[] slice, size_t existingUsed, bool atomic = false) nothrow;
    void initThread(ThreadBase thread) nothrow @nogc;
    void cleanupThread(ThreadBase thread) nothrow @nogc;
}
