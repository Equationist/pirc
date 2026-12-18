// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT
//
// Minimal portable object.d for dmd-pir (DMD v2.114.0 frontend + PIR runtime).
module object;

version (D_LP64)
{
    alias size_t = ulong;
    alias ptrdiff_t = long;
}
else
{
    alias size_t = uint;
    alias ptrdiff_t = int;
}

alias sizediff_t = ptrdiff_t;
alias hash_t = size_t;
alias equals_t = bool;

alias string = immutable(char)[];
alias wstring = immutable(wchar)[];
alias dstring = immutable(dchar)[];

alias noreturn = typeof(*null);

extern (C) nothrow @nogc
{
    void* _d_newclass(const ClassInfo ci) pure;
    void* _d_allocmemory(size_t sz) pure;
    pragma(mangle, "_d_arraycatnTX")
    void* __pir_rt_arraycatnTX(size_t elemSize, size_t count, const void* slices) pure;
    pragma(mangle, "_d_arrayappendcTX")
    void* __pir_rt_arrayappendcTX(size_t elemSize, void* arrPtr, size_t n) pure;
    pragma(mangle, "_d_arraysetlengthT")
    void* __pir_rt_arraysetlengthT(size_t elemSize, size_t newLen, void* arrPtr) pure;
    void* _d_arraydup(size_t elemSize, const void* ptr, size_t len) pure;
    int   _d_arrayeq(size_t elemSize, const void* a, size_t alen, const void* b, size_t blen) pure;
    int   _d_arraycmp(size_t elemSize, const void* a, size_t alen, const void* b, size_t blen) pure;
    void* _d_dynamic_cast(void* obj, const void* target) pure;
    void* _d_interface_cast(void* obj, const void* target) pure;
    noreturn _d_assert(string file, uint line) pure;
    noreturn _d_assert_msg(string msg, string file, uint line) pure;
    noreturn _d_arraybounds(string file, uint line) pure;
    noreturn _d_switch_error(string file, uint line) pure;
    noreturn _d_throw(Object obj);
    void* _d_aa_new(size_t keySize, size_t valSize, int keyKind) pure;
    void* _d_aa_get(void** aa, const void* key, size_t keySize, size_t valSize, int keyKind) pure;
    void* _d_aa_in(void* aa, const void* key, size_t keySize, int keyKind) pure;
    int   _d_aa_del(void* aa, const void* key, size_t keySize, int keyKind) pure;
    void* _d_aa_get_ex(void** aa, const void* key, size_t keySize, size_t valSize, int keyKind,
                       const void* hfn, const void* efn) pure;
    void* _d_aa_in_ex(void* aa, const void* key, size_t keySize, int keyKind,
                      const void* hfn, const void* efn) pure;
    int   _d_aa_del_ex(void* aa, const void* key, size_t keySize, int keyKind,
                       const void* hfn, const void* efn) pure;
    size_t _d_aa_len(void* aa) pure;
    void  _d_aa_keys(void* aa, size_t keySize, void* outSlice) pure;
    void  _d_aa_values(void* aa, size_t valSize, void* outSlice) pure;
    int   _d_aa_iter(void* aa, size_t* idx, void** outKey, void** outVal) pure;
}

class Object
{
    void* __monitor;

    string toString()
    {
        return "object.Object";
    }

    size_t toHash() @trusted nothrow
    {
        return cast(size_t)cast(void*)this;
    }

    int opCmp(Object o)
    {
        if (this is o) return 0;
        return cast(size_t)cast(void*)this < cast(size_t)cast(void*)o ? -1 : 1;
    }

    bool opEquals(Object o)
    {
        return this is o;
    }

    interface Monitor
    {
        void lock();
        void unlock();
    }
}

bool opEquals(Object lhs, Object rhs)
{
    if (lhs is rhs) return true;
    if (lhs is null || rhs is null) return false;
    return lhs.opEquals(rhs);
}

bool opEquals(const Object lhs, const Object rhs)
{
    return opEquals(cast()lhs, cast()rhs);
}

struct Interface
{
    TypeInfo_Class classinfo;
    void*[] vtbl;
    size_t offset;
}

