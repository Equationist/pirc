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
    int fork();
    int execvp(const(char)* file, const(char)** argv);
    int waitpid(int pid, int* status, int options);
    void _exit(int status);
    char* mkdtemp(char* tmpl);
    int rmdir(const(char)* path);
}

bool createTempDir(char* buf, size_t bufLen)
{
    const(char)* td = getenv("TMPDIR");
    if (!td || td[0] == 0)
        td = "/tmp";
    size_t dlen = strlen(td);
    while (dlen > 1 && td[dlen - 1] == '/')
        dlen--;
    int n;
    if (dlen == 1 && td[0] == '/')
        n = snprintf(buf, bufLen, "/dmd_pir_XXXXXX");
    else
        n = snprintf(buf, bufLen, "%.*s/dmd_pir_XXXXXX", cast(int)dlen, td);
    if (n <= 0 || cast(size_t)n >= bufLen)
        return false;
    return mkdtemp(buf) !is null;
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

const(char)* defaultHostTriple()
{
    version (OSX)
    {
        version (AArch64)
            return "aarch64-apple-darwin";
        else
            return "x86_64-apple-darwin";
    }
    else version (FreeBSD)
    {
        version (AArch64)
            return "aarch64-unknown-freebsd";
        else
            return "x86_64-unknown-freebsd";
    }
    else
    {
        version (AArch64)
            return "aarch64-unknown-linux-gnu";
        else version (RISCV64)
            return "riscv64-unknown-linux-gnu";
        else
            return "x86_64-unknown-linux-gnu";
    }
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

int runProcess(const(char)** argv)
{
    int pid = fork();
    if (pid < 0)
    {
        fprintf(stderr, "dmd-pir: fork() failed\n");
        return 1;
    }
    if (pid == 0)
    {
        execvp(argv[0], argv);
        fprintf(stderr, "dmd-pir: failed to execute '%s'\n", argv[0]);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0)
        return 1;
    if ((status & 0x7F) == 0)
        return (status >> 8) & 0xFF;
    return 128 + (status & 0x7F);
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

bool appendFileContents(const(char)* srcPath, const(char)* dstPath)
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
    char[4096] buf;
    while (true)
    {
        size_t n = fread(buf.ptr, 1, buf.length, sf);
        if (n == 0)
            break;
        fwrite(buf.ptr, 1, n, df);
    }
    fclose(sf);
    fclose(df);
    return true;
}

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

extern (C) int main(int argc, char** argv)
{
    CliOptions opts;
    opts.optFlag = "-O0";
    opts.targetTriple = defaultHostTriple();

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

    // Configure target OS & architecture from `--target=<triple>`
    if (strstr(opts.targetTriple, "darwin") != null || strstr(opts.targetTriple, "apple") != null)
        target.os = Target.OS.OSX;
    else if (strstr(opts.targetTriple, "freebsd") != null)
        target.os = Target.OS.FreeBSD;
    else if (strstr(opts.targetTriple, "openbsd") != null)
        target.os = Target.OS.OpenBSD;
    else if (strstr(opts.targetTriple, "windows") != null || strstr(opts.targetTriple, "mingw") != null)
        target.os = Target.OS.Windows;
    else
        target.os = Target.OS.linux;

    if (strstr(opts.targetTriple, "aarch64") != null || strstr(opts.targetTriple, "arm64") != null)
    {
        target.isAArch64 = true;
        target.isX86_64 = false;
        target.isX86 = false;
    }
    else
    {
        target.isAArch64 = false;
        target.isX86_64 = true;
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
    for (size_t i = 0; i < opts.nVersions; i++)
    {
        VersionCondition.addGlobalIdent(opts.versions[i][0 .. strlen(opts.versions[i])]);
    }
    CTFloat.initialize();

    // Parse all explicitly provided input modules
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
        Module.amodules.push(m);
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

    // Collect modules to emit (explicit inputs + user/dmd imported modules)
    size_t nEmitMods = 0;
    Module* emitMods = cast(Module*)malloc((Module.amodules.length + opts.nInputs) * Module.sizeof);
    for (size_t i = 0; i < Module.amodules.length; i++)
    {
        Module cm = Module.amodules[i];
        if (!cm)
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
            emitMods[nEmitMods] = cm;
            nEmitMods += 1;
        }
    }

    // Lower post-semantic3 DMD AST -> PIR v1.0.0 HIR
    PirCodegen cg;
    cg.init(opts.targetTriple);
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

    // Locate `pirc` binary
    const(char)* pirc = opts.pircPath;
    if (!pirc)
    {
        const(char)* envPirc = getenv("PIRC");
        if (envPirc && envPirc[0] != 0)
            pirc = envPirc;
        else
            pirc = pathJoin(repoRoot, "build/pirc");
    }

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

    // `--interp` (append pure-PIR runtime + run `pirc --interp`)
    if (opts.runInterp)
    {
        char* interpRt = pathJoin(feDir, "runtime/dmd_pir_rt_interp.pir");
        if (fileExists(interpRt))
            appendFileContents(interpRt, pirOut);
        const(char)*[6] iargs;
        iargs[0] = pirc;
        iargs[1] = "--interp";
        iargs[2] = pirOut;
        iargs[3] = null;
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
        char[128] tgtFlag;
        snprintf(tgtFlag.ptr, tgtFlag.length, "--target=%s", opts.targetTriple);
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
        char[128] tgtFlag;
        snprintf(tgtFlag.ptr, tgtFlag.length, "--target=%s", opts.targetTriple);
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

    // Default: compile PIR -> .o and link with dmd_pir_rt.c + pir_rt.c into native executable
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
    char[128] tgtFlag;
    snprintf(tgtFlag.ptr, tgtFlag.length, "--target=%s", opts.targetTriple);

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
    char* rtC = pathJoin(feDir, "runtime/dmd_pir_rt.c");
    char* pirRtC = pathJoin(repoRoot, "runtime/pir_rt.c");

    const(char)*[64] largs;
    size_t nl = 0;
    largs[nl++] = cc;
    largs[nl++] = "-std=c99";
    largs[nl++] = "-D_XOPEN_SOURCE=700";
    largs[nl++] = tmpObjBuf.ptr;
    if (fileExists(rtC))
        largs[nl++] = rtC;
    if (fileExists(pirRtC))
        largs[nl++] = pirRtC;
    for (size_t i = 0; i < opts.nLibs && nl < 58; i++)
        largs[nl++] = opts.libs[i];
    largs[nl++] = "-lm";
    largs[nl++] = "-o";
    largs[nl++] = binOut;
    largs[nl++] = null;

    rc = runProcess(largs.ptr);
    remove(tmpObjBuf.ptr);
    if (tmpDirBuf[0] != 0) rmdir(tmpDirBuf.ptr);
    return rc;
}
