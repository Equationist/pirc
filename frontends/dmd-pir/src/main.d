// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT
//
// dmd-pir: Zero-upstream-edits DMD v2.114.0 D2 frontend -> PIR v1.0.0 HIR compiler.
module main;

import core.stdc.stdio;
import core.stdc.stdlib;
import core.stdc.string;
import core.sys.posix.sys.stat;
import core.sys.posix.unistd;

import dmd.astenums;
import dmd.cond;
import dmd.dmodule;
import dmd.dsymbol;
import dmd.dsymbolsem;
import dmd.escape;
import dmd.expression;
import dmd.globals;
import dmd.hdrgen;
import dmd.id;
import dmd.identifier;
import dmd.location;
import dmd.mtype;
import dmd.objc;
import dmd.root.ctfloat;
import dmd.common.outbuffer;
import dmd.root.rmem;
import dmd.semantic2;
import dmd.semantic3;
import dmd.target;
import dmd.typesem;

import pir_codegen;
import pir_types;
import pir_writer;

extern (C)
{
    int __dmd_pir_run_process(const(char)** argv);
    int __dmd_pir_run_process_capture(const(char)** argv, char* outBuf, size_t outCap, size_t* outLen);
    int __dmd_pir_mkdtemp(const(char)* prefix, char* outBuf, size_t outCap);
}

bool createTempDir(char* buf, size_t bufLen)
{
    return __dmd_pir_mkdtemp("dmd_pir_", buf, bufLen) == 0;
}

int runProcess(const(char)** argv)
{
    return __dmd_pir_run_process(argv);
}

struct CliOptions
{
    const(char)*[256] inputs;
    size_t nInputs;

    const(char)*[64] impPaths;
    size_t nImpPaths;

    const(char)*[32] fileImpPaths;
    size_t nFileImpPaths;

    const(char)*[64] versions;
    size_t nVersions;

    const(char)*[32] libs;
    size_t nLibs;

    const(char)* outPath;
    const(char)* targetTriple;
    const(char)* pircPath;
    const(char)* optFlag;

    bool emitPir;
    bool dumpAst;
    bool verifyHir;
    bool runInterp;
    bool emitAsm;
    bool compileOnly;
    bool debugInfo;
    bool noDruntime;
}

void printUsage()
{
    printf("Usage: dmd-pir [options] <file.d>...\n");
    printf("Options:\n");
    printf("  -o <path>          Output file path\n");
    printf("  --emit-pir         Emit PIR v1.0.0 HIR text\n");
    printf("  --dump-ast         Pretty-print post-semantic3 DMD AST\n");
    printf("  --verify-hir       Emit PIR and verify with pirc --verify-hir\n");
    printf("  --interp           Execute via pirc --interp (pure-PIR runtime)\n");
    printf("  -S, --emit-asm     Emit target assembly via pirc\n");
    printf("  -c                 Emit object file via pirc\n");
    printf("  -O0, -O1, -O2, -O3 Optimization level (default -O0)\n");
    printf("  --target=<triple>  Target triple (e.g. aarch64-apple-darwin, x86_64-unknown-linux-gnu)\n");
    printf("  -I<dir>            Add module import search path\n");
    printf("  -J<dir>            Add string import (`import(\"file\")`) search path\n");
    printf("  -version=<id>      Define version identifier\n");
    printf("  -l<lib>            Link additional library\n");
    printf("  -g, --debug        Enable debug info\n");
    printf("  --pirc=<path>      Path to pirc binary\n");
    printf("  --no-druntime      Do not add built-in druntime_shim import path\n");
    printf("  -h, --help         Show this help\n");
}

bool fileExists(const(char)* path)
{
    if (!path)
        return false;
    stat_t st;
    return stat(path, &st) == 0;
}

void copyStrField(char* dst, size_t cap, const(char)* src)
{
    if (!dst || cap == 0)
        return;
    if (!src)
    {
        dst[0] = 0;
        return;
    }
    size_t n = strlen(src);
    if (n >= cap)
        n = cap - 1;
    if (n > 0)
        memcpy(dst, src, n);
    dst[n] = 0;
}

char* pathJoin(const(char)* a, const(char)* b)
{
    size_t la = strlen(a);
    size_t lb = strlen(b);
    char* outp = cast(char*)malloc(la + lb + 2);
    memcpy(outp, a, la);
    if (la > 0 && a[la - 1] != '/')
    {
        outp[la] = '/';
        memcpy(outp + la + 1, b, lb + 1);
    }
    else
    {
        memcpy(outp + la, b, lb + 1);
    }
    return outp;
}

char* dirNameOf(const(char)* path)
{
    const(char)* last = strrchr(path, '/');
    if (!last)
    {
        char* d = cast(char*)malloc(2);
        d[0] = '.';
        d[1] = 0;
        return d;
    }
    size_t n = cast(size_t)(last - path);
    if (n == 0) n = 1;
    char* d = cast(char*)malloc(n + 1);
    memcpy(d, path, n);
    d[n] = 0;
    return d;
}