struct OffsetTypeInfo
{
    size_t offset;
    TypeInfo ti;
}

class TypeInfo
{
    size_t getHash(scope const void* p) @trusted nothrow const { return 0; }
    bool equals(in void* p1, in void* p2) const { return p1 == p2; }
    int compare(in void* p1, in void* p2) const { return 0; }
    @property size_t tsize() nothrow pure const @safe @nogc { return 0; }
    void swap(void* p1, void* p2) const {}
    @property const(TypeInfo) next() nothrow pure const @nogc { return null; }
    const(void)[] initializer() nothrow pure const @safe @nogc { return null; }
    @property uint flags() nothrow pure const @safe @nogc { return 0; }
    const(OffsetTypeInfo)[] offTi() const { return null; }
    void destroy(void* p) const {}
    void postblit(void* p) const {}
    @property size_t talign() nothrow pure const @safe @nogc { return tsize; }
}

class TypeInfo_Class : TypeInfo
{
    ubyte[] m_init;
    string name;
    void*[] vtbl;
    Interface[] interfaces;
    TypeInfo_Class base;
    void* destructor;
    void function(Object) classInvariant;
    uint m_flags;
    void* deallocator;
    OffsetTypeInfo[] m_offTi;
    void function(Object) defaultConstructor;
    immutable(void)* m_RTInfo;

    override const(void)[] initializer() nothrow pure const @safe @nogc { return m_init; }
}

alias ClassInfo = TypeInfo_Class;

class TypeInfo_Interface : TypeInfo
{
    TypeInfo_Class info;
}

class TypeInfo_Struct : TypeInfo
{
    string name;
    void[] m_init;
    size_t function(in void*) xtoHash;
    bool function(in void*, in void*) xopEquals;
    int function(in void*, in void*) xopCmp;
    string function(in void*) xtoString;
    uint m_flags;
    void function(void*) xdtor;
    void function(void*) xpostblit;
    uint m_align;
    immutable(void)* m_RTInfo;
}

class TypeInfo_AssociativeArray : TypeInfo
{
    TypeInfo value;
    TypeInfo key;
    TypeInfo entry;
    size_t function(in void*) xtoHash;
    bool function(in void*, in void*) xopEqual;

    static struct Entry(K, V)
    {
        K key;
        V value;
    }

    static size_t aaGetHash(K, V)(in void* p)
    {
        return 0;
    }

    static bool aaOpEqual(K, V)(in void* a, in void* b)
    {
        return a == b;
    }
}

class TypeInfo_Const : TypeInfo { TypeInfo base; }
class TypeInfo_Invariant : TypeInfo_Const {}
class TypeInfo_Shared : TypeInfo_Const {}
class TypeInfo_Inout : TypeInfo_Const {}
class TypeInfo_Pointer : TypeInfo { TypeInfo m_next; }
class TypeInfo_Array : TypeInfo { TypeInfo value; }
class TypeInfo_StaticArray : TypeInfo { TypeInfo value; size_t len; }
class TypeInfo_Enum : TypeInfo { TypeInfo base; string name; void[] m_init; }
class TypeInfo_Function : TypeInfo { TypeInfo next_; string deco; }
class TypeInfo_Delegate : TypeInfo { TypeInfo next_; string deco; }
class TypeInfo_Tuple : TypeInfo { TypeInfo[] elements; }
class TypeInfo_Vector : TypeInfo { TypeInfo base; }

struct ModuleInfo
{
    uint _flags;
    uint _index;
}

class Throwable : Object
{
    interface TraceInfo
    {
        int opApply(scope int delegate(ref const(char[]))) const;
        int opApply(scope int delegate(ref size_t, ref const(char[]))) const;
        string toString() const;
    }

    string msg;
    string file;
    size_t line;
    TraceInfo info;
    Throwable next;

    @nogc @safe pure nothrow this(string msg, Throwable nextIn = null)
    {
        this.msg = msg;
        this.next = nextIn;
    }

    @nogc @safe pure nothrow this(string msg, string file, size_t line, Throwable nextIn = null)
    {
        this.msg = msg;
        this.file = file;
        this.line = line;
        this.next = nextIn;
    }

    override string toString()
    {
        return msg;
    }
}

