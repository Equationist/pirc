// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT
//
// Deterministic PIR v1.0.0 HIR text emitter for dmd-pir.
module pir_writer;

import core.stdc.stdio;
import core.stdc.stdlib;
import core.stdc.string;

struct PirBuf
{
    char* data;
    size_t len;
    size_t cap;

    void ensure(size_t extra)
    {
        if (len + extra + 1 <= cap)
            return;
        size_t ncap = cap < 256 ? 256 : cap;
        while (ncap < len + extra + 1)
            ncap = ncap * 2;
        char* p = cast(char*)realloc(data, ncap);
        if (!p)
        {
            fprintf(stderr, "dmd-pir: out of memory\n");
            exit(1);
        }
        data = p;
        cap = ncap;
    }

    void putChar(char c)
    {
        ensure(1);
        data[len] = c;
        len += 1;
        data[len] = 0;
    }

    void putStr(const(char)* s)
    {
        if (!s)
            return;
        size_t n = strlen(s);
        if (n == 0)
            return;
        ensure(n);
        memcpy(data + len, s, n);
        len += n;
        data[len] = 0;
    }

    void putSlice(const(char)[] s)
    {
        if (s.length == 0)
            return;
        ensure(s.length);
        memcpy(data + len, s.ptr, s.length);
        len += s.length;
        data[len] = 0;
    }

    void putBytes(const(char)* s, size_t n)
    {
        if (!s || n == 0)
            return;
        ensure(n);
        memcpy(data + len, s, n);
        len += n;
        data[len] = 0;
    }

    void putInt(long v)
    {
        char[32] tmp;
        int n = snprintf(tmp.ptr, tmp.length, "%lld", v);
        if (n > 0)
            putBytes(tmp.ptr, cast(size_t)n);
    }

    void putUInt(ulong v)
    {
        char[32] tmp;
        int n = snprintf(tmp.ptr, tmp.length, "%llu", v);
        if (n > 0)
            putBytes(tmp.ptr, cast(size_t)n);
    }

    void putHexU64(ulong v)
    {
        char[32] tmp;
        int n = snprintf(tmp.ptr, tmp.length, "0x%llx", v);
        if (n > 0)
            putBytes(tmp.ptr, cast(size_t)n);
    }

    void putFloat32Bits(float fv)
    {
        uint bits = *cast(uint*)&fv;
        char[32] tmp;
        int n = snprintf(tmp.ptr, tmp.length, "f32:0x%08x", bits);
        if (n > 0)
            putBytes(tmp.ptr, cast(size_t)n);
    }

    void putFloat64Bits(double dv)
    {
        ulong bits = *cast(ulong*)&dv;
        char[32] tmp;
        int n = snprintf(tmp.ptr, tmp.length, "f64:0x%016llx", bits);
        if (n > 0)
            putBytes(tmp.ptr, cast(size_t)n);
    }

    void putDouble(double v)
    {
        // Guard NaN and +/-Inf with lossless IEEE-754 hex bits
        ulong bits = *cast(ulong*)&v;
        if ((bits & 0x7FF0000000000000UL) == 0x7FF0000000000000UL)
        {
            putFloat64Bits(v);
            return;
        }
        char[64] tmp;
        int n = snprintf(tmp.ptr, tmp.length, "%.17g", v);
        if (n <= 0)
        {
            putStr("0.0");
            return;
        }
        bool hasDotOrExp = false;
        for (int i = 0; i < n; i++)
        {
            if (tmp[i] == '.' || tmp[i] == 'e' || tmp[i] == 'E')
            {
                hasDotOrExp = true;
                break;
            }
        }
        putBytes(tmp.ptr, cast(size_t)n);
        if (!hasDotOrExp)
            putStr(".0");
    }

    void putNl()
    {
        putChar('\n');
    }

    void putReg(int r)
    {
        putStr("%v");
        putInt(cast(long)r);
    }

    void putLbl(int l)
    {
        putChar('L');
        putInt(cast(long)l);
    }

