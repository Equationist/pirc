// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT
//
// Stage-0 D -> PIR v1.0.0 HIR bootstrap compiler (d_s0): Type system,
// Symbol table, lexical scopes, struct/union/class layouts, and vtables.
module d_s0_types;

import d_s0_common;
import d_s0_lex;
import d_s0_ast;

// =========================================================================
// Semantic Type Representation
// =========================================================================

enum TypeKind {
    TY_ERR = 0,
    TY_VOID,
    TY_BOOL,
    TY_I8, TY_U8, TY_CHAR,
    TY_I16, TY_U16, TY_WCHAR,
    TY_I32, TY_U32, TY_DCHAR,
    TY_I64, TY_U64,
    TY_F32, TY_F64,
    TY_PTR,        // elem = target type
    TY_SLICE,      // elem = element type ({ i64 len, ptr data })
    TY_SARRAY,     // elem = element type, arrLen = static count
    TY_AARRAY,     // elem = value type, keyType = key type (opaque ptr at runtime)
    TY_STRUCT,     // sym = SymId (struct or union)
    TY_CLASS,      // sym = SymId (class or interface; value is ptr!)
    TY_ENUM,       // sym = SymId, elem = base int type
    TY_FUNC,       // retType = elem, params in g_type_params[pStart..pStart+pLen]
    TY_DELEGATE,   // retType = elem, params in g_type_params ({ ptr ctx, ptr fn })
    TY_NULL,       // typeof(null)
    TY_NORETURN,
    TY_TUPLE       // compile-time type tuple
}

struct SemType {
    int  kind;
    int  elem;       // pointee / slice elem / array elem / enum base / func ret
    int  keyType;    // AA key type
    int  sym;        // owning SymId for struct/union/class/interface/enum
    long arrLen;     // static array length
    long size;       // byte size
    int  alignBytes; // alignment in bytes
    int  flags;      // bit0=const, bit1=immutable, bit2=shared, bit3=externC, bit4=variadic, bit5=refRet
    int  pStart;     // start in g_type_params (for TY_FUNC/TY_DELEGATE/TY_TUPLE)
    int  pLen;       // count in g_type_params
}

struct TypeParamSlot {
    int typeId;
    int flags; // AF_REF, AF_OUT, AF_LAZY
}

__gshared SemType*       g_types;
__gshared int            g_n_types;
__gshared int            g_cap_types;

__gshared TypeParamSlot* g_type_params;
__gshared int            g_n_type_params;
__gshared int            g_cap_type_params;

// Built-in cached TypeIds
__gshared int g_ty_err;
__gshared int g_ty_void;
__gshared int g_ty_bool;
__gshared int g_ty_i8;
__gshared int g_ty_u8;
__gshared int g_ty_char;
__gshared int g_ty_i16;
__gshared int g_ty_u16;
__gshared int g_ty_wchar;
__gshared int g_ty_i32;
__gshared int g_ty_u32;
__gshared int g_ty_dchar;
__gshared int g_ty_i64;
__gshared int g_ty_u64;
__gshared int g_ty_f32;
__gshared int g_ty_f64;
__gshared int g_ty_voidptr;
__gshared int g_ty_charptr;
__gshared int g_ty_string;
__gshared int g_ty_null;
__gshared int g_ty_noreturn;

int newType(int kind, long sz, int al) {
    if (g_n_types >= g_cap_types) {
        int ncap = g_cap_types * 2;
        SemType* nd = cast(SemType*)realloc(g_types, cast(size_t)(ncap * SemType.sizeof));
        if (nd == null) fatalMsg("oom growing types");
        g_types = nd;
        g_cap_types = ncap;
    }
    int id = g_n_types;
    g_n_types += 1;
    memset(&g_types[id], 0, SemType.sizeof);
    g_types[id].kind = kind;
    g_types[id].size = sz;
    g_types[id].alignBytes = al;
    return id;
}

int addTypeParam(int tyId, int flags) {
    if (g_n_type_params >= g_cap_type_params) {
        int ncap = g_cap_type_params * 2;
        TypeParamSlot* nd = cast(TypeParamSlot*)realloc(g_type_params, cast(size_t)(ncap * TypeParamSlot.sizeof));
        if (nd == null) fatalMsg("oom growing type_params");
        g_type_params = nd;
        g_cap_type_params = ncap;
    }
    int id = g_n_type_params;
    g_n_type_params += 1;
    g_type_params[id].typeId = tyId;
    g_type_params[id].flags = flags;
    return id;
}