class Exception : Throwable
{
    @nogc @safe pure nothrow this(string msg, string file = __FILE__, size_t line = __LINE__, Throwable nextIn = null)
    {
        super(msg, file, line, nextIn);
    }

    @nogc @safe pure nothrow this(string msg, Throwable nextIn, string file = __FILE__, size_t line = __LINE__)
    {
        super(msg, file, line, nextIn);
    }
}

class Error : Throwable
{
    @nogc @safe pure nothrow this(string msg, Throwable nextIn = null)
    {
        super(msg, nextIn);
    }

    @nogc @safe pure nothrow this(string msg, string file, size_t line, Throwable nextIn = null)
    {
        super(msg, file, line, nextIn);
    }
}

@property T[] dup(T)(const(T)[] a) @trusted pure nothrow
{
    if (a.length == 0) return null;
    auto p = cast(T*)_d_arraydup(T.sizeof, a.ptr, a.length);
    return p[0 .. a.length];
}

@property immutable(T)[] idup(T)(const(T)[] a) @trusted pure nothrow
{
    if (a.length == 0) return null;
    auto p = cast(immutable(T)*)_d_arraydup(T.sizeof, a.ptr, a.length);
    return p[0 .. a.length];
}

size_t hashOf(T)(auto ref const T val, size_t seed = 0) nothrow
{
    static if (is(T == U[], U))
    {
        size_t h = seed ^ 2166136261u;
        const(ubyte)* p = cast(const(ubyte)*)val.ptr;
        size_t n = val.length * U.sizeof;
        for (size_t i = 0; i < n; i++)
        {
            h ^= p[i];
            h *= 16777619u;
        }
        return h;
    }
    else
    {
        size_t h = seed ^ 2166136261u;
        const(ubyte)* p = cast(const(ubyte)*)&val;
        for (size_t i = 0; i < T.sizeof; i++)
        {
            h ^= p[i];
            h *= 16777619u;
        }
        return h;
    }
}

void destroy(bool initialize = true, T)(ref T obj)
{
    static if (is(T == struct))
    {
        static if (initialize)
            obj = T.init;
    }
    else static if (is(T == class) || is(T == interface))
    {
        static if (initialize)
            obj = null;
    }
    else
    {
        static if (initialize)
            obj = T.init;
    }
}

template RTInfo(T)
{
    enum RTInfo = null;
}

template RTInfoImpl(size_t[] pointerBitmap)
{
    immutable size_t[pointerBitmap.length] RTInfoImpl = pointerBitmap;
}

bool __equals(T1, T2)(scope const T1[] lhs, scope const T2[] rhs)
{
    if (lhs.length != rhs.length)
        return false;
    for (size_t i = 0; i < lhs.length; i++)
    {
        if (lhs[i] != rhs[i])
            return false;
    }
    return true;
}

auto __cmp(T1, T2)(scope const T1[] lhs, scope const T2[] rhs) @safe pure nothrow @nogc
{
    size_t n = lhs.length < rhs.length ? lhs.length : rhs.length;
    static if (is(immutable(T1) == immutable(float)) || is(immutable(T1) == immutable(double)) || is(immutable(T1) == immutable(real)) ||
               is(immutable(T2) == immutable(float)) || is(immutable(T2) == immutable(double)) || is(immutable(T2) == immutable(real)))
    {
        for (size_t i = 0; i < n; i++)
        {
            if (lhs[i] < rhs[i]) return -1.0f;
            if (lhs[i] > rhs[i]) return 1.0f;
            if (lhs[i] != rhs[i]) return float.nan;
        }
        if (lhs.length < rhs.length) return -1.0f;
        if (lhs.length > rhs.length) return 1.0f;
        return 0.0f;
    }
    else
    {
        for (size_t i = 0; i < n; i++)
        {
            if (lhs[i] < rhs[i]) return -1;
            if (lhs[i] > rhs[i]) return 1;
        }
        if (lhs.length < rhs.length) return -1;
        if (lhs.length > rhs.length) return 1;
        return 0;
    }
}