    void putPirSym(const(char)* name)
    {
        putChar('@');
        if (!name || name[0] == 0)
        {
            putStr("_anon");
            return;
        }
        bool simple = (name[0] >= 'a' && name[0] <= 'z') ||
                      (name[0] >= 'A' && name[0] <= 'Z') ||
                      name[0] == '_';
        if (simple)
        {
            for (size_t i = 1; name[i] != 0; i++)
            {
                char c = name[i];
                if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || c == '_'))
                {
                    simple = false;
                    break;
                }
            }
        }
        if (simple)
            putStr(name);
        else
            putPirEscapedStr(name);
    }

    void putPirEscapedStr(const(char)* s)
    {
        if (!s)
        {
            putStr("\"\"");
            return;
        }
        putPirEscapedBytes(cast(const(ubyte)*)s, strlen(s));
    }

    void putPirEscapedBytes(const(ubyte)* p, size_t n)
    {
        putChar('"');
        for (size_t i = 0; i < n; i++)
        {
            ubyte c = p[i];
            if (c >= 0x20 && c <= 0x7E && c != '"' && c != '\\')
            {
                putChar(cast(char)c);
            }
            else if (c == '\n')
            {
                putStr("\\n");
            }
            else if (c == '\r')
            {
                putStr("\\r");
            }
            else if (c == '\t')
            {
                putStr("\\t");
            }
            else if (c == '\\')
            {
                putStr("\\\\");
            }
            else if (c == '"')
            {
                putStr("\\\"");
            }
            else
            {
                putStr("\\x");
                ubyte hi = cast(ubyte)((c >> 4) & 0xF);
                ubyte lo = cast(ubyte)(c & 0xF);
                putChar(cast(char)(hi < 10 ? ('0' + hi) : ('a' + hi - 10)));
                putChar(cast(char)(lo < 10 ? ('0' + lo) : ('a' + lo - 10)));
            }
        }
        putChar('"');
    }

    void reset()
    {
        len = 0;
        if (data)
            data[0] = 0;
    }

    void destroy()
    {
        if (data)
            free(data);
        data = null;
        len = 0;
        cap = 0;
    }
}

struct StrSetEntry
{
    char* key;
    size_t keyLen;
    char* decl;
    size_t declLen;
    int id;
}

ulong strSetHashKey(const(char)* k, size_t klen)
{
    ulong h = 14695981039346656037UL;
    const(ubyte)* p = cast(const(ubyte)*)k;
    for (size_t i = 0; i < klen; i++)
    {
        h = h ^ cast(ulong)p[i];
        h = h * 1099511628211UL;
    }
    return h;
}

struct StrSet
{
    StrSetEntry* items;
    size_t len;
    size_t cap;
    size_t* buckets; // stores (index + 1), 0 = empty
    size_t bucketCap;

    void rehash(size_t ncap)
    {
        size_t* nb = cast(size_t*)calloc(ncap, size_t.sizeof);
        if (!nb)
        {
            fprintf(stderr, "dmd-pir: out of memory\n");
            exit(1);
        }
        size_t mask = ncap - 1;
        for (size_t i = 0; i < len; i++)
        {
            ulong h = strSetHashKey(items[i].key, items[i].keyLen);
            size_t slot = cast(size_t)h & mask;
            while (nb[slot] != 0)
                slot = (slot + 1) & mask;
            nb[slot] = i + 1;
        }
        if (buckets)
            free(buckets);
        buckets = nb;
        bucketCap = ncap;
    }

    int find(const(char)* k, size_t klen)
    {
        if (len == 0 || bucketCap == 0)
            return -1;
        ulong h = strSetHashKey(k, klen);
        size_t mask = bucketCap - 1;
        size_t slot = cast(size_t)h & mask;
        while (buckets[slot] != 0)
        {
            size_t idx = buckets[slot] - 1;
            if (items[idx].keyLen == klen && (klen == 0 || memcmp(items[idx].key, k, klen) == 0))
                return cast(int)idx;
            slot = (slot + 1) & mask;
        }
        return -1;
    }

    int findStr(const(char)* k)
    {
        if (!k)
            return -1;
        return find(k, strlen(k));
    }

    bool contains(const(char)* k)
    {
        return findStr(k) >= 0;
    }

    int add(const(char)* k, size_t klen, const(char)* decl, size_t dlen, int id)
    {
        int ex = find(k, klen);
        if (ex >= 0)
            return items[ex].id;
        if (len >= cap)
        {
            size_t ncap = cap < 64 ? 64 : cap * 2;
            items = cast(StrSetEntry*)realloc(items, ncap * StrSetEntry.sizeof);
            cap = ncap;
        }
        if ((len + 1) * 2 >= bucketCap)
        {
            size_t nbcap = bucketCap < 128 ? 128 : bucketCap * 2;
            rehash(nbcap);
        }
        char* kc = cast(char*)malloc(klen + 1);
        if (klen > 0 && k)
            memcpy(kc, k, klen);
        kc[klen] = 0;
        char* dc = null;
        if (decl && dlen > 0)
        {
            dc = cast(char*)malloc(dlen + 1);
            memcpy(dc, decl, dlen);
            dc[dlen] = 0;
        }
        size_t idx = len;
        items[idx].key = kc;
        items[idx].keyLen = klen;
        items[idx].decl = dc;
        items[idx].declLen = dlen;
        items[idx].id = id;
        len += 1;

        ulong h = strSetHashKey(kc, klen);
        size_t mask = bucketCap - 1;
        size_t slot = cast(size_t)h & mask;
        while (buckets[slot] != 0)
            slot = (slot + 1) & mask;
        buckets[slot] = idx + 1;
        return id;
    }