int makePtrType(int elem) {
    for (int i = 1; i < g_n_types; i++) {
        if (g_types[i].kind == TypeKind.TY_PTR && g_types[i].elem == elem && g_types[i].flags == 0) {
            return i;
        }
    }
    int t = newType(TypeKind.TY_PTR, cast(long)g_ptr_size, g_ptr_size);
    g_types[t].elem = elem;
    return t;
}

int makeSliceType(int elem) {
    for (int i = 1; i < g_n_types; i++) {
        if (g_types[i].kind == TypeKind.TY_SLICE && g_types[i].elem == elem && g_types[i].flags == 0) {
            return i;
        }
    }
    int t = newType(TypeKind.TY_SLICE, cast(long)(g_ptr_size * 2), g_ptr_size);
    g_types[t].elem = elem;
    return t;
}

int makeSArrayType(int elem, long len) {
    if (len < 0) len = 0;
    for (int i = 1; i < g_n_types; i++) {
        if (g_types[i].kind == TypeKind.TY_SARRAY && g_types[i].elem == elem && g_types[i].arrLen == len) {
            return i;
        }
    }
    long esz = g_types[elem].size;
    int eal = g_types[elem].alignBytes;
    if (eal < 1) eal = 1;
    int t = newType(TypeKind.TY_SARRAY, esz * len, eal);
    g_types[t].elem = elem;
    g_types[t].arrLen = len;
    return t;
}

int makeAArrayType(int valTy, int keyTy) {
    for (int i = 1; i < g_n_types; i++) {
        if (g_types[i].kind == TypeKind.TY_AARRAY && g_types[i].elem == valTy && g_types[i].keyType == keyTy) {
            return i;
        }
    }
    int t = newType(TypeKind.TY_AARRAY, cast(long)g_ptr_size, g_ptr_size);
    g_types[t].elem = valTy;
    g_types[t].keyType = keyTy;
    return t;
}

void typesInit() {
    if (g_types != null) return;
    g_cap_types = 65536;
    g_types = cast(SemType*)calloc(cast(size_t)g_cap_types, SemType.sizeof);
    g_n_types = 0;
    g_cap_type_params = 65536;
    g_type_params = cast(TypeParamSlot*)calloc(cast(size_t)g_cap_type_params, TypeParamSlot.sizeof);
    g_n_type_params = 0;

    g_ty_err      = newType(TypeKind.TY_ERR, 8, 8);
    g_ty_void     = newType(TypeKind.TY_VOID, 0, 1);
    g_ty_bool     = newType(TypeKind.TY_BOOL, 1, 1);
    g_ty_i8       = newType(TypeKind.TY_I8, 1, 1);
    g_ty_u8       = newType(TypeKind.TY_U8, 1, 1);
    g_ty_char     = newType(TypeKind.TY_CHAR, 1, 1);
    g_ty_i16      = newType(TypeKind.TY_I16, 2, 2);
    g_ty_u16      = newType(TypeKind.TY_U16, 2, 2);
    g_ty_wchar    = newType(TypeKind.TY_WCHAR, 2, 2);
    g_ty_i32      = newType(TypeKind.TY_I32, 4, 4);
    g_ty_u32      = newType(TypeKind.TY_U32, 4, 4);
    g_ty_dchar    = newType(TypeKind.TY_DCHAR, 4, 4);
    g_ty_i64      = newType(TypeKind.TY_I64, 8, 8);
    g_ty_u64      = newType(TypeKind.TY_U64, 8, 8);
    g_ty_f32      = newType(TypeKind.TY_F32, 4, 4);
    g_ty_f64      = newType(TypeKind.TY_F64, 8, 8);
    g_ty_voidptr  = makePtrType(g_ty_void);
    g_ty_charptr  = makePtrType(g_ty_char);
    g_ty_string   = makeSliceType(g_ty_char);
    g_ty_null     = newType(TypeKind.TY_NULL, cast(long)g_ptr_size, g_ptr_size);
    g_ty_noreturn = newType(TypeKind.TY_NORETURN, 0, 1);
}

bool isIntType(int tid) {
    if (tid <= 0) return false;
    tid = unwrapEnumType(tid);
    int k = g_types[tid].kind;
    return k == TypeKind.TY_BOOL ||
           (k >= TypeKind.TY_I8 && k <= TypeKind.TY_U64);
}

bool isUnsignedType(int tid) {
    if (tid <= 0) return false;
    tid = unwrapEnumType(tid);
    int k = g_types[tid].kind;
    return k == TypeKind.TY_BOOL || k == TypeKind.TY_U8 || k == TypeKind.TY_CHAR ||
           k == TypeKind.TY_U16 || k == TypeKind.TY_WCHAR ||
           k == TypeKind.TY_U32 || k == TypeKind.TY_DCHAR || k == TypeKind.TY_U64;
}