int __switch(T, caseLabels...)(const scope T[] condition) pure nothrow @safe @nogc
{
    static if (caseLabels.length == 0)
    {
        return int.min;
    }
    else
    {
        foreach (i, lbl; caseLabels)
        {
            if (condition.length == lbl.length && __cmp(condition, lbl) == 0)
                return cast(int)i;
        }
        return int.min;
    }
}

void __switch_error(string file = __FILE__, size_t line = __LINE__) @trusted pure nothrow @nogc
{
    _d_switch_error(file, cast(uint)line);
}

void _d_arraybounds_slice(string file, uint line, size_t lower, size_t upper, size_t length) @trusted pure nothrow @nogc
{
    _d_arraybounds(file, line);
}

void _d_arraybounds_index(string file, uint line, size_t index, size_t length) @trusted pure nothrow @nogc
{
    _d_arraybounds(file, line);
}

extern (C) void _d_assertp(immutable(char)* file, uint line) pure nothrow @nogc;

// Minimal template hooks that DMD semantic lowering may look up in object.d
T _d_newclassT(T)() @trusted pure nothrow if (is(T == class))
{
    return cast(T)_d_newclass(typeid(T));
}

T _d_newThrowable(T)() @trusted pure nothrow if (is(T : Throwable))
{
    return cast(T)_d_newclass(typeid(T));
}

void _d_delThrowable(Throwable t) @trusted nothrow @nogc {}

To _d_cast(To, From)(From obj) @trusted pure nothrow @nogc
{
    if (obj is null)
        return null;
    static if (is(From == interface))
        return cast(To)_d_interface_cast(cast(void*)obj, cast(const void*)typeid(To));
    else
        return cast(To)_d_dynamic_cast(cast(void*)obj, cast(const void*)typeid(To));
}

T* _d_newitemT(T)() @trusted pure nothrow
{
    void* p = _d_allocmemory(T.sizeof ? T.sizeof : 1);
    T tmp = T.init;
    _pir_copy_bytes(p, cast(const(void)*)&tmp, T.sizeof);
    return cast(T*)p;
}

T* _d_newitemU(T)() @trusted pure nothrow
{
    return cast(T*)_d_allocmemory(T.sizeof ? T.sizeof : 1);
}

T[] _d_newarrayU(T)(size_t length, bool isShared = false) @trusted pure nothrow
{
    size_t sz = length * T.sizeof;
    T* p = cast(T*)_d_allocmemory(sz ? sz : 1);
    return p[0 .. length];
}

T[] _d_newarrayT(T)(size_t length, bool isShared = false) @trusted pure nothrow
{
    T[] res = _d_newarrayU!T(length, isShared);
    static if (!__traits(isZeroInit, T))
    {
        T initVal = T.init;
        ubyte* dst = cast(ubyte*)res.ptr;
        for (size_t i = 0; i < length; i++)
            _pir_copy_bytes(dst + i * T.sizeof, cast(const(void)*)&initVal, T.sizeof);
    }
    return res;
}

T[] _d_newarrayiT(T)(size_t length, bool isShared = false) @trusted pure nothrow
{
    return _d_newarrayT!T(length, isShared);
}

TTo[] __ArrayCast(TFrom, TTo)(return scope TFrom[] from) @nogc pure nothrow @trusted
{
    const fromSize = from.length * TFrom.sizeof;
    const toLength = fromSize / TTo.sizeof;
    if ((fromSize % TTo.sizeof) != 0)
        _d_arraybounds("arraycast", 0);
    return (cast(TTo*)from.ptr)[0 .. toLength];
}

bool _xopEquals(in void*, in void*)
{
    return false;
}

bool _xopCmp(in void*, in void*)
{
    return false;
}

void* _d_arrayliteralTX(T)(size_t length) @trusted pure nothrow
{
    size_t sz = length * T.sizeof;
    return _d_allocmemory(sz ? sz : 1);
}

ref Tarr _d_arrayappendcTX(Tarr : T[], T)(return ref scope Tarr px, size_t n) @trusted
{
    __pir_rt_arrayappendcTX(T.sizeof, cast(void*)&px, n);
    return px;
}