void ensureDirRecursive(const(char)* path)
{
    if (!path || path[0] == 0)
        return;
    char[4096] tmp;
    copyStrField(tmp.ptr, tmp.length, path);
    size_t len = strlen(tmp.ptr);
    while (len > 1 && tmp[len - 1] == '/')
    {
        len -= 1;
        tmp[len] = 0;
    }
    for (size_t i = 1; i < len; i++)
    {
        if (tmp[i] == '/')
        {
            tmp[i] = 0;
            mkdir(tmp.ptr, 0x1ED); // 0755
            tmp[i] = '/';
        }
    }
    mkdir(tmp.ptr, 0x1ED);
}

char* detectFrontendDir(const(char)* argv0)
{
    if (fileExists("frontends/dmd-pir/runtime/dmd_pir_rt.c"))
    {
        char* r = cast(char*)malloc(18);
        strcpy(r, "frontends/dmd-pir");
        return r;
    }
    if (fileExists("runtime/dmd_pir_rt.c"))
    {
        char* r = cast(char*)malloc(2);
        strcpy(r, ".");
        return r;
    }
    char* d0 = dirNameOf(argv0);
    // bin/dmd-pir -> .. ; build/boot/dmd_pir_s1 -> ../..
    char* p1 = pathJoin(d0, "..");
    char* probe1 = pathJoin(p1, "runtime/dmd_pir_rt.c");
    if (fileExists(probe1))
    {
        free(probe1);
        free(d0);
        return p1;
    }
    free(probe1);
    free(p1);
    char* p2 = pathJoin(d0, "../..");
    char* probe2 = pathJoin(p2, "runtime/dmd_pir_rt.c");
    if (fileExists(probe2))
    {
        free(probe2);
        free(d0);
        return p2;
    }
    free(probe2);
    free(p2);
    return d0;
}

char* detectRepoRoot(const(char)* feDir)
{
    if (fileExists("runtime/pir_rt.c"))
    {
        char* r = cast(char*)malloc(2);
        strcpy(r, ".");
        return r;
    }
    char* p = pathJoin(feDir, "../..");
    return p;
}

const(char)* resolvePircPath(const(char)* explicitPirc, const(char)* repoRoot)
{
    if (explicitPirc && explicitPirc[0] != 0)
        return explicitPirc;
    const(char)* envPirc = getenv("PIRC");
    if (envPirc && envPirc[0] != 0)
        return envPirc;
    if (repoRoot && repoRoot[0] != 0)
    {
        char* p1 = pathJoin(repoRoot, "build/pirc");
        if (fileExists(p1))
            return p1;
        free(p1);
        char* p2 = pathJoin(repoRoot, "build/pirc-san");
        if (fileExists(p2))
            return p2;
        free(p2);
    }
    return "pirc";
}

bool queryTargetInfo(const(char)* pirc, const(char)* reqTriple, ref TargetInfo outInfo)
{
    memset(&outInfo, 0, TargetInfo.sizeof);
    outInfo.ptrBytes = 8;
    outInfo.isBigEndian = false;

    char[256] tgtFlag;
    const(char)*[4] qargs;
    size_t nq = 0;
    qargs[nq++] = pirc;
    if (reqTriple && reqTriple[0] != 0)
    {
        snprintf(tgtFlag.ptr, tgtFlag.length, "--target=%s", reqTriple);
        qargs[nq++] = tgtFlag.ptr;
    }
    qargs[nq++] = "--print-target-info";
    qargs[nq] = null;

    char[4096] outBuf;
    size_t outLen = 0;
    int rc = __dmd_pir_run_process_capture(qargs.ptr, outBuf.ptr, outBuf.length, &outLen);
    if (rc != 0)
    {
        fprintf(stderr, "dmd-pir: failed to query '%s --print-target-info' (exit %d)\n", pirc, rc);
        return false;
    }

    char* p = outBuf.ptr;
    while (p && *p != 0)
    {
        char* nl = strchr(p, '\n');
        if (nl)
            *nl = 0;
        size_t llen = strlen(p);
        if (llen > 0 && p[llen - 1] == '\r')
            p[llen - 1] = 0;
        char* eq = strchr(p, '=');
        if (eq)
        {
            *eq = 0;
            const(char)* k = p;
            const(char)* v = eq + 1;
            if (strcmp(k, "triple") == 0)
                copyStrField(outInfo.triple.ptr, outInfo.triple.length, v);
            else if (strcmp(k, "arch") == 0)
                copyStrField(outInfo.arch.ptr, outInfo.arch.length, v);
            else if (strcmp(k, "os") == 0)
                copyStrField(outInfo.os.ptr, outInfo.os.length, v);
            else if (strcmp(k, "pal") == 0)
                copyStrField(outInfo.pal.ptr, outInfo.pal.length, v);
            else if (strcmp(k, "rt_pal") == 0)
                copyStrField(outInfo.rtPal.ptr, outInfo.rtPal.length, v);
            else if (strcmp(k, "ptr_bytes") == 0)
                outInfo.ptrBytes = atoi(v);
            else if (strcmp(k, "endian") == 0)
                outInfo.isBigEndian = (strcmp(v, "big") == 0);
        }
        if (!nl)
            break;
        p = nl + 1;
    }
    if (outInfo.triple[0] == 0 || outInfo.arch[0] == 0 || outInfo.os[0] == 0)
    {
        fprintf(stderr, "dmd-pir: malformed --print-target-info output from '%s'\n", pirc);
        return false;
    }
    return true;
}