bool isFloatType(int tid) {
    if (tid <= 0) return false;
    tid = unwrapEnumType(tid);
    int k = g_types[tid].kind;
    return k == TypeKind.TY_F32 || k == TypeKind.TY_F64;
}

bool isAggValueType(int tid) {
    // Aggregates stored in memory & passed/returned by hidden ptr in internal cc
    if (tid <= 0) return false;
    tid = unwrapEnumType(tid);
    int k = g_types[tid].kind;
    return k == TypeKind.TY_STRUCT || k == TypeKind.TY_SLICE ||
           k == TypeKind.TY_SARRAY || k == TypeKind.TY_DELEGATE;
}

bool isPointerLikeType(int tid) {
    if (tid <= 0) return false;
    tid = unwrapEnumType(tid);
    int k = g_types[tid].kind;
    return k == TypeKind.TY_PTR || k == TypeKind.TY_CLASS ||
           k == TypeKind.TY_FUNC || k == TypeKind.TY_AARRAY ||
           k == TypeKind.TY_NULL || k == TypeKind.TY_ERR;
}

int unwrapEnumType(int tid) {
    while (tid > 0 && g_types[tid].kind == TypeKind.TY_ENUM) {
        int b = g_types[tid].elem;
        if (b <= 0) return g_ty_i32;
        tid = b;
    }
    return tid;
}

int commonArithType(int a, int b) {
    a = unwrapEnumType(a);
    b = unwrapEnumType(b);
    if (a == g_ty_f64 || b == g_ty_f64) return g_ty_f64;
    if (a == g_ty_f32 || b == g_ty_f32) return g_ty_f32;
    if (a == g_ty_u64 || b == g_ty_u64) return g_ty_u64;
    if (a == g_ty_i64 || b == g_ty_i64) return g_ty_i64;
    if (a == g_ty_u32 || b == g_ty_u32 || a == g_ty_dchar || b == g_ty_dchar) return g_ty_u32;
    return g_ty_i32;
}

// =========================================================================
// Symbol Table & Lexical Scope Tree
// =========================================================================

enum SymKind {
    SK_NONE = 0,
    SK_MODULE,
    SK_VAR,       // module global, static local, or local var
    SK_PARAM,     // function parameter
    SK_FIELD,     // struct/union/class field
    SK_FUNC,      // function or method or ctor/dtor
    SK_STRUCT,    // struct
    SK_UNION,     // union
    SK_CLASS,     // class
    SK_INTERFACE, // interface
    SK_ENUM,      // enum type
    SK_ENUM_MEM,  // enum member / manifest constant
    SK_ALIAS,     // alias to type or symbol
    SK_TEMPLATE,  // template / mixin template / template struct/class/func
    SK_IMPORT_MOD // imported module binding (or package prefix)
}

struct Symbol {
    int   kind;
    int   name;        // interned short name
    int   mangled;     // interned PIR symbol name (without '@')
    int   nodeId;      // originating AstNode id
    int   scopeId;     // enclosing ScopeId
    int   ownScope;    // ScopeId of members (for module/struct/class/enum/func)
    int   typeId;      // SemType id
    int   flags;       // AttrFlags
    int   ownerSym;    // owning struct/class/module SymId
    int   baseSym;     // base class SymId (for SK_CLASS)
    int   targetSym;   // alias target SymId or imported module SymId
    int   aliasThis;   // field/method name for `alias X this;`
    int   vtblIdx;     // virtual table slot index (0 = non-virtual, >=1 = vtable index)
    int   vtblLen;     // number of vtable entries (on SK_CLASS)
    int   vtblStart;   // start in g_vtbl_entries (on SK_CLASS)
    long  offset;      // byte offset (for SK_FIELD) or instance size (for SK_STRUCT/SK_CLASS)
    int   alignBytes;  // alignment (for SK_STRUCT/SK_CLASS)
    ulong cval;        // constant integer value (for SK_ENUM_MEM / manifest const)
    int   cstrOff;     // constant string offset (for manifest string const)
    int   cstrLen;     // constant string length
    int   nextInScope; // linked list of symbols in the same Scope
    int   nextOverload;// linked list of same-name overloads in the same Scope
    int   state;       // 0=unstarted, 1=in-progress, 2=done, 3=emitted
    int   layoutState; // 0=unlaid, 1=laying out, 2=laid out
    int   anonContainer; // for hoisted anon-union/struct fields: unnamed layout field SymId in parent
    int   localSlot;   // PIR stack slot / reg index during emit
}

