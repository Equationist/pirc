// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT
//
// Stage-0 D -> PIR v1.0.0 HIR bootstrap compiler (d_s0): common pools,
// libc externs, string interning, StringBuilder, and core AST/type structures.
// Compiled by pirboot using boot/d.pml.
module d_s0_common;

extern (C) {
    void* fopen(const(char)* path, const(char)* mode);
    int   fclose(void* fp);
    int   fseek(void* fp, long off, int whence);
    long  ftell(void* fp);
    long  fread(void* ptr, long sz, long cnt, void* fp);
    long  fwrite(const(void)* ptr, long sz, long cnt, void* fp);
    int   fflush(void* fp);
    void* fdopen(int fd, const(char)* mode);
    int   fprintf(void* fp, const(char)* fmt, ...);
    int   snprintf(char* buf, long cap, const(char)* fmt, ...);
    void* malloc(size_t sz);
    void* calloc(size_t n, size_t sz);
    void* realloc(void* p, size_t sz);
    void  free(void* p);
    void* memcpy(void* dst, const(void)* src, size_t n);
    void* memmove(void* dst, const(void)* src, size_t n);
    void* memset(void* dst, int c, size_t n);
    int   memcmp(const(void)* a, const(void)* b, size_t n);
    int   strcmp(const(char)* a, const(char)* b);
    int   strncmp(const(char)* a, const(char)* b, size_t n);
    size_t strlen(const(char)* s);
    double strtod(const(char)* s, char** endp);
    void  exit(int code);
}

enum SEEK_SET = 0;
enum SEEK_END = 2;

// =========================================================================
// Global stderr handle & Diagnostics
// =========================================================================

__gshared void* g_stderr;
__gshared void* g_stdout;

void initStdStreams() {
    if (g_stderr == null) g_stderr = fdopen(2, "w");
    if (g_stdout == null) g_stdout = fdopen(1, "w");
}

void fatalMsg(const(char)* msg) {
    initStdStreams();
    fprintf(g_stderr, "d_s0: error: %s\n", msg);
    fflush(g_stderr);
    exit(1);
}

void fatalFileLine(const(char)* file, int line, const(char)* msg) {
    initStdStreams();
    fprintf(g_stderr, "d_s0: %s:%d: error: %s\n", file != null ? file : "<input>", line, msg);
    fflush(g_stderr);
    exit(1);
}

void fatalFileLineSym(const(char)* file, int line, const(char)* msg, const(char)* sym) {
    initStdStreams();
    fprintf(g_stderr, "d_s0: %s:%d: error: %s '%s'\n",
            file != null ? file : "<input>", line, msg, sym != null ? sym : "");
    fflush(g_stderr);
    exit(1);
}

// =========================================================================
// Dynamic String Pool & Interning Table (deterministic IDs)
// =========================================================================

struct StrPool {
    char*  data;
    long   len;
    long   cap;
}

__gshared StrPool g_sp;

// Hash table for fast interning: maps hash slot -> offset+1 in g_sp
enum INTERN_BITS = 19; // 524,288 slots
enum INTERN_SIZE = 524288;
enum INTERN_MASK = 524287;

__gshared int* g_intern_tab;
__gshared int* g_intern_len;

void spInit() {
    if (g_sp.data != null) return;
    g_sp.cap = 67108864; // 64 MB initial (demand-paged)
    g_sp.data = cast(char*)malloc(cast(size_t)g_sp.cap);
    if (g_sp.data == null) fatalMsg("out of memory allocating string pool");
    g_sp.data[0] = 0;
    g_sp.len = 1; // offset 0 is always empty string ""
    g_intern_tab = cast(int*)calloc(INTERN_SIZE, int.sizeof);
    g_intern_len = cast(int*)calloc(INTERN_SIZE, int.sizeof);
    if (g_intern_tab == null || g_intern_len == null) fatalMsg("oom intern table");
}

void spEnsure(long extra) {
    if (g_sp.len + extra + 2 <= g_sp.cap) return;
    long ncap = g_sp.cap * 2;
    while (ncap < g_sp.len + extra + 2) ncap *= 2;
    char* nd = cast(char*)realloc(g_sp.data, cast(size_t)ncap);
    if (nd == null) fatalMsg("out of memory growing string pool");
    g_sp.data = nd;
    g_sp.cap = ncap;
}

const(char)* spAt(int off) {
    if (off <= 0 || cast(long)off >= g_sp.len) return "";
    return g_sp.data + off;
}