private void _pir_copy_bytes(void* dst, const(void)* src, size_t n) @trusted nothrow @nogc pure
{
    ubyte* d = cast(ubyte*)dst;
    const(ubyte)* s = cast(const(ubyte)*)src;
    for (size_t i = 0; i < n; i++)
        d[i] = s[i];
}

ref Tarr _d_arrayappendT(Tarr : T[], T)(return ref scope Tarr x, scope Tarr y) @trusted
{
    size_t oldLen = x.length;
    _d_arrayappendcTX(x, y.length);
    if (y.length)
        _pir_copy_bytes(cast(void*)(cast(ubyte*)x.ptr + oldLen * T.sizeof), cast(const(void)*)y.ptr, y.length * T.sizeof);
    return x;
}

Tret _d_arraycatnTX(Tret : Tret_El[], Tret_El, Tarr...)(auto ref Tarr froms) @trusted
{
    size_t total = 0;
    foreach (f; froms)
    {
        static if (is(typeof(f) : const(Tret_El)[]))
        {
            total += f.length;
        }
        else
        {
            total += 1;
        }
    }
    ubyte* p = cast(ubyte*)_d_allocmemory(total ? total * Tret_El.sizeof : 1);
    size_t pos = 0;
    foreach (f; froms)
    {
        static if (is(typeof(f) : const(Tret_El)[]))
        {
            if (f.length)
            {
                _pir_copy_bytes(p + pos * Tret_El.sizeof, cast(const(void)*)f.ptr, f.length * Tret_El.sizeof);
                pos += f.length;
            }
        }
        else
        {
            Tret_El tmp = cast(Tret_El)f;
            _pir_copy_bytes(p + pos * Tret_El.sizeof, cast(const(void)*)&tmp, Tret_El.sizeof);
            pos += 1;
        }
    }
    return (cast(Tret_El*)p)[0 .. total];
}

size_t _d_arraysetlengthT(Tarr : T[], T)(return ref scope Tarr arr, size_t newlength) @trusted
{
    size_t oldLen = arr.length;
    __pir_rt_arraysetlengthT(T.sizeof, newlength, cast(void*)&arr);
    static if (!__traits(isZeroInit, T))
    {
        if (newlength > oldLen)
        {
            T initVal = T.init;
            ubyte* dst = cast(ubyte*)arr.ptr;
            for (size_t i = oldLen; i < newlength; i++)
                _pir_copy_bytes(dst + i * T.sizeof, cast(const(void)*)&initVal, T.sizeof);
        }
    }
    return arr.length;
}

private int _pir_aa_key_kind(K)() @safe pure nothrow @nogc
{
    static if (is(K == E[], E))
        return cast(int)(E.sizeof > 0 ? E.sizeof : 1);
    else static if (is(K == const(E[]), E))
        return cast(int)(E.sizeof > 0 ? E.sizeof : 1);
    else static if (is(K == immutable(E[]), E))
        return cast(int)(E.sizeof > 0 ? E.sizeof : 1);
    else static if (is(K == inout(E[]), E))
        return cast(int)(E.sizeof > 0 ? E.sizeof : 1);
    else static if (is(immutable(K) == immutable(float)))
        return -4;
    else static if (is(immutable(K) == immutable(double)) || is(immutable(K) == immutable(real)))
        return -8;
    else
        return 0;
}

private K _pir_aa_norm_key(K)(K k) @safe pure nothrow @nogc
{
    static if (is(immutable(K) == immutable(float)) ||
               is(immutable(K) == immutable(double)) ||
               is(immutable(K) == immutable(real)))
    {
        if (k == 0)
            return cast(K)0.0;
    }
    return k;
}

void* _d_assocarrayliteralTX(K, V)(K[] keys, V[] vals) @trusted
{
    int kk = _pir_aa_key_kind!K();
    void* aa = _d_aa_new(K.sizeof, V.sizeof, kk);
    for (size_t i = 0; i < keys.length; i++)
    {
        K k = _pir_aa_norm_key!K(keys[i]);
        static if (is(K == struct) && __traits(hasMember, K, "toHash") && __traits(hasMember, K, "opEquals"))
            void* slot = _d_aa_get_ex(&aa, cast(const void*)&k, K.sizeof, V.sizeof, kk, cast(const void*)&_pir_aa_hash_cb!K, cast(const void*)&_pir_aa_eq_cb!K);
        else
            void* slot = _d_aa_get(&aa, cast(const void*)&k, K.sizeof, V.sizeof, kk);
        _pir_copy_bytes(slot, cast(const void*)&vals[i], V.sizeof);
    }
    return aa;
}