struct Scope {
    int parent;        // enclosing ScopeId (0 = universe)
    int ownerSym;      // SymId owning this scope (module, class, struct, func, etc.)
    int firstSym;      // head of symbol linked list
    int lastSym;       // tail of symbol linked list
    int impStart;      // start in g_scope_imports
    int impLen;        // count of imported modules/scopes
    int impCap;
    int* imports;      // dynamic list of imported ScopeIds (or selective bindings)
    int pubImpLen;
    int pubImpCap;
    int* pubImports;   // subset of imports that are `public import` (searched transitively)
    bool isClassScope;
    bool isFuncScope;
    bool isModuleScope;
}

__gshared Symbol* g_syms;
__gshared int     g_n_syms;
__gshared int     g_cap_syms;

__gshared Scope*  g_scopes;
__gshared int     g_n_scopes;
__gshared int     g_cap_scopes;

// Vtable entries pool: stores Func SymId for each slot
__gshared int*    g_vtbl_entries;
__gshared int     g_n_vtbl_entries;
__gshared int     g_cap_vtbl_entries;

// Loaded modules list
enum MAX_MODS = 512;
__gshared int[MAX_MODS] g_mod_syms;
__gshared int           g_n_mods;
__gshared int           g_univ_scope;
__gshared int           g_object_mod_sym;
__gshared int           g_mangle_counter;

void symInit() {
    if (g_syms != null) return;
    g_cap_syms = 524288;
    g_syms = cast(Symbol*)calloc(cast(size_t)g_cap_syms, Symbol.sizeof);
    g_n_syms = 1;

    g_cap_scopes = 524288;
    g_scopes = cast(Scope*)calloc(cast(size_t)g_cap_scopes, Scope.sizeof);
    g_n_scopes = 1;

    g_cap_vtbl_entries = 131072;
    g_vtbl_entries = cast(int*)calloc(cast(size_t)g_cap_vtbl_entries, int.sizeof);
    g_n_vtbl_entries = 0;

    g_univ_scope = newScope(0, 0);
}

int newScope(int parent, int ownerSym) {
    if (g_n_scopes >= g_cap_scopes) {
        int ncap = g_cap_scopes * 2;
        Scope* nd = cast(Scope*)realloc(g_scopes, cast(size_t)(ncap * Scope.sizeof));
        if (nd == null) fatalMsg("oom growing scopes");
        g_scopes = nd;
        g_cap_scopes = ncap;
    }
    int id = g_n_scopes;
    g_n_scopes += 1;
    memset(&g_scopes[id], 0, Scope.sizeof);
    g_scopes[id].parent = parent;
    g_scopes[id].ownerSym = ownerSym;
    return id;
}

void scopeAddImport(int scopeId, int targetScopeId) {
    if (scopeId <= 0 || targetScopeId <= 0 || scopeId == targetScopeId) return;
    // Deduplicate
    for (int i = 0; i < g_scopes[scopeId].impLen; i++) {
        if (g_scopes[scopeId].imports[i] == targetScopeId) return;
    }
    if (g_scopes[scopeId].impLen >= g_scopes[scopeId].impCap) {
        int ncap = g_scopes[scopeId].impCap * 2;
        if (ncap < 8) ncap = 8;
        int* nd = cast(int*)realloc(g_scopes[scopeId].imports, cast(size_t)(ncap * int.sizeof));
        if (nd == null) fatalMsg("oom growing scope imports");
        g_scopes[scopeId].imports = nd;
        g_scopes[scopeId].impCap = ncap;
    }
    g_scopes[scopeId].imports[g_scopes[scopeId].impLen] = targetScopeId;
    g_scopes[scopeId].impLen += 1;
}

void scopeAddPubImport(int scopeId, int targetScopeId) {
    if (scopeId <= 0 || targetScopeId <= 0 || scopeId == targetScopeId) return;
    for (int i = 0; i < g_scopes[scopeId].pubImpLen; i++) {
        if (g_scopes[scopeId].pubImports[i] == targetScopeId) return;
    }
    if (g_scopes[scopeId].pubImpLen >= g_scopes[scopeId].pubImpCap) {
        int ncap = g_scopes[scopeId].pubImpCap * 2;
        if (ncap < 4) ncap = 4;
        int* nd = cast(int*)realloc(g_scopes[scopeId].pubImports, cast(size_t)(ncap * int.sizeof));
        if (nd == null) fatalMsg("oom growing scope pubImports");
        g_scopes[scopeId].pubImports = nd;
        g_scopes[scopeId].pubImpCap = ncap;
    }
    g_scopes[scopeId].pubImports[g_scopes[scopeId].pubImpLen] = targetScopeId;
    g_scopes[scopeId].pubImpLen += 1;
}