    int addStr(const(char)* k, const(char)* decl, int id)
    {
        size_t kl = k ? strlen(k) : 0;
        size_t dl = decl ? strlen(decl) : 0;
        return add(k, kl, decl, dl, id);
    }
}

struct PirModule
{
    const(char)* targetTriple;
    bool emitDebug;

    PirBuf typeBuf;
    PirBuf dbgBuf;
    PirBuf dataBuf;
    PirBuf funcBuf;

    StrSet definedSyms;
    StrSet externFuncs;
    StrSet externGlobals;
    StrSet sigs;
    StrSet strPool;
    StrSet filePool;
    int nextSigId;
    int nextStrId;
    int nextAnonId;
    int nextFileId;
    int nextDbgId;

    void init(const(char)* triple)
    {
        targetTriple = triple;
        emitDebug = false;
        nextSigId = 1;
        nextStrId = 1;
        nextAnonId = 1;
        nextFileId = 0;
        nextDbgId = 1;
        // Standard D slice C-ABI struct type for extern(C) slice params (e.g. _d_assert)
        typeBuf.putStr(".type @__d_slice, struct\n    .field i64\n    .field ptr\n.endtype\n");
    }

    int internFile(const(char)* path)
    {
        const(char)* p = (path && path[0] != 0) ? path : "<unknown>";
        int ex = filePool.findStr(p);
        if (ex >= 0)
            return filePool.items[ex].id;
        int id = nextFileId;
        nextFileId += 1;
        filePool.addStr(p, p, id);
        return id;
    }

    void initDebug(int optLevel, const(char)* firstFile)
    {
        emitDebug = true;
        internFile(firstFile ? firstFile : "<unknown>");
        dbgBuf.putStr(".dbg_cu !cu0, producer=\"dmd-pir (DMD v2.114.0)\", lang=\"d\", dir=\".\", opt=");
        dbgBuf.putInt(cast(long)optLevel);
        dbgBuf.putNl();
        dbgBuf.putStr(".dbg_base !t_bool, name=\"bool\", bits=8, enc=bool\n");
        dbgBuf.putStr(".dbg_base !t_i8, name=\"byte\", bits=8, enc=signed\n");
        dbgBuf.putStr(".dbg_base !t_u8, name=\"ubyte\", bits=8, enc=unsigned\n");
        dbgBuf.putStr(".dbg_base !t_char, name=\"char\", bits=8, enc=utf\n");
        dbgBuf.putStr(".dbg_base !t_i16, name=\"short\", bits=16, enc=signed\n");
        dbgBuf.putStr(".dbg_base !t_u16, name=\"ushort\", bits=16, enc=unsigned\n");
        dbgBuf.putStr(".dbg_base !t_wchar, name=\"wchar\", bits=16, enc=utf\n");
        dbgBuf.putStr(".dbg_base !t_i32, name=\"int\", bits=32, enc=signed\n");
        dbgBuf.putStr(".dbg_base !t_u32, name=\"uint\", bits=32, enc=unsigned\n");
        dbgBuf.putStr(".dbg_base !t_dchar, name=\"dchar\", bits=32, enc=utf\n");
        dbgBuf.putStr(".dbg_base !t_i64, name=\"long\", bits=64, enc=signed\n");
        dbgBuf.putStr(".dbg_base !t_u64, name=\"ulong\", bits=64, enc=unsigned\n");
        dbgBuf.putStr(".dbg_base !t_f32, name=\"float\", bits=32, enc=float\n");
        dbgBuf.putStr(".dbg_base !t_f64, name=\"double\", bits=64, enc=float\n");
        dbgBuf.putStr(".dbg_base !t_ptr, name=\"void*\", bits=64, enc=address\n");
    }

    void markDefined(const(char)* name)
    {
        definedSyms.addStr(name, null, 1);
    }

    bool isDefined(const(char)* name)
    {
        return definedSyms.contains(name);
    }

    void addExternFunc(const(char)* name, const(char)* fullDecl)
    {
        if (isDefined(name))
            return;
        externFuncs.addStr(name, fullDecl, 1);
    }

    void addExternGlobal(const(char)* name, const(char)* fullDecl)
    {
        if (isDefined(name))
            return;
        externGlobals.addStr(name, fullDecl, 1);
    }

    int internSig(const(char)* sigText)
    {
        int ex = sigs.findStr(sigText);
        if (ex >= 0)
            return sigs.items[ex].id;
        int id = nextSigId;
        nextSigId += 1;
        sigs.addStr(sigText, sigText, id);
        return id;
    }