private extern (C) size_t _pir_aa_hash_cb(K)(const(void)* p) @trusted
{
    return (*cast(const(K)*)p).toHash();
}

private extern (C) int _pir_aa_eq_cb(K)(const(void)* a, const(void)* b) @trusted
{
    // `_d_aa_*_ex` passes `(entry.key, lookup_key)`; D 2.099+ druntime
    // (dlang issue 22717) expects `lookup_key == entry.key`.
    return ((*cast(const(K)*)b) == (*cast(const(K)*)a)) ? 1 : 0;
}

V* _d_aaGetY(K, V, T : V1[K1], K1, V1, K2)(auto ref scope T aa, auto ref K2 key, out bool found) @trusted
{
    int kk = _pir_aa_key_kind!K();
    K k = _pir_aa_norm_key!K(cast(K)key);
    void* raw = *cast(void**)&aa;
    static if (is(K == struct) && __traits(hasMember, K, "toHash") && __traits(hasMember, K, "opEquals"))
    {
        void* existing = _d_aa_in_ex(raw, cast(const void*)&k, K.sizeof, kk, cast(const void*)&_pir_aa_hash_cb!K, cast(const void*)&_pir_aa_eq_cb!K);
        found = (existing !is null);
        void* vp = _d_aa_get_ex(cast(void**)&aa, cast(const void*)&k, K.sizeof, V.sizeof, kk, cast(const void*)&_pir_aa_hash_cb!K, cast(const void*)&_pir_aa_eq_cb!K);
        return cast(V*)vp;
    }
    else
    {
        void* existing = _d_aa_in(raw, cast(const void*)&k, K.sizeof, kk);
        found = (existing !is null);
        void* vp = _d_aa_get(cast(void**)&aa, cast(const void*)&k, K.sizeof, V.sizeof, kk);
        return cast(V*)vp;
    }
}

V* _d_aaGetRvalueX(K, V, K2)(inout V[K] aa, auto ref scope K2 key) @trusted
{
    int kk = _pir_aa_key_kind!K();
    K k = _pir_aa_norm_key!K(cast(K)key);
    void* raw = *cast(void**)&aa;
    static if (is(K == struct) && __traits(hasMember, K, "toHash") && __traits(hasMember, K, "opEquals"))
        return cast(V*)_d_aa_in_ex(raw, cast(const void*)&k, K.sizeof, kk, cast(const void*)&_pir_aa_hash_cb!K, cast(const void*)&_pir_aa_eq_cb!K);
    else
        return cast(V*)_d_aa_in(raw, cast(const void*)&k, K.sizeof, kk);
}

V* _d_aaIn(T : V[K], K, V, K2)(inout T a, auto ref scope K2 key) @trusted
{
    int kk = _pir_aa_key_kind!K();
    K k = _pir_aa_norm_key!K(cast(K)key);
    void* raw = *cast(void**)&a;
    static if (is(K == struct) && __traits(hasMember, K, "toHash") && __traits(hasMember, K, "opEquals"))
        return cast(V*)_d_aa_in_ex(raw, cast(const void*)&k, K.sizeof, kk, cast(const void*)&_pir_aa_hash_cb!K, cast(const void*)&_pir_aa_eq_cb!K);
    else
        return cast(V*)_d_aa_in(raw, cast(const void*)&k, K.sizeof, kk);
}

bool _d_aaDel(T : V[K], K, V, K2)(T a, auto ref K2 key) @trusted
{
    int kk = _pir_aa_key_kind!K();
    K k = _pir_aa_norm_key!K(cast(K)key);
    void* raw = *cast(void**)&a;
    static if (is(K == struct) && __traits(hasMember, K, "toHash") && __traits(hasMember, K, "opEquals"))
        return _d_aa_del_ex(raw, cast(const void*)&k, K.sizeof, kk, cast(const void*)&_pir_aa_hash_cb!K, cast(const void*)&_pir_aa_eq_cb!K) != 0;
    else
        return _d_aa_del(raw, cast(const void*)&k, K.sizeof, kk) != 0;
}