int newSym(int kind, int name, int scopeId, int nodeId) {
    if (g_n_syms >= g_cap_syms) {
        int ncap = g_cap_syms * 2;
        Symbol* nd = cast(Symbol*)realloc(g_syms, cast(size_t)(ncap * Symbol.sizeof));
        if (nd == null) fatalMsg("oom growing symbols");
        g_syms = nd;
        g_cap_syms = ncap;
    }
    int id = g_n_syms;
    g_n_syms += 1;
    memset(&g_syms[id], 0, Symbol.sizeof);
    g_syms[id].kind = kind;
    g_syms[id].name = name;
    g_syms[id].scopeId = scopeId;
    g_syms[id].nodeId = nodeId;

    if (scopeId > 0) {
        // Check for existing same-name function/template overload in this scope
        int prevHead = 0;
        if (name != 0 && (kind == SymKind.SK_FUNC || kind == SymKind.SK_TEMPLATE)) {
            int cur = g_scopes[scopeId].firstSym;
            while (cur > 0) {
                if (g_syms[cur].name == name &&
                    (g_syms[cur].kind == SymKind.SK_FUNC || g_syms[cur].kind == SymKind.SK_TEMPLATE)) {
                    prevHead = cur;
                    break;
                }
                cur = g_syms[cur].nextInScope;
            }
        }
        if (prevHead > 0) {
            // Chain onto overload list of prevHead
            int tail = prevHead;
            while (g_syms[tail].nextOverload > 0) tail = g_syms[tail].nextOverload;
            g_syms[tail].nextOverload = id;
        } else {
            if (g_scopes[scopeId].firstSym == 0) {
                g_scopes[scopeId].firstSym = id;
                g_scopes[scopeId].lastSym = id;
            } else {
                g_syms[g_scopes[scopeId].lastSym].nextInScope = id;
                g_scopes[scopeId].lastSym = id;
            }
        }
    }
    return id;
}

int scopeLookupLocal(int scopeId, int name) {
    if (scopeId <= 0 || name == 0) return 0;
    int cur = g_scopes[scopeId].firstSym;
    int firstAlias = 0;
    while (cur > 0) {
        if (g_syms[cur].name == name) {
            if (g_syms[cur].kind == SymKind.SK_ALIAS &&
                (g_scopes[scopeId].isClassScope ||
                 (g_syms[cur].nodeId > 0 && g_nodes[g_syms[cur].nodeId].kind == NodeKind.NK_IMPORT_BIND))) {
                if (firstAlias == 0) firstAlias = cur;
            } else {
                return cur;
            }
        }
        cur = g_syms[cur].nextInScope;
    }
    return firstAlias;
}

int lookupInClassChain(int classSym, int name) {
    int cur = classSym;
    int guard = 0;
    while (cur > 0 && guard < 64) {
        guard += 1;
        int sc = g_syms[cur].ownScope;
        int found = scopeLookupLocal(sc, name);
        if (found > 0) return found;
        cur = g_syms[cur].baseSym;
    }
    return 0;
}

// Lookup walking enclosing scopes + imported scopes + object.d
int scopeLookupModule(int scopeId, int name) {
    int sc = scopeId;
    int guard = 0;
    while (sc > 0 && guard < 128) {
        guard += 1;
        if (g_scopes[sc].isModuleScope) return scopeLookup(sc, name);
        sc = g_scopes[sc].parent;
    }
    return scopeLookup(scopeId, name);
}

int scopeLookupInImported(int impSc, int name, int depth) {
    if (impSc <= 0 || depth > 6) return 0;
    int f = scopeLookupLocal(impSc, name);
    if (f > 0) {
        if (!(g_syms[f].kind == SymKind.SK_ALIAS && g_syms[f].nodeId > 0 &&
              g_nodes[g_syms[f].nodeId].kind == NodeKind.NK_IMPORT_BIND &&
              (g_syms[f].flags & AttrFlags.AF_PUBLIC) == 0)) {
            return f;
        }
    }
    for (int j = 0; j < g_scopes[impSc].pubImpLen; j++) {
        f = scopeLookupInImported(g_scopes[impSc].pubImports[j], name, depth + 1);
        if (f > 0) return f;
    }
    return 0;
}