    int internString(const(ubyte)* bytes, size_t n, int elemWidth)
    {
        // Key includes elemWidth + raw bytes so char/wchar/dchar literals never collide
        size_t totalBytes = n * cast(size_t)elemWidth;
        PirBuf key;
        key.putInt(cast(long)elemWidth);
        key.putChar(':');
        if (totalBytes > 0 && bytes)
            key.putBytes(cast(const(char)*)bytes, totalBytes);
        int ex = strPool.find(key.data, key.len);
        if (ex >= 0)
        {
            key.destroy();
            return strPool.items[ex].id;
        }
        int id = nextStrId;
        nextStrId += 1;
        strPool.add(key.data, key.len, null, 0, id);
        key.destroy();

        dataBuf.putStr(".rodata @__d_str_");
        dataBuf.putInt(cast(long)id);
        dataBuf.putStr(", align ");
        dataBuf.putInt(cast(long)elemWidth);
        dataBuf.putNl();
        if (elemWidth == 1)
        {
            dataBuf.putStr("    .bytes ");
            if (totalBytes > 0 && bytes)
            {
                dataBuf.putPirEscapedBytes(bytes, totalBytes);
                dataBuf.putStr(", 0\n");
            }
            else
            {
                dataBuf.putStr("0\n");
            }
        }
        else if (elemWidth == 2)
        {
            if (totalBytes > 0 && bytes)
            {
                dataBuf.putStr("    .bytes ");
                dataBuf.putPirEscapedBytes(bytes, totalBytes);
                dataBuf.putNl();
            }
            dataBuf.putStr("    .i16 0\n");
        }
        else
        {
            if (totalBytes > 0 && bytes)
            {
                dataBuf.putStr("    .bytes ");
                dataBuf.putPirEscapedBytes(bytes, totalBytes);
                dataBuf.putNl();
            }
            dataBuf.putStr("    .i32 0\n");
        }
        dataBuf.putStr(".enddata\n");
        return id;
    }

    int internCString(const(char)* s)
    {
        size_t n = s ? strlen(s) : 0;
        return internString(cast(const(ubyte)*)s, n, 1);
    }

    bool writeToFile(const(char)* path)
    {
        FILE* f = fopen(path, "wb");
        if (!f)
        {
            fprintf(stderr, "dmd-pir: cannot open output file '%s'\n", path);
            return false;
        }
        PirBuf outb;
        outb.putStr("; Generated by dmd-pir (DMD v2.114.0 -> PIR v1.0.0 HIR)\n");
        outb.putStr(".target \"");
        outb.putStr(targetTriple);
        outb.putStr("\"\n");

        for (size_t i = 0; i < filePool.len; i++)
        {
            outb.putStr(".file ");
            outb.putInt(cast(long)filePool.items[i].id);
            outb.putStr(", ");
            outb.putPirEscapedBytes(cast(const(ubyte)*)filePool.items[i].key, filePool.items[i].keyLen);
            outb.putNl();
        }
        outb.putNl();

        if (typeBuf.len > 0)
        {
            outb.putBytes(typeBuf.data, typeBuf.len);
            outb.putNl();
        }

        for (size_t i = 0; i < sigs.len; i++)
        {
            outb.putStr(".sig @__sig_");
            outb.putInt(cast(long)sigs.items[i].id);
            outb.putChar(' ');
            outb.putBytes(sigs.items[i].decl, sigs.items[i].declLen);
            outb.putNl();
        }
        if (sigs.len > 0)
            outb.putNl();

        if (dbgBuf.len > 0)
        {
            outb.putBytes(dbgBuf.data, dbgBuf.len);
            outb.putNl();
        }

        for (size_t i = 0; i < externGlobals.len; i++)
        {
            if (isDefined(externGlobals.items[i].key))
                continue;
            outb.putBytes(externGlobals.items[i].decl, externGlobals.items[i].declLen);
            outb.putNl();
        }
        for (size_t i = 0; i < externFuncs.len; i++)
        {
            if (isDefined(externFuncs.items[i].key))
                continue;
            outb.putBytes(externFuncs.items[i].decl, externFuncs.items[i].declLen);
            outb.putNl();
        }
        if (externFuncs.len > 0 || externGlobals.len > 0)
            outb.putNl();

        if (dataBuf.len > 0)
        {
            outb.putBytes(dataBuf.data, dataBuf.len);
            outb.putNl();
        }

        if (funcBuf.len > 0)
        {
            outb.putBytes(funcBuf.data, funcBuf.len);
        }

        size_t written = fwrite(outb.data, 1, outb.len, f);
        fclose(f);
        bool ok = (written == outb.len);
        outb.destroy();
        return ok;
    }
}
