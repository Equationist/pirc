// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT
//
// Stage-0 D -> PIR v1.0.0 HIR bootstrap compiler (d_s0): unified AST pool.
module d_s0_ast;

import d_s0_common;

enum NodeKind {
    NK_NONE = 0,

    // Declarations
    NK_MODULE,
    NK_IMPORT,
    NK_IMPORT_BIND,    // localName = origName inside selective import
    NK_FUNC,
    NK_VAR,            // var decl (module global, local, or struct/class field)
    NK_STRUCT,
    NK_UNION,
    NK_CLASS,
    NK_INTERFACE,
    NK_ENUM,
    NK_ENUM_MEM,
    NK_ALIAS,
    NK_ALIAS_THIS,
    NK_TEMPLATE,
    NK_MIXIN_DECL,     // mixin(expr); or mixin Template!(args) [ident];
    NK_VERSION_BLK,    // version (cond) { ... } else { ... }
    NK_VERSION_ASSIGN, // version = Ident;
    NK_DEBUG_BLK,      // debug [(cond)] { ... } else { ... }
    NK_STATIC_IF,      // static if (cond) { ... } else { ... }
    NK_STATIC_FOREACH,
    NK_STATIC_ASSERT,
    NK_PRAGMA,
    NK_ATTR_BLK,       // extern(C++), public, private, nothrow, etc. wrapping decls
    NK_UNITTEST,
    NK_CTOR,
    NK_DTOR,
    NK_POSTBLIT,
    NK_INVARIANT,

    // Parameters
    NK_PARAM,
    NK_TPARAM,

    // Types
    NK_TY_PRIM,        // flags = PrimKind
    NK_TY_IDENT,       // name / qualified / template inst chain
    NK_TY_QUAL,        // const(T), immutable(T), shared(T), inout(T)
    NK_TY_PTR,         // T*
    NK_TY_SLICE,       // T[]
    NK_TY_SARRAY,      // T[expr]
    NK_TY_AARRAY,      // V[K]
    NK_TY_FUNC,        // Ret function(params)
    NK_TY_DELEGATE,    // Ret delegate(params)
    NK_TY_TYPEOF,      // typeof(expr) or typeof(return)
    NK_TY_TRAITS,      // __traits(...) as type
    NK_TY_VECTOR,      // __vector(T)
    NK_TY_AUTO,        // auto / inferred

    // Statements
    NK_BLOCK,
    NK_EMPTY,
    NK_EXPR_STMT,
    NK_DECL_STMT,
    NK_IF,
    NK_WHILE,
    NK_DO_WHILE,
    NK_FOR,
    NK_FOREACH,
    NK_SWITCH,
    NK_CASE,
    NK_CASE_RANGE,
    NK_DEFAULT,
    NK_BREAK,
    NK_CONTINUE,
    NK_RETURN,
    NK_GOTO,
    NK_LABEL,
    NK_WITH,
    NK_SCOPE_GUARD,    // flags: 0=exit, 1=success, 2=failure
    NK_TRY,
    NK_CATCH,
    NK_FINALLY,
    NK_THROW,
    NK_SYNCHRONIZED,
    NK_ASM,

    // Expressions
    NK_INT_LIT,
    NK_FLOAT_LIT,
    NK_CHAR_LIT,
    NK_STR_LIT,
    NK_BOOL_LIT,
    NK_NULL_LIT,
    NK_THIS_EXPR,
    NK_SUPER_EXPR,
    NK_DOLLAR_EXPR,
    NK_IDENT_EXPR,
    NK_UNARY,
    NK_BINARY,
    NK_ASSIGN,
    NK_TERNARY,
    NK_CALL,
    NK_INDEX,
    NK_SLICE,
    NK_DOT,
    NK_TMPL_INST,      // expr!(args...)
    NK_CAST,
    NK_NEW,
    NK_ARRAY_LIT,
    NK_STRUCT_LIT,
    NK_LAMBDA,
    NK_IS_EXPR,
    NK_TRAITS_EXPR,
    NK_TYPEID_EXPR,
    NK_IMPORT_EXPR,    // import("file")
    NK_MIXIN_EXPR,     // mixin(expr)
    NK_ASSERT_EXPR,
    NK_COMMA_EXPR,
    NK_TYPE_EXPR,      // type appearing in expression/template-arg position
    NK_NAMED_ARG,      // name: expr
    NK_KEY_VAL,        // k: v in array/AA literal
    NK_SPECIAL_TOK,    // __LINE__, __FILE__, __VERSION__, etc.
    NK_DELETE_EXPR,
    NK_VOID_INIT
}