int scopeLookup(int scopeId, int name) {
    if (name == 0) return 0;
    int sc = scopeId;
    int guard = 0;
    while (sc > 0 && guard < 128) {
        guard += 1;
        // 1. Direct local lookup
        int f = scopeLookupLocal(sc, name);
        if (f > 0) return f;
        // 2. If class scope, walk base class chain
        if (g_scopes[sc].isClassScope && g_scopes[sc].ownerSym > 0) {
            int bc = g_syms[g_scopes[sc].ownerSym].baseSym;
            if (bc > 0) {
                f = lookupInClassChain(bc, name);
                if (f > 0) return f;
            }
        }
        // 3. Imported scopes attached to this scope (following public imports transitively)
        for (int i = 0; i < g_scopes[sc].impLen; i++) {
            int impSc = g_scopes[sc].imports[i];
            f = scopeLookupInImported(impSc, name, 0);
            if (f > 0) return f;
        }
        sc = g_scopes[sc].parent;
    }
    // 4. Implicit object.d lookup
    if (g_object_mod_sym > 0 && g_syms[g_object_mod_sym].ownScope > 0) {
        int f = scopeLookupLocal(g_syms[g_object_mod_sym].ownScope, name);
        if (f > 0) return f;
    }
    return 0;
}

int scopeLookupUfcs(int scopeId, int name) {
    if (name == 0) return 0;
    int sc = scopeId;
    int guard = 0;
    while (sc > 0 && guard < 128) {
        guard += 1;
        // UFCS only considers module-scope symbols and imports (including local imports/selective binds),
        // never local variables, parameters, or enclosing class/struct fields/methods.
        if (g_scopes[sc].isModuleScope) {
            int f = scopeLookupLocal(sc, name);
            if (f > 0) return f;
        } else {
            int f = scopeLookupLocal(sc, name);
            if (f > 0 && g_syms[f].kind == SymKind.SK_ALIAS && g_syms[f].nodeId > 0 &&
                g_nodes[g_syms[f].nodeId].kind == NodeKind.NK_IMPORT_BIND) {
                return f;
            }
        }
        for (int i = 0; i < g_scopes[sc].impLen; i++) {
            int impSc = g_scopes[sc].imports[i];
            int f = scopeLookupInImported(impSc, name, 0);
            if (f > 0) return f;
        }
        sc = g_scopes[sc].parent;
    }
    if (g_object_mod_sym > 0 && g_syms[g_object_mod_sym].ownScope > 0) {
        int f = scopeLookupLocal(g_syms[g_object_mod_sym].ownScope, name);
        if (f > 0) return f;
    }
    return 0;
}

int makeMangledName(int modName, int ownerName, int name, int flags, int pragmaMangle) {
    if (pragmaMangle != 0) return spIntern(spAt(pragmaMangle));
    if ((flags & AttrFlags.AF_EXTERN_C) != 0 && ownerName == 0) return spIntern(spAt(name));
    g_mangle_counter += 1;
    StrBuf sb;
    sbInit(sb);
    sbStr(sb, "_D_");
    if (modName != 0) {
        const(char)* ms = spAt(modName);
        for (long i = 0; ms[i] != 0; i++) {
            ubyte ch = cast(ubyte)ms[i];
            sbChar(sb, (ch == '.') ? cast(ubyte)'_' : ch);
        }
        sbChar(sb, '_');
    }
    if (ownerName != 0) {
        sbStr(sb, spAt(ownerName));
        sbChar(sb, '_');
    }
    sbStr(sb, spAt(name));
    sbChar(sb, '_');
    sbInt(sb, cast(long)g_mangle_counter);
    int r = spInternN(sb.data, sb.len);
    free(sb.data);
    return r;
}

// =========================================================================
// Layout Computation (Structs, Unions, Classes, Vtables)
// =========================================================================

long alignUp(long v, int al) {
    if (al <= 1) return v;
    long a = cast(long)al;
    return (v + a - 1) & ~(a - 1);
}