void removePredefVersionIdent(const(char)* ident)
{
    if (!ident)
        return;
    Identifier id = Identifier.idPool(ident, cast(uint)strlen(ident));
    size_t i = 0;
    while (i < global.versionids.length)
    {
        if (global.versionids[i] is id)
            global.versionids.remove(i);
        else
            i += 1;
    }
}

void appendMacosArchFlags(ref TargetInfo tinfo, const(char)** argv, ref size_t argc)
{
    if (strcmp(tinfo.os.ptr, "macos") != 0)
        return;
    if (strcmp(tinfo.arch.ptr, "x86_64") == 0)
    {
        argv[argc++] = "-arch";
        argv[argc++] = "x86_64";
    }
    else if (strcmp(tinfo.arch.ptr, "aarch64") == 0)
    {
        argv[argc++] = "-arch";
        argv[argc++] = "arm64";
    }
}

bool compileRtObjAtomic(const(char)* cc, const(char)* cacheDir, const(char)* rtSrc,
                        const(char)* hdrDep, const(char)* stem, ref TargetInfo tinfo,
                        char* outObj, size_t outSz)
{
    ensureDirRecursive(cacheDir);

    char[128] safeTriple;
    size_t ti = 0;
    for (size_t i = 0; tinfo.triple[i] != 0 && ti + 1 < safeTriple.length; i++)
    {
        char c = tinfo.triple[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_';
        safeTriple[ti++] = ok ? c : '_';
    }
    safeTriple[ti] = 0;

    int on = snprintf(outObj, outSz, "%s/%s_%s.o", cacheDir, stem, safeTriple.ptr);
    if (on <= 0 || cast(size_t)on >= outSz)
        return false;

    stat_t srcSt;
    if (stat(rtSrc, &srcSt) != 0)
    {
        fprintf(stderr, "dmd-pir: runtime source not found at '%s'\n", rtSrc);
        return false;
    }
    long latestMtime = srcSt.st_mtime;
    if (hdrDep && hdrDep[0] != 0)
    {
        stat_t hdrSt;
        if (stat(hdrDep, &hdrSt) == 0 && hdrSt.st_mtime > latestMtime)
            latestMtime = hdrSt.st_mtime;
    }

    stat_t objSt;
    if (stat(outObj, &objSt) == 0 && objSt.st_mtime >= latestMtime)
        return true;

    char[4096] tmpObj;
    int tn = snprintf(tmpObj.ptr, tmpObj.length, "%s.tmp.%d", outObj, getpid());
    if (tn <= 0 || cast(size_t)tn >= tmpObj.length)
        return false;

    const(char)*[16] cargs;
    size_t nc = 0;
    cargs[nc++] = cc;
    cargs[nc++] = "-std=c99";
    cargs[nc++] = "-O2";
    cargs[nc++] = "-c";
    appendMacosArchFlags(tinfo, cargs.ptr, nc);
    cargs[nc++] = rtSrc;
    cargs[nc++] = "-o";
    cargs[nc++] = tmpObj.ptr;
    cargs[nc] = null;

    if (runProcess(cargs.ptr) != 0)
    {
        unlink(tmpObj.ptr);
        return false;
    }
    if (rename(tmpObj.ptr, outObj) != 0)
    {
        unlink(tmpObj.ptr);
        return false;
    }
    return true;
}

ubyte[] readSourceFile(const(char)* path)
{
    FILE* f = fopen(path, "rb");
    if (!f)
    {
        fprintf(stderr, "dmd-pir: cannot read input file '%s'\n", path);
        return null;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0)
    {
        fclose(f);
        return null;
    }
    size_t usz = cast(size_t)sz;
    // DMD lexer requires 4 trailing zero sentinel bytes after src.length
    ubyte* buf = cast(ubyte*)malloc(usz + 4);
    if (!buf)
    {
        fclose(f);
        return null;
    }
    size_t got = usz > 0 ? fread(buf, 1, usz, f) : 0;
    fclose(f);
    buf[got] = 0;
    buf[got + 1] = 0;
    buf[got + 2] = 0;
    buf[got + 3] = 0;
    return buf[0 .. got];
}

char* stripExtAndDir(const(char)* path)
{
    const(char)* base = strrchr(path, '/');
    base = base ? base + 1 : path;
    const(char)* dot = strrchr(base, '.');
    size_t n = dot ? cast(size_t)(dot - base) : strlen(base);
    if (n == 0)
    {
        char* r = cast(char*)malloc(5);
        strcpy(r, "main");
        return r;
    }
    char* r = cast(char*)malloc(n + 1);
    memcpy(r, base, n);
    r[n] = 0;
    return r;
}

bool appendInterpRuntimeDedup(const(char)* srcPath, const(char)* dstPath, ref PirModule mod)
{
    FILE* sf = fopen(srcPath, "rb");
    if (!sf)
        return false;
    FILE* df = fopen(dstPath, "ab");
    if (!df)
    {
        fclose(sf);
        return false;
    }
    char[1024] line;
    while (true)
    {
        size_t len = 0;
        int ch = 0;
        while (len + 1 < line.length)
        {
            ch = fgetc(sf);
            if (ch == EOF)
                break;
            line[len++] = cast(char)ch;
            if (ch == '\n')
                break;
        }
        if (len == 0)
            break;
        line[len] = 0;

        bool skip = false;
        const(char)* pfx = ".proc extern @";
        size_t pfxLen = 14;
        if (len > pfxLen && strncmp(line.ptr, pfx, pfxLen) == 0)
        {
            size_t sStart = pfxLen;
            size_t sEnd = sStart;
            while (sEnd < len && line[sEnd] != ' ' && line[sEnd] != '\t' &&
                   line[sEnd] != '(' && line[sEnd] != '\n' && line[sEnd] != '\r')
            {
                sEnd += 1;
            }
            if (sEnd > sStart)
            {
                char[256] sym;
                size_t slen = sEnd - sStart;
                if (slen >= sym.length)
                    slen = sym.length - 1;
                memcpy(sym.ptr, line.ptr + sStart, slen);
                sym[slen] = 0;
                if (mod.isDefined(sym.ptr) || mod.externFuncs.contains(sym.ptr))
                    skip = true;
            }
        }
        if (!skip)
            fwrite(line.ptr, 1, len, df);
    }
    fclose(sf);
    fclose(df);
    return true;
}

extern (C) int fgetc(FILE* stream);

bool isStdOrRuntimeImport(Module m)
{
    if (!m || !m.md)
        return false;
    if (m.md.packages.length > 0)
    {
        const(char)* p0 = m.md.packages[0].toChars();
        if (strcmp(p0, "core") == 0)
            return true;
    }
    else if (m.md.id)
    {
        if (strcmp(m.md.id.toChars(), "object") == 0)
            return true;
    }
    return false;
}

void topoSortModulesDfs(size_t idx, Module* rawMods, size_t nRaw,
                        ubyte* state, Module* sorted, ref size_t nSorted)
{
    if (state[idx] != 0)
        return;
    state[idx] = 1; // visiting (breaks import cycles)
    Module m = rawMods[idx];
    if (m)
    {
        for (size_t ai = 0; ai < m.aimports.length; ai++)
        {
            Module imp = m.aimports[ai];
            if (!imp)
                continue;
            for (size_t j = 0; j < nRaw; j++)
            {
                if (rawMods[j] is imp)
                {
                    if (state[j] == 0)
                        topoSortModulesDfs(j, rawMods, nRaw, state, sorted, nSorted);
                    break;
                }
            }
        }
    }
    state[idx] = 2; // done
    sorted[nSorted] = m;
    nSorted += 1;
}

extern (C) int main(int argc, char** argv)
{
    CliOptions opts;
    opts.optFlag = "-O0";
    opts.targetTriple = null;

    for (int i = 1; i < argc; i++)
    {
        const(char)* a = argv[i];
        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0)
        {
            printUsage();
            return 0;
        }
        else if (strcmp(a, "--emit-pir") == 0)
        {
            opts.emitPir = true;
        }
        else if (strcmp(a, "--dump-ast") == 0)
        {
            opts.dumpAst = true;
        }
        else if (strcmp(a, "--verify-hir") == 0)
        {
            opts.verifyHir = true;
        }
        else if (strcmp(a, "--interp") == 0)
        {
            opts.runInterp = true;
        }
        else if (strcmp(a, "-S") == 0 || strcmp(a, "--emit-asm") == 0)
        {
            opts.emitAsm = true;
        }
        else if (strcmp(a, "-c") == 0)
        {
            opts.compileOnly = true;
        }
        else if (strcmp(a, "-g") == 0 || strcmp(a, "--debug") == 0)
        {
            opts.debugInfo = true;
        }
        else if (strcmp(a, "--no-druntime") == 0)
        {
            opts.noDruntime = true;
        }
        else if (strcmp(a, "-O0") == 0 || strcmp(a, "-O1") == 0 ||
                 strcmp(a, "-O2") == 0 || strcmp(a, "-O3") == 0)
        {
            opts.optFlag = a;
        }
        else if (strcmp(a, "-o") == 0 && i + 1 < argc)
        {
            i += 1;
            opts.outPath = argv[i];
        }
        else if (strncmp(a, "--target=", 9) == 0)
        {
            opts.targetTriple = a + 9;
        }
        else if (strncmp(a, "--pirc=", 7) == 0)
        {
            opts.pircPath = a + 7;
        }
        else if (strncmp(a, "-I", 2) == 0)
        {
            const(char)* p = a[2] != 0 ? a + 2 : (i + 1 < argc ? argv[++i] : null);
            if (p && opts.nImpPaths < 64)
            {
                opts.impPaths[opts.nImpPaths] = p;
                opts.nImpPaths += 1;
            }
        }
        else if (strncmp(a, "-J", 2) == 0)
        {
            const(char)* p = a[2] != 0 ? a + 2 : (i + 1 < argc ? argv[++i] : null);
            if (p && opts.nFileImpPaths < 32)
            {
                opts.fileImpPaths[opts.nFileImpPaths] = p;
                opts.nFileImpPaths += 1;
            }
        }
        else if (strncmp(a, "-version=", 9) == 0)
        {
            if (opts.nVersions < 64)
            {
                opts.versions[opts.nVersions] = a + 9;
                opts.nVersions += 1;
            }
        }
        else if (strncmp(a, "-l", 2) == 0)
        {
            if (opts.nLibs < 32)
            {
                opts.libs[opts.nLibs] = a;
                opts.nLibs += 1;
            }
        }
        else if (a[0] == '-')
        {
            fprintf(stderr, "dmd-pir: unknown option '%s'\n", a);
            return 1;
        }
        else
        {
            if (opts.nInputs < 256)
            {
                opts.inputs[opts.nInputs] = a;
                opts.nInputs += 1;
            }
        }
    }

    if (opts.nInputs == 0)
    {
        printUsage();
        return 1;
    }

    char* feDir = detectFrontendDir(argv[0]);
    char* repoRoot = detectRepoRoot(feDir);
    const(char)* pirc = resolvePircPath(opts.pircPath, repoRoot);

    // Query authoritative target info from `pirc [--target=...] --print-target-info`
    TargetInfo tinfo;
    if (!queryTargetInfo(pirc, opts.targetTriple, tinfo))
        return 1;
    opts.targetTriple = tinfo.triple.ptr;

    // Initialize DMD v2.114.0 frontend
    global._init();
    global.params.useAssert = CHECKENABLE.on;
    global.params.useInvariants = CHECKENABLE.off;
    global.params.useIn = CHECKENABLE.on;
    global.params.useOut = CHECKENABLE.on;
    global.params.useArrayBounds = CHECKENABLE.on;
    global.params.useSwitchError = CHECKENABLE.on;

    // Configure import paths: user -I paths, input file directories, and built-in druntime_shim
    for (size_t i = 0; i < opts.nImpPaths; i++)
    {
        global.params.imppath.push(ImportPathInfo(opts.impPaths[i]));
        global.path.push(ImportPathInfo(opts.impPaths[i]));
    }
    for (size_t i = 0; i < opts.nInputs; i++)
    {
        char* idir = dirNameOf(opts.inputs[i]);
        global.params.imppath.push(ImportPathInfo(idir));
        global.path.push(ImportPathInfo(idir));
    }
    if (!opts.noDruntime)
    {
        char* shimDir = pathJoin(feDir, "runtime/druntime_shim");
        if (fileExists(pathJoin(shimDir, "object.d")))
        {
            global.params.imppath.push(ImportPathInfo(shimDir));
            global.path.push(ImportPathInfo(shimDir));
        }
    }
    for (size_t i = 0; i < opts.nFileImpPaths; i++)
    {
        global.params.fileImppath.push(opts.fileImpPaths[i]);
        global.filePath.push(opts.fileImpPaths[i]);
    }

    // Configure DMD target OS & architecture from pirc --print-target-info
    if (strcmp(tinfo.os.ptr, "macos") == 0)
        target.os = Target.OS.OSX;
    else if (strcmp(tinfo.os.ptr, "freebsd") == 0)
        target.os = Target.OS.FreeBSD;
    else if (strcmp(tinfo.os.ptr, "openbsd") == 0)
        target.os = Target.OS.OpenBSD;
    else if (strcmp(tinfo.os.ptr, "windows") == 0)
        target.os = Target.OS.Windows;
    else
        target.os = Target.OS.linux;

    bool isArchAArch64 = (strcmp(tinfo.arch.ptr, "aarch64") == 0);
    bool isArchX86_64 = (strcmp(tinfo.arch.ptr, "x86_64") == 0);
    bool isArchX86 = (strcmp(tinfo.arch.ptr, "x86") == 0 || strcmp(tinfo.arch.ptr, "i386") == 0 || strcmp(tinfo.arch.ptr, "i686") == 0);
    if (isArchAArch64)
    {
        target.isAArch64 = true;
        target.isX86_64 = false;
        target.isX86 = false;
    }
    else if (isArchX86_64)
    {
        target.isAArch64 = false;
        target.isX86_64 = true;
        target.isX86 = false;
    }
    else if (isArchX86 || tinfo.ptrBytes == 4)
    {
        target.isAArch64 = false;
        target.isX86_64 = false;
        target.isX86 = true;
    }
    else
    {
        // Other 64-bit architectures (e.g. riscv64): use DMD's non-x86 64-bit layout mode
        // (avoids X86_64/D_SIMD/D_InlineAsm_X86_64) and override predefined version idents below.
        target.isAArch64 = true;
        target.isX86_64 = false;
        target.isX86 = false;
    }
    target._init(global.params);

    Type_init();
    Id.initialize();
    Module._init();
    Expression._init();
    Objc._init();
    Loc._init();
    addDefaultVersionIdentifiers(global.params, target);

    // Fix up predefined architecture / endianness version identifiers for non-x86/non-aarch64 targets
    if (!isArchAArch64 && !isArchX86_64 && !isArchX86)
    {
        removePredefVersionIdent("AArch64");
        removePredefVersionIdent("X86_64");
        removePredefVersionIdent("X86");
        removePredefVersionIdent("D_InlineAsm");
        removePredefVersionIdent("D_InlineAsm_X86");
        removePredefVersionIdent("D_InlineAsm_X86_64");
        if (strcmp(tinfo.arch.ptr, "riscv64") == 0)
            VersionCondition.addPredefinedGlobalIdent("RISCV64");
        else if (strcmp(tinfo.arch.ptr, "riscv32") == 0)
            VersionCondition.addPredefinedGlobalIdent("RISCV32");
        else if (strcmp(tinfo.arch.ptr, "ppc64") == 0)
            VersionCondition.addPredefinedGlobalIdent("PPC64");
        else if (strcmp(tinfo.arch.ptr, "loongarch64") == 0)
            VersionCondition.addPredefinedGlobalIdent("LoongArch64");
        else if (strcmp(tinfo.arch.ptr, "arm") == 0)
            VersionCondition.addPredefinedGlobalIdent("ARM");
    }
    if (tinfo.isBigEndian)
    {
        removePredefVersionIdent("LittleEndian");
        VersionCondition.addPredefinedGlobalIdent("BigEndian");
    }
    if (strcmp(tinfo.os.ptr, "windows") == 0 && tinfo.ptrBytes == 8 && !isArchX86_64)
    {
        removePredefVersionIdent("Win32");
        VersionCondition.addPredefinedGlobalIdent("Win64");
    }

    for (size_t i = 0; i < opts.nVersions; i++)
    {
        VersionCondition.addGlobalIdent(opts.versions[i][0 .. strlen(opts.versions[i])]);
    }
    CTFloat.initialize();

    // Parse all explicitly provided input modules
    // Note: m.parse() already registers m in Module.amodules.
    Module* rootMods = cast(Module*)malloc(opts.nInputs * Module.sizeof);
    for (size_t i = 0; i < opts.nInputs; i++)
    {
        ubyte[] src = readSourceFile(opts.inputs[i]);
        if (src.ptr is null)
            return 1;
        char* modName = stripExtAndDir(opts.inputs[i]);
        Identifier modId = Identifier.idPool(modName, cast(uint)strlen(modName));
        Module m = new Module(Loc.initial, opts.inputs[i][0 .. strlen(opts.inputs[i])], modId, false, false);
        m.src = src;
        m.parse();
        m.importedFrom = m;
        rootMods[i] = m;
        free(modName);
    }

    if (global.errors > 0)
        return 1;

    // Pass 1: importAll (loads transitive imported modules into Module.amodules)
    for (size_t i = 0; i < opts.nInputs; i++)
        rootMods[i].importAll(null);
    for (size_t i = 0; i < Module.amodules.length; i++)
        Module.amodules[i].importAll(null);

    if (global.errors > 0)
        return 1;

    // Pass 2: dsymbolSemantic on root modules first, then all loaded modules + deferred
    for (size_t i = 0; i < opts.nInputs; i++)
        rootMods[i].dsymbolSemantic(null);
    runDeferredSemantic();
    for (size_t i = 0; i < Module.amodules.length; i++)
    {
        Module am = Module.amodules[i];
        if (!am._scope)
            am.importAll(null);
        am.dsymbolSemantic(null);
    }
    runDeferredSemantic();

    if (global.errors > 0)
        return 1;

    // Pass 3: semantic2 across all loaded modules + deferred
    for (size_t i = 0; i < Module.amodules.length; i++)
        Module.amodules[i].semantic2(null);
    runDeferredSemantic2();

    if (global.errors > 0)
        return 1;

    // Pass 4: semantic3 across all loaded modules + deferred
    for (size_t i = 0; i < Module.amodules.length; i++)
        Module.amodules[i].semantic3(null);
    runDeferredSemantic3();

    if (global.errors > 0)
        return 1;

    // Optional `--dump-ast`
    if (opts.dumpAst)
    {
        for (size_t i = 0; i < opts.nInputs; i++)
        {
            OutBuffer buf;
            HdrGenState hgs;
            hgs.fullDump = true;
            moduleToBuffer(buf, false, rootMods[i]);
            printf("%s\n", buf.peekChars());
        }
        return 0;
    }

    // Collect deduplicated modules to emit (explicit inputs + user/dmd imported modules)
    size_t nRawEmit = 0;
    Module* rawEmitMods = cast(Module*)malloc((Module.amodules.length + opts.nInputs) * Module.sizeof);
    for (size_t i = 0; i < Module.amodules.length; i++)
    {
        Module cm = Module.amodules[i];
        if (!cm)
            continue;
        bool already = false;
        for (size_t k = 0; k < nRawEmit; k++)
        {
            if (rawEmitMods[k] is cm)
            {
                already = true;
                break;
            }
        }
        if (already)
            continue;
        bool isExplicit = false;
        for (size_t j = 0; j < opts.nInputs; j++)
        {
            if (rootMods[j] is cm)
            {
                isExplicit = true;
                break;
            }
        }
        if (isExplicit || !isStdOrRuntimeImport(cm))
        {
            rawEmitMods[nRawEmit] = cm;
            nRawEmit += 1;
        }
    }

    // Topologically sort modules by `m.aimports` so imported modules' `static this()`
    // run before importing modules (and `static ~this()` runs in reverse order).
    Module* emitMods = cast(Module*)malloc((nRawEmit + 1) * Module.sizeof);
    ubyte* topoState = cast(ubyte*)calloc(nRawEmit + 1, 1);
    size_t nEmitMods = 0;
    for (size_t i = 0; i < nRawEmit; i++)
    {
        if (topoState[i] == 0)
            topoSortModulesDfs(i, rawEmitMods, nRawEmit, topoState, emitMods, nEmitMods);
    }
    free(topoState);
    free(rawEmitMods);

    // Lower post-semantic3 DMD AST -> PIR v1.0.0 HIR
    PirCodegen cg;
    cg.init(tinfo);
    if (opts.debugInfo)
    {
        int optLvl = 0;
        if (opts.optFlag && strcmp(opts.optFlag, "-O3") == 0)
            optLvl = 3;
        else if (opts.optFlag && strcmp(opts.optFlag, "-O2") == 0)
            optLvl = 2;
        else if (opts.optFlag && strcmp(opts.optFlag, "-O1") == 0)
            optLvl = 1;
        cg.enableDebug(optLvl, opts.nInputs > 0 ? opts.inputs[0] : "<unknown>");
    }
    if (!cg.generate(emitMods, nEmitMods))
        return 1;

    // Determine PIR output path
    const(char)* pirOut = opts.outPath;
    char[4096] tmpDirBuf;
    tmpDirBuf[0] = 0;
    char[4096] tmpPirBuf;
    bool usingTmpPir = false;
    if (opts.emitPir)
    {
        if (!pirOut)
            pirOut = "out.pir";
    }
    else
    {
        if (!createTempDir(tmpDirBuf.ptr, tmpDirBuf.length))
        {
            fprintf(stderr, "dmd-pir: cannot create temporary directory\n");
            return 1;
        }
        int pn = snprintf(tmpPirBuf.ptr, tmpPirBuf.length, "%s/mod.pir", tmpDirBuf.ptr);
        if (pn <= 0 || cast(size_t)pn >= tmpPirBuf.length)
        {
            rmdir(tmpDirBuf.ptr);
            fprintf(stderr, "dmd-pir: temporary PIR path too long\n");
            return 1;
        }
        pirOut = tmpPirBuf.ptr;
        usingTmpPir = true;
    }

    if (!cg.mod.writeToFile(pirOut))
    {
        if (usingTmpPir)
        {
            remove(pirOut);
            rmdir(tmpDirBuf.ptr);
        }
        return 1;
    }

    if (opts.emitPir)
        return 0;

    // `--verify-hir`
    if (opts.verifyHir)
    {
        const(char)*[5] vargs;
        vargs[0] = pirc;
        vargs[1] = "--verify-hir";
        vargs[2] = pirOut;
        vargs[3] = null;
        int rc = runProcess(vargs.ptr);
        if (usingTmpPir)
        {
            remove(pirOut);
            rmdir(tmpDirBuf.ptr);
        }
        return rc;
    }

    // `--interp` (append deduplicated pure-PIR runtime + run `pirc <opt> --interp`)
    if (opts.runInterp)
    {
        char* interpRt = pathJoin(feDir, "runtime/dmd_pir_rt_interp.pir");
        if (fileExists(interpRt))
            appendInterpRuntimeDedup(interpRt, pirOut, cg.mod);
        const(char)*[6] iargs;
        iargs[0] = pirc;
        iargs[1] = opts.optFlag;
        iargs[2] = "--interp";
        iargs[3] = pirOut;
        iargs[4] = null;
        int rc = runProcess(iargs.ptr);
        if (usingTmpPir)
        {
            remove(pirOut);
            rmdir(tmpDirBuf.ptr);
        }
        return rc;
    }

    // `-S` / `--emit-asm`
    if (opts.emitAsm)
    {
        const(char)* asmOut = opts.outPath ? opts.outPath : "out.s";
        char[160] tgtFlag;
        snprintf(tgtFlag.ptr, tgtFlag.length, "--target=%s", tinfo.triple.ptr);
        const(char)*[8] sargs;
        sargs[0] = pirc;
        sargs[1] = tgtFlag.ptr;
        sargs[2] = opts.optFlag;
        sargs[3] = "-S";
        sargs[4] = pirOut;
        sargs[5] = "-o";
        sargs[6] = asmOut;
        sargs[7] = null;
        int rc = runProcess(sargs.ptr);
        if (usingTmpPir)
        {
            remove(pirOut);
            rmdir(tmpDirBuf.ptr);
        }
        return rc;
    }

    // `-c` (object file only)
    if (opts.compileOnly)
    {
        const(char)* objOut = opts.outPath ? opts.outPath : "out.o";
        char[160] tgtFlag;
        snprintf(tgtFlag.ptr, tgtFlag.length, "--target=%s", tinfo.triple.ptr);
        const(char)*[8] cargs;
        cargs[0] = pirc;
        cargs[1] = tgtFlag.ptr;
        cargs[2] = opts.optFlag;
        cargs[3] = "-c";
        cargs[4] = pirOut;
        cargs[5] = "-o";
        cargs[6] = objOut;
        cargs[7] = null;
        int rc = runProcess(cargs.ptr);
        if (usingTmpPir)
        {
            remove(pirOut);
            rmdir(tmpDirBuf.ptr);
        }
        return rc;
    }

    // Default: compile PIR -> .o and link with atomically cached target-keyed
    // dmd_pir_rt_<triple>.o + pir_rt_<triple>.o + pir_os_<triple>.o
    char[4096] tmpObjBuf;
    int on = snprintf(tmpObjBuf.ptr, tmpObjBuf.length, "%s/mod.o", tmpDirBuf.ptr);
    if (on <= 0 || cast(size_t)on >= tmpObjBuf.length)
    {
        if (usingTmpPir)
        {
            remove(pirOut);
            rmdir(tmpDirBuf.ptr);
        }
        fprintf(stderr, "dmd-pir: temporary object path too long\n");
        return 1;
    }
    char[160] tgtFlag;
    snprintf(tgtFlag.ptr, tgtFlag.length, "--target=%s", tinfo.triple.ptr);

    const(char)*[8] pargs;
    pargs[0] = pirc;
    pargs[1] = tgtFlag.ptr;
    pargs[2] = opts.optFlag;
    pargs[3] = "-c";
    pargs[4] = pirOut;
    pargs[5] = "-o";
    pargs[6] = tmpObjBuf.ptr;
    pargs[7] = null;
    int rc = runProcess(pargs.ptr);
    if (usingTmpPir) remove(pirOut);
    if (rc != 0)
    {
        remove(tmpObjBuf.ptr);
        if (tmpDirBuf[0] != 0) rmdir(tmpDirBuf.ptr);
        return rc;
    }

    const(char)* cc = getenv("CC");
    if (!cc || cc[0] == 0)
        cc = "cc";
    const(char)* binOut = opts.outPath ? opts.outPath : "a.out";
    char* cacheDir = pathJoin(feDir, "build/rt_cache");
    char* rtC = pathJoin(feDir, "runtime/dmd_pir_rt.c");
    char* pirRtC = pathJoin(repoRoot, "runtime/pir_rt.c");
    char* pirOsH = pathJoin(repoRoot, "runtime/pir_os.h");
    char* pirOsC = (tinfo.rtPal[0] != 0) ? pathJoin(repoRoot, tinfo.rtPal.ptr) : null;

    char[4096] dmdRtObj;
    char[4096] pirRtObj;
    char[4096] pirOsObj;
    bool hasDmdRt = false;
    bool hasPirRt = false;
    bool hasPirOs = false;

    if (fileExists(rtC))
    {
        if (!compileRtObjAtomic(cc, cacheDir, rtC, pirOsH, "dmd_pir_rt", tinfo, dmdRtObj.ptr, dmdRtObj.length))
        {
            remove(tmpObjBuf.ptr);
            if (tmpDirBuf[0] != 0) rmdir(tmpDirBuf.ptr);
            return 1;
        }
        hasDmdRt = true;
    }
    if (fileExists(pirRtC))
    {
        if (!compileRtObjAtomic(cc, cacheDir, pirRtC, null, "pir_rt", tinfo, pirRtObj.ptr, pirRtObj.length))
        {
            remove(tmpObjBuf.ptr);
            if (tmpDirBuf[0] != 0) rmdir(tmpDirBuf.ptr);
            return 1;
        }
        hasPirRt = true;
    }
    if (pirOsC && fileExists(pirOsC))
    {
        if (!compileRtObjAtomic(cc, cacheDir, pirOsC, pirOsH, "pir_os", tinfo, pirOsObj.ptr, pirOsObj.length))
        {
            remove(tmpObjBuf.ptr);
            if (tmpDirBuf[0] != 0) rmdir(tmpDirBuf.ptr);
            return 1;
        }
        hasPirOs = true;
    }

    const(char)*[64] largs;
    size_t nl = 0;
    largs[nl++] = cc;
    appendMacosArchFlags(tinfo, largs.ptr, nl);
    largs[nl++] = tmpObjBuf.ptr;
    if (hasDmdRt)
        largs[nl++] = dmdRtObj.ptr;
    if (hasPirRt)
        largs[nl++] = pirRtObj.ptr;
    if (hasPirOs)
        largs[nl++] = pirOsObj.ptr;
    for (size_t i = 0; i < opts.nLibs && nl < 56; i++)
        largs[nl++] = opts.libs[i];
    if (strcmp(tinfo.pal.ptr, "posix") == 0)
    {
        largs[nl++] = "-lpthread";
        largs[nl++] = "-lm";
    }
    largs[nl++] = "-o";
    largs[nl++] = binOut;
    largs[nl] = null;

    rc = runProcess(largs.ptr);
    remove(tmpObjBuf.ptr);
    if (tmpDirBuf[0] != 0) rmdir(tmpDirBuf.ptr);
    return rc;
}