V[K] _d_aaNew(K, V)() @trusted
{
    int kk = _pir_aa_key_kind!K();
    void* aa = _d_aa_new(K.sizeof, V.sizeof, kk);
    return *cast(V[K]*)&aa;
}

size_t _d_aaLen(K, V)(inout V[K] a) @trusted nothrow
{
    void* raw = *cast(void**)&a;
    return _d_aa_len(raw);
}

bool _d_aaEqual(T : V[K], K, V)(T a, T b) @trusted
{
    void* ra = *cast(void**)&a;
    void* rb = *cast(void**)&b;
    if (ra is rb) return true;
    size_t la = _d_aa_len(ra);
    if (la != _d_aa_len(rb)) return false;
    if (la == 0) return true;
    size_t idx = 0;
    void* kp = null;
    void* vp = null;
    while (_d_aa_iter(ra, &idx, &kp, &vp) != 0)
    {
        K k = *cast(K*)kp;
        V* bp = _d_aaIn(b, k);
        if (bp is null) return false;
        if (*cast(V*)vp != *bp) return false;
    }
    return true;
}

int _d_aaApply(K, V, DG)(inout V[K] a, DG dg) @trusted
{
    void* raw = *cast(void**)&a;
    size_t idx = 0;
    void* kp = null;
    void* vp = null;
    while (_d_aa_iter(raw, &idx, &kp, &vp) != 0)
    {
        int r = dg(*cast(V*)vp);
        if (r != 0) return r;
    }
    return 0;
}

int _d_aaApply2(K, V, DG)(inout V[K] a, DG dg) @trusted
{
    void* raw = *cast(void**)&a;
    size_t idx = 0;
    void* kp = null;
    void* vp = null;
    while (_d_aa_iter(raw, &idx, &kp, &vp) != 0)
    {
        int r = dg(*cast(K*)kp, *cast(V*)vp);
        if (r != 0) return r;
    }
    return 0;
}

void clear(T : V[K], K, V)(T aa) @trusted
{
    void* raw = *cast(void**)&aa;
    if (!raw) return;
    int kk = _pir_aa_key_kind!K();
    size_t idx = 0;
    void* kp = null;
    void* vp = null;
    while (_d_aa_iter(raw, &idx, &kp, &vp) != 0)
    {
        static if (is(K == struct) && __traits(hasMember, K, "toHash") && __traits(hasMember, K, "opEquals"))
            _d_aa_del_ex(raw, kp, K.sizeof, kk, cast(const void*)&_pir_aa_hash_cb!K, cast(const void*)&_pir_aa_eq_cb!K);
        else
            _d_aa_del(raw, kp, K.sizeof, kk);
    }
}

void __ArrayDtor(T)(scope T[] a) @trusted
{
    static if (__traits(hasMember, T, "__xdtor"))
    {
        foreach_reverse (ref e; a)
            e.__xdtor();
    }
}

size_t reserve(T)(ref T[] arr, size_t newcapacity) @trusted pure nothrow
{
    return arr.length;
}

size_t capacity(T)(const(T)[] arr) @trusted pure nothrow
{
    return arr.length;
}

T _d_pow(T, U)(T base, U exp) @safe pure nothrow @nogc
{
    static if (is(T : real) && !is(T : ulong))
    {
        import core.stdc.math : pow;
        return () @trusted { return cast(T)pow(cast(double)base, cast(double)exp); }();
    }
    else
    {
        static if (is(U == byte) || is(U == short) || is(U == int) || is(U == long))
        {
            if (exp < 0)
                return cast(T)0;
        }
        T result = cast(T)1;
        T b = base;
        ulong e = cast(ulong)exp;
        while (e > 0)
        {
            if (e & 1)
                result *= b;
            b *= b;
            e >>= 1;
        }
        return result;
    }
}

void onRangeError(string file = __FILE__, size_t line = __LINE__) @trusted nothrow @nogc
{
    _d_arraybounds(file, cast(uint)line);
}