uint hashBytes(const(char)* s, long n) {
    uint h = 2166136261u;
    for (long i = 0; i < n; i++) {
        h ^= cast(uint)(cast(ubyte)s[i]);
        h *= 16777619u;
    }
    return h;
}

int spInternN(const(char)* s, long n) {
    if (n <= 0 || s == null) return 0;
    uint h = hashBytes(s, n);
    int slot = cast(int)(h & INTERN_MASK);
    while (true) {
        int cur = g_intern_tab[slot];
        if (cur == 0) {
            long sInPool = -1;
            if (g_sp.data != null && s >= g_sp.data && s < g_sp.data + g_sp.cap) {
                sInPool = cast(long)(s - g_sp.data);
            }
            spEnsure(n);
            const(char)* src = (sInPool >= 0) ? (g_sp.data + sInPool) : s;
            int off = cast(int)g_sp.len;
            memcpy(g_sp.data + off, src, cast(size_t)n);
            g_sp.data[off + n] = 0;
            g_sp.len += n + 1;
            g_intern_tab[slot] = off;
            g_intern_len[slot] = cast(int)n;
            return off;
        }
        if (g_intern_len[slot] == cast(int)n && memcmp(g_sp.data + cur, s, cast(size_t)n) == 0) {
            return cur;
        }
        slot = (slot + 1) & INTERN_MASK;
    }
}

int spIntern(const(char)* s) {
    if (s == null || s[0] == 0) return 0;
    return spInternN(s, cast(long)strlen(s));
}

int spAddRawN(const(char)* s, long n) {
    // Non-interned raw bytes (for string literals containing NUL bytes)
    spEnsure(n + 8);
    int off = cast(int)g_sp.len;
    if (n > 0 && s != null) memcpy(g_sp.data + off, s, cast(size_t)n);
    g_sp.data[off + n] = 0;
    g_sp.len += n + 1;
    return off;
}

int spConcat2(int a, int b) {
    const(char)* sa = spAt(a);
    const(char)* sb = spAt(b);
    long la = cast(long)strlen(sa);
    long lb = cast(long)strlen(sb);
    char* tmp = cast(char*)malloc(cast(size_t)(la + lb + 1));
    memcpy(tmp, sa, cast(size_t)la);
    memcpy(tmp + la, sb, cast(size_t)lb);
    tmp[la + lb] = 0;
    int r = spInternN(tmp, la + lb);
    free(tmp);
    return r;
}

int spConcat3(int a, const(char)* sep, int b) {
    const(char)* sa = spAt(a);
    const(char)* sb = spAt(b);
    long la = cast(long)strlen(sa);
    long ls = cast(long)strlen(sep);
    long lb = cast(long)strlen(sb);
    char* tmp = cast(char*)malloc(cast(size_t)(la + ls + lb + 1));
    memcpy(tmp, sa, cast(size_t)la);
    memcpy(tmp + la, sep, cast(size_t)ls);
    memcpy(tmp + la + ls, sb, cast(size_t)lb);
    tmp[la + ls + lb] = 0;
    int r = spInternN(tmp, la + ls + lb);
    free(tmp);
    return r;
}

bool spEqStr(int off, const(char)* s) {
    return strcmp(spAt(off), s) == 0;
}

// =========================================================================
// Dynamic StringBuilder (used for PIR output and CTFE string building)
// =========================================================================

struct StrBuf {
    char* data;
    long  len;
    long  cap;
}

void sbInit(ref StrBuf sb) {
    sb.cap = 4096;
    sb.data = cast(char*)malloc(cast(size_t)sb.cap);
    sb.len = 0;
    if (sb.data != null) sb.data[0] = 0;
}

void sbReset(ref StrBuf sb) {
    sb.len = 0;
    if (sb.data != null) sb.data[0] = 0;
}

void sbEnsure(ref StrBuf sb, long extra) {
    if (sb.data == null) sbInit(sb);
    if (sb.len + extra + 2 <= sb.cap) return;
    long ncap = sb.cap * 2;
    while (ncap < sb.len + extra + 2) ncap *= 2;
    char* nd = cast(char*)realloc(sb.data, cast(size_t)ncap);
    if (nd == null) fatalMsg("out of memory growing StrBuf");
    sb.data = nd;
    sb.cap = ncap;
}

void sbChar(ref StrBuf sb, ubyte c) {
    sbEnsure(sb, 1);
    sb.data[sb.len] = cast(char)c;
    sb.len += 1;
    sb.data[sb.len] = 0;
}