// Attribute / Storage Class bitflags on declarations & params
enum AttrFlags {
    AF_NONE       = 0,
    AF_STATIC     = 1 << 0,
    AF_PRIVATE    = 1 << 1,
    AF_PUBLIC     = 1 << 2,
    AF_PROTECTED  = 1 << 3,
    AF_PACKAGE    = 1 << 4,
    AF_EXTERN_C   = 1 << 5,
    AF_EXTERN_CPP = 1 << 6,
    AF_EXTERN_D   = 1 << 7,
    AF_FINAL      = 1 << 8,
    AF_OVERRIDE   = 1 << 9,
    AF_ABSTRACT   = 1 << 10,
    AF_CONST      = 1 << 11,
    AF_IMMUTABLE  = 1 << 12,
    AF_SHARED     = 1 << 13,
    AF_GSHARED    = 1 << 14,
    AF_INOUT      = 1 << 15,
    AF_REF        = 1 << 16,
    AF_OUT        = 1 << 17,
    AF_LAZY       = 1 << 18,
    AF_SCOPE      = 1 << 19,
    AF_AUTO       = 1 << 20,
    AF_ENUM       = 1 << 21,
    AF_MIXIN_TMPL = 1 << 22,
    AF_VARIADIC   = 1 << 23,
    AF_EXTERN_VAR = 1 << 24,
    AF_NOTHROW    = 1 << 25,
    AF_PURE       = 1 << 26,
    AF_EXPORT     = 1 << 27,
    AF_SYNCH      = 1 << 28,
    AF_FOREACH_REV = 1 << 29
}

struct AstNode {
    int    kind;
    int    line;
    int    name;      // interned string offset (or raw string offset for NK_STR_LIT)
    int    name2;     // secondary string (e.g., pragma mangle, alias target, file name, label)
    int    op;        // operator TokKind, prim type TokKind, or sub-kind
    int    flags;     // AttrFlags or literal flags
    int    a;         // primary child node (e.g., type / lhs / cond / callee / base)
    int    b;         // secondary child node (e.g., init / rhs / then / body)
    int    c;         // tertiary child node (e.g., else / step / upr / constraint)
    int    d;         // quaternary child node (e.g., tparams / catches / etc.)
    int    kidsStart; // start index in g_kids
    int    kidsLen;   // number of children in g_kids
    ulong  ival;      // integer literal value or strLen
    double fval;      // float literal value
    int    semaType;  // resolved TypeId (filled during sema)
    int    semaSym;   // resolved SymId (filled during sema)
}

__gshared AstNode* g_nodes;
__gshared int      g_n_nodes;
__gshared int      g_cap_nodes;

__gshared int*     g_kids;
__gshared int      g_n_kids;
__gshared int      g_cap_kids;

void astInit() {
    if (g_nodes != null) return;
    g_cap_nodes = 4194304;
    g_nodes = cast(AstNode*)calloc(cast(size_t)g_cap_nodes, AstNode.sizeof);
    if (g_nodes == null) fatalMsg("oom allocating AST nodes");
    g_n_nodes = 1; // 0 is NK_NONE

    g_cap_kids = 8388608;
    g_kids = cast(int*)malloc(cast(size_t)(g_cap_kids * int.sizeof));
    if (g_kids == null) fatalMsg("oom allocating AST kids");
    g_n_kids = 0;
}