void layoutStructOrUnion(int symId) {
    if (symId <= 0 || g_syms[symId].layoutState == 2) return;
    if (g_syms[symId].layoutState == 1) return; // break cycle
    g_syms[symId].layoutState = 1;

    bool isUnion = (g_syms[symId].kind == SymKind.SK_UNION);
    int sc = g_syms[symId].ownScope;
    long off = 0;
    long maxSz = 0;
    int maxAl = 1;

    int cur = g_scopes[sc].firstSym;
    while (cur > 0) {
        if (g_syms[cur].kind == SymKind.SK_FIELD && (g_syms[cur].flags & 0x20000000) == 0) {
            int fty = g_syms[cur].typeId;
            if (fty > 0 && g_types[fty].kind == TypeKind.TY_STRUCT && g_types[fty].sym > 0) {
                layoutStructOrUnion(g_types[fty].sym);
            } else if (fty > 0 && g_types[fty].kind == TypeKind.TY_SARRAY) {
                int et = g_types[fty].elem;
                if (et > 0 && g_types[et].kind == TypeKind.TY_STRUCT && g_types[et].sym > 0) {
                    layoutStructOrUnion(g_types[et].sym);
                }
                if (et > 0 && g_types[et].size > 0) {
                    g_types[fty].size = g_types[et].size * g_types[fty].arrLen;
                    g_types[fty].alignBytes = g_types[et].alignBytes;
                }
            }
            long fsz = (fty > 0) ? g_types[fty].size : cast(long)g_ptr_size;
            int fal = (fty > 0) ? g_types[fty].alignBytes : g_ptr_size;
            if (fal < 1) fal = 1;
            if (fal > maxAl) maxAl = fal;
            if (isUnion) {
                g_syms[cur].offset = 0;
                if (fsz > maxSz) maxSz = fsz;
            } else {
                off = alignUp(off, fal);
                g_syms[cur].offset = off;
                off += fsz;
            }
        }
        cur = g_syms[cur].nextInScope;
    }
    // Update offsets & types of fields hoisted from anonymous unions/structs
    cur = g_scopes[sc].firstSym;
    while (cur > 0) {
        if (g_syms[cur].kind == SymKind.SK_FIELD && (g_syms[cur].flags & 0x20000000) != 0) {
            int tf = g_syms[cur].targetSym;
            int cf = g_syms[cur].anonContainer;
            if (tf > 0 && cf > 0) {
                g_syms[cur].typeId = g_syms[tf].typeId;
                g_syms[cur].offset = g_syms[cf].offset + g_syms[tf].offset;
            }
        }
        cur = g_syms[cur].nextInScope;
    }

    long total = isUnion ? alignUp(maxSz, maxAl) : alignUp(off, maxAl);
    if (total == 0) total = 1; // D empty struct has sizeof == 1
    g_syms[symId].offset = total;
    g_syms[symId].alignBytes = maxAl;
    int tid = g_syms[symId].typeId;
    if (tid > 0) {
        g_types[tid].size = total;
        g_types[tid].alignBytes = maxAl;
    }
    g_syms[symId].layoutState = 2;
}