void sbNl(ref StrBuf sb) {
    sbChar(sb, 10);
}

void sbStrN(ref StrBuf sb, const(char)* s, long n) {
    if (n <= 0 || s == null) return;
    sbEnsure(sb, n);
    memcpy(sb.data + sb.len, s, cast(size_t)n);
    sb.len += n;
    sb.data[sb.len] = 0;
}

void sbStr(ref StrBuf sb, const(char)* s) {
    if (s == null) return;
    sbStrN(sb, s, cast(long)strlen(s));
}

void sbInt(ref StrBuf sb, long v) {
    char[64] tmp;
    int n = snprintf(&tmp[0], 64, "%lld", v);
    if (n > 0) sbStrN(sb, &tmp[0], cast(long)n);
}

void sbUInt(ref StrBuf sb, ulong v) {
    char[64] tmp;
    int n = snprintf(&tmp[0], 64, "%llu", v);
    if (n > 0) sbStrN(sb, &tmp[0], cast(long)n);
}

void sbReg(ref StrBuf sb, int r) {
    sbChar(sb, '%');
    sbChar(sb, 'v');
    sbInt(sb, cast(long)r);
}

// =========================================================================
// File I/O Helper
// =========================================================================

char* readEntireFile(const(char)* path, ref long outLen) {
    void* fp = fopen(path, "rb");
    if (fp == null) return null;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz < 0) sz = 0;
    char* buf = cast(char*)malloc(cast(size_t)(sz + 4));
    if (buf == null) fatalMsg("oom reading file");
    long got = 0;
    if (sz > 0) got = fread(buf, 1, sz, fp);
    fclose(fp);
    buf[got] = 0;
    buf[got + 1] = 0;
    outLen = got;
    return buf;
}

// =========================================================================
// Token Kinds
// =========================================================================

enum TokKind {
    TK_EOF = 0,
    TK_IDENT,
    TK_INT,
    TK_FLOAT,
    TK_CHAR,
    TK_STR,

    // Punctuators & Operators
    TK_LPAREN, TK_RPAREN,
    TK_LBRACK, TK_RBRACK,
    TK_LBRACE, TK_RBRACE,
    TK_SEMI, TK_COMMA, TK_COLON, TK_QMARK,
    TK_DOT, TK_DOTDOT, TK_DOTDOTDOT,
    TK_AT, TK_DOLLAR, TK_HASH,
    TK_PLUS, TK_MINUS, TK_STAR, TK_SLASH, TK_PERCENT,
    TK_AMP, TK_PIPE, TK_CARET, TK_TILDE, TK_BANG,
    TK_LT, TK_GT, TK_LE, TK_GE, TK_EQEQ, TK_NEQ,
    TK_ANDAND, TK_OROR,
    TK_SHL, TK_SHR, TK_USHR,
    TK_POW, TK_ARROW,
    TK_PLUSPLUS, TK_MINUSMINUS,
    TK_ASSIGN,
    TK_PLUSEQ, TK_MINUSEQ, TK_STAREQ, TK_SLASHEQ, TK_PERCENTEQ,
    TK_AMPEQ, TK_PIPEEQ, TK_CARETEQ, TK_TILDEEQ,
    TK_SHLEQ, TK_SHREQ, TK_USHREQ, TK_POWEQ,
    TK_NOTIS, TK_NOTIN,