int newNode(int kind, int line) {
    if (g_n_nodes >= g_cap_nodes) {
        int ncap = g_cap_nodes * 2;
        AstNode* nd = cast(AstNode*)realloc(g_nodes, cast(size_t)(ncap * AstNode.sizeof));
        if (nd == null) fatalMsg("oom growing AST nodes");
        g_nodes = nd;
        g_cap_nodes = ncap;
    }
    int id = g_n_nodes;
    g_n_nodes += 1;
    memset(&g_nodes[id], 0, AstNode.sizeof);
    g_nodes[id].kind = kind;
    g_nodes[id].line = line;
    return id;
}

struct KidBuf {
    int* data;
    int  len;
    int  cap;
}

void kbInit(ref KidBuf kb) {
    kb.cap = 16;
    kb.data = cast(int*)malloc(cast(size_t)(kb.cap * int.sizeof));
    kb.len = 0;
}

void kbPush(ref KidBuf kb, int id) {
    if (kb.len >= kb.cap) {
        int ncap = kb.cap * 2;
        if (ncap < 16) ncap = 16;
        int* nd = cast(int*)realloc(kb.data, cast(size_t)(ncap * int.sizeof));
        if (nd == null) fatalMsg("oom growing KidBuf");
        kb.data = nd;
        kb.cap = ncap;
    }
    kb.data[kb.len] = id;
    kb.len += 1;
}

void kbCommit(ref KidBuf kb, int nodeId) {
    if (kb.len <= 0) {
        g_nodes[nodeId].kidsStart = 0;
        g_nodes[nodeId].kidsLen = 0;
        if (kb.data != null) free(kb.data);
        kb.data = null;
        return;
    }
    if (g_n_kids + kb.len > g_cap_kids) {
        int ncap = g_cap_kids * 2;
        while (ncap < g_n_kids + kb.len) ncap *= 2;
        int* nd = cast(int*)realloc(g_kids, cast(size_t)(ncap * int.sizeof));
        if (nd == null) fatalMsg("oom growing AST kids");
        g_kids = nd;
        g_cap_kids = ncap;
    }
    int start = g_n_kids;
    memcpy(g_kids + start, kb.data, cast(size_t)(kb.len * int.sizeof));
    g_n_kids += kb.len;
    g_nodes[nodeId].kidsStart = start;
    g_nodes[nodeId].kidsLen = kb.len;
    if (kb.data != null) free(kb.data);
    kb.data = null;
}

int cloneNode(int id) {
    if (id <= 0) return 0;
    int nid = newNode(g_nodes[id].kind, g_nodes[id].line);
    // Copy scalar fields (careful: g_nodes may have been reallocated by newNode)
    g_nodes[nid].name = g_nodes[id].name;
    g_nodes[nid].name2 = g_nodes[id].name2;
    g_nodes[nid].op = g_nodes[id].op;
    g_nodes[nid].flags = g_nodes[id].flags;
    g_nodes[nid].ival = g_nodes[id].ival;
    g_nodes[nid].fval = g_nodes[id].fval;

    int oa = g_nodes[id].a;
    int ob = g_nodes[id].b;
    int oc = g_nodes[id].c;
    int od = g_nodes[id].d;
    int ks = g_nodes[id].kidsStart;
    int kl = g_nodes[id].kidsLen;

    int na = cloneNode(oa);
    int nb = cloneNode(ob);
    int nc = cloneNode(oc);
    int nd = cloneNode(od);
    g_nodes[nid].a = na;
    g_nodes[nid].b = nb;
    g_nodes[nid].c = nc;
    g_nodes[nid].d = nd;

    if (kl > 0) {
        KidBuf kb;
        kbInit(kb);
        for (int i = 0; i < kl; i++) {
            int kid = g_kids[ks + i];
            kbPush(kb, cloneNode(kid));
        }
        kbCommit(kb, nid);
    }
    return nid;
}