void layoutClassAndVtable(int symId) {
    if (symId <= 0 || g_syms[symId].layoutState == 2) return;
    if (g_syms[symId].layoutState == 1) return;
    g_syms[symId].layoutState = 1;

    int baseSym = g_syms[symId].baseSym;
    long off = 0;
    int maxAl = g_ptr_size;

    // Temporary vtable entries buffer
    KidBuf vtbl;
    kbInit(vtbl);
    kbPush(vtbl, 0); // slot 0 reserved for ClassInfo pointer!

    if (baseSym > 0) {
        layoutClassAndVtable(baseSym);
        off = g_syms[baseSym].offset;
        if (g_syms[baseSym].alignBytes > maxAl) maxAl = g_syms[baseSym].alignBytes;
        int bStart = g_syms[baseSym].vtblStart;
        int bLen = g_syms[baseSym].vtblLen;
        for (int i = 1; i < bLen; i++) {
            kbPush(vtbl, g_vtbl_entries[bStart + i]);
        }
    } else {
        // Root class layout:
        //   offset 0: vptr (ptr)
        //   offset 8: monitor (ptr) for extern(D), or 8 bytes for extern(C++) too (simplifies universal Object header)
        off = cast(long)(g_ptr_size * 2);
    }

    int sc = g_syms[symId].ownScope;
    int cur = g_scopes[sc].firstSym;
    while (cur > 0) {
        if (g_syms[cur].kind == SymKind.SK_FIELD && (g_syms[cur].flags & 0x20000000) == 0) {
            int fty = g_syms[cur].typeId;
            if (fty > 0 && g_types[fty].kind == TypeKind.TY_STRUCT && g_types[fty].sym > 0) {
                layoutStructOrUnion(g_types[fty].sym);
            } else if (fty > 0 && g_types[fty].kind == TypeKind.TY_SARRAY) {
                int et = g_types[fty].elem;
                if (et > 0 && g_types[et].kind == TypeKind.TY_STRUCT && g_types[et].sym > 0) {
                    layoutStructOrUnion(g_types[et].sym);
                }
                if (et > 0 && g_types[et].size > 0) {
                    g_types[fty].size = g_types[et].size * g_types[fty].arrLen;
                    g_types[fty].alignBytes = g_types[et].alignBytes;
                }
            }
            long fsz = (fty > 0) ? g_types[fty].size : cast(long)g_ptr_size;
            int fal = (fty > 0) ? g_types[fty].alignBytes : g_ptr_size;
            if (fal < 1) fal = 1;
            if (fal > maxAl) maxAl = fal;
            off = alignUp(off, fal);
            g_syms[cur].offset = off;
            off += fsz;
        } else if (g_syms[cur].kind == SymKind.SK_FIELD && (g_syms[cur].flags & 0x20000000) != 0) {
            // Hoisted anon-union/struct field: updated right below
        } else if (g_syms[cur].kind == SymKind.SK_FUNC) {
            // Walk overload chain for this method name
            int fn = cur;
            while (fn > 0) {
                int fl = g_syms[fn].flags;
                bool isCtorOrDtor = spEqStr(g_syms[fn].name, "__ctor") || spEqStr(g_syms[fn].name, "__dtor");
                bool canOverride = !isCtorOrDtor && (fl & AttrFlags.AF_STATIC) == 0 && (fl & AttrFlags.AF_PRIVATE) == 0;
                bool canIntroduceSlot = canOverride && (fl & AttrFlags.AF_FINAL) == 0;
                if (canOverride) {
                    // Check if overriding a base class virtual slot (match by name + param count + param types).
                    // Note: in D, `override final` (or `final` matching a base virtual) STILL updates the base vtable slot!
                    int matchSlot = -1;
                    int fnTy = g_syms[fn].typeId;
                    for (int s = 1; s < vtbl.len; s++) {
                        int bfn = vtbl.data[s];
                        if (bfn > 0 && g_syms[bfn].name == g_syms[fn].name) {
                            int bTy = g_syms[bfn].typeId;
                            if (fnTy > 0 && bTy > 0 && g_types[fnTy].pLen == g_types[bTy].pLen) {
                                bool allMatch = true;
                                for (int pi = 0; pi < g_types[fnTy].pLen; pi++) {
                                    int pt1 = g_type_params[g_types[fnTy].pStart + pi].typeId;
                                    int pt2 = g_type_params[g_types[bTy].pStart + pi].typeId;
                                    if (pt1 != pt2) {
                                        allMatch = false;
                                        break;
                                    }
                                }
                                if (allMatch) {
                                    matchSlot = s;
                                    break;
                                }
                            }
                        }
                    }
                    if (matchSlot > 0) {
                        vtbl.data[matchSlot] = fn;
                        g_syms[fn].vtblIdx = matchSlot;
                    } else if (canIntroduceSlot) {
                        g_syms[fn].vtblIdx = vtbl.len;
                        kbPush(vtbl, fn);
                    }
                }
                fn = g_syms[fn].nextOverload;
            }
        }
        cur = g_syms[cur].nextInScope;
    }

    // Update offsets & types of fields hoisted from anonymous unions/structs
    cur = g_scopes[sc].firstSym;
    while (cur > 0) {
        if (g_syms[cur].kind == SymKind.SK_FIELD && (g_syms[cur].flags & 0x20000000) != 0) {
            int tf = g_syms[cur].targetSym;
            int cf = g_syms[cur].anonContainer;
            if (tf > 0 && cf > 0) {
                g_syms[cur].typeId = g_syms[tf].typeId;
                g_syms[cur].offset = g_syms[cf].offset + g_syms[tf].offset;
            }
        }
        cur = g_syms[cur].nextInScope;
    }

    off = alignUp(off, maxAl);
    g_syms[symId].offset = off;
    g_syms[symId].alignBytes = maxAl;

    // Commit vtable entries
    if (g_n_vtbl_entries + vtbl.len > g_cap_vtbl_entries) {
        int ncap = g_cap_vtbl_entries * 2;
        while (ncap < g_n_vtbl_entries + vtbl.len) ncap *= 2;
        int* nd = cast(int*)realloc(g_vtbl_entries, cast(size_t)(ncap * int.sizeof));
        if (nd == null) fatalMsg("oom growing vtbl entries");
        g_vtbl_entries = nd;
        g_cap_vtbl_entries = ncap;
    }
    int vStart = g_n_vtbl_entries;
    for (int i = 0; i < vtbl.len; i++) {
        g_vtbl_entries[g_n_vtbl_entries] = vtbl.data[i];
        g_n_vtbl_entries += 1;
    }
    free(vtbl.data);
    g_syms[symId].vtblStart = vStart;
    g_syms[symId].vtblLen = vtbl.len;
    g_syms[symId].layoutState = 2;
}