    // Keywords
    TK_ABSTRACT, TK_ALIAS, TK_ALIGN, TK_ASM, TK_ASSERT, TK_AUTO,
    TK_BOOL, TK_BREAK, TK_BYTE,
    TK_CASE, TK_CAST, TK_CATCH, TK_CHAR_KW, TK_CLASS, TK_CONST, TK_CONTINUE,
    TK_DCHAR, TK_DEBUG, TK_DEFAULT, TK_DELEGATE, TK_DELETE, TK_DEPRECATED, TK_DO, TK_DOUBLE,
    TK_ELSE, TK_ENUM, TK_EXPORT, TK_EXTERN,
    TK_FALSE, TK_FINAL, TK_FINALLY, TK_FLOAT_KW, TK_FOR, TK_FOREACH, TK_FOREACH_REV, TK_FUNCTION,
    TK_GOTO,
    TK_IF, TK_IMMUTABLE, TK_IMPORT, TK_IN, TK_INOUT, TK_INT_KW, TK_INTERFACE, TK_INVARIANT, TK_IS,
    TK_LAZY, TK_LONG,
    TK_MACRO, TK_MIXIN, TK_MODULE,
    TK_NEW, TK_NOTHROW, TK_NULL,
    TK_OUT, TK_OVERRIDE,
    TK_PACKAGE, TK_PRAGMA, TK_PRIVATE, TK_PROTECTED, TK_PUBLIC, TK_PURE,
    TK_REAL, TK_REF, TK_RETURN,
    TK_SCOPE, TK_SHARED, TK_SHORT, TK_STATIC, TK_STRUCT, TK_SUPER, TK_SWITCH, TK_SYNCHRONIZED,
    TK_TEMPLATE, TK_THIS, TK_THROW, TK_TRUE, TK_TRY, TK_TYPEID, TK_TYPEOF,
    TK_UBYTE, TK_UINT, TK_ULONG, TK_UNION, TK_UNITTEST, TK_USHORT,
    TK_VERSION, TK_VOID,
    TK_WCHAR, TK_WHILE, TK_WITH,
    TK_GSHARED, TK_TRAITS, TK_VECTOR, TK_PARAMETERS,
    TK_FILE_TOK, TK_FILE_FULL_TOK, TK_MODULE_TOK, TK_LINE_TOK, TK_FUNC_TOK, TK_PRETTY_FUNC_TOK,
    TK_VERSION_TOK, TK_DATE_TOK, TK_TIME_TOK, TK_TIMESTAMP_TOK, TK_VENDOR_TOK
}

struct Token {
    int   kind;
    int   strOff;    // interned text or raw string pool offset
    int   strLen;    // exact byte length (for string literals / token strings)
    int   line;
    ulong ival;      // integer literal value or char code
    double fval;     // float literal value
    int   flags;     // bit0=unsigned, bit1=long, bit2=float32, bit3=real, bit4=wchar, bit5=dchar, bit6=token_string
}

// =========================================================================
// Global Token Stream Buffer (reusable per file / mixin)
// =========================================================================

struct TokList {
    Token* data;
    int    len;
    int    cap;
}

void tlInit(ref TokList tl) {
    tl.cap = 16384;
    tl.data = cast(Token*)malloc(cast(size_t)(tl.cap * Token.sizeof));
    tl.len = 0;
}

void tlPush(ref TokList tl, Token t) {
    if (tl.len >= tl.cap) {
        int ncap = tl.cap * 2;
        if (ncap < 1024) ncap = 1024;
        Token* nd = cast(Token*)realloc(tl.data, cast(size_t)(ncap * Token.sizeof));
        if (nd == null) fatalMsg("oom growing token list");
        tl.data = nd;
        tl.cap = ncap;
    }
    tl.data[tl.len] = t;
    tl.len += 1;
}

// =========================================================================
// Global Compiler Configuration & Version Set
// =========================================================================

enum MAX_PATHS = 64;
enum MAX_VERSIONS = 128;

__gshared int[MAX_PATHS]    g_import_paths;
__gshared int               g_n_import_paths;
__gshared int[MAX_PATHS]    g_str_import_paths;
__gshared int               g_n_str_import_paths;
__gshared int[MAX_VERSIONS] g_versions;
__gshared int               g_n_versions;
__gshared int               g_target_triple;
__gshared bool              g_parse_only;
__gshared bool              g_sema_only;
__gshared bool              g_verbose;
__gshared int               g_ptr_size;

void addVersion(const(char)* name) {
    int id = spIntern(name);
    for (int i = 0; i < g_n_versions; i++) {
        if (g_versions[i] == id) return;
    }
    if (g_n_versions < MAX_VERSIONS) {
        g_versions[g_n_versions] = id;
        g_n_versions += 1;
    }
}

bool hasVersion(int id) {
    if (spEqStr(id, "all")) return true;
    if (spEqStr(id, "none")) return false;
    for (int i = 0; i < g_n_versions; i++) {
        if (g_versions[i] == id) return true;
    }
    return false;
}

void addImportPath(const(char)* p) {
    if (g_n_import_paths < MAX_PATHS) {
        g_import_paths[g_n_import_paths] = spIntern(p);
        g_n_import_paths += 1;
    }
}

void addStrImportPath(const(char)* p) {
    if (g_n_str_import_paths < MAX_PATHS) {
        g_str_import_paths[g_n_str_import_paths] = spIntern(p);
        g_n_str_import_paths += 1;
    }
}
