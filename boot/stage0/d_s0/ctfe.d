// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT
//
// Stage-0 D -> PIR v1.0.0 HIR bootstrap compiler (d_s0): CTFE evaluator,
// is(...) type-pattern matcher, __traits(...) evaluator, and string mixin expander.
module d_s0_ctfe;

import d_s0_common;
import d_s0_lex;
import d_s0_ast;
import d_s0_parse_expr;
import d_s0_parse_decl;
import d_s0_types;

// Forward declarations from sema.d
int resolveTypeNode(int nodeId, int scopeId);
int resolveSymInExpr(int nodeId, int scopeId);
int resolveExprType(int nodeId, int scopeId);
int unwrapAliasSym(int symId);
int lookupMemberSym(int typeId, int name, int scopeId);
int evalTypeToString(int tid);
void resolveSymbolDecl(int symId);

// =========================================================================
// CTFE Value Representation
// =========================================================================

enum CtValKind {
    CV_NONE = 0,
    CV_INT,
    CV_BOOL,
    CV_FLOAT,
    CV_STR,
    CV_TYPE,
    CV_STRLIST, // e.g. result of __traits(allMembers, S)
    CV_FUNC,    // function symbol pointer (&identifier)
    CV_ARRAY,   // array of CtVals (stored in g_ct_vals)
    CV_STRUCT   // struct instance (fields stored in g_ct_vals, typeId = struct typeId, ival = struct sym)
}

struct CtVal {
    int    kind;
    long   ival;
    ulong  uval;
    double fval;
    int    strOff; // raw offset in g_sp
    int    strLen;
    int    typeId;
    int    listStart;
    int    listLen;
}

__gshared int*   g_ct_strlist;
__gshared int    g_n_ct_strlist;
__gshared int    g_cap_ct_strlist;
__gshared CtVal* g_ct_vals;
__gshared int    g_n_ct_vals;
__gshared int    g_cap_ct_vals;

void ctInit() {
    if (g_ct_strlist == null) {
        g_cap_ct_strlist = 16384;
        g_ct_strlist = cast(int*)malloc(cast(size_t)(g_cap_ct_strlist * int.sizeof));
        g_n_ct_strlist = 0;
    }
    if (g_ct_vals == null) {
        g_cap_ct_vals = 32768;
        g_ct_vals = cast(CtVal*)malloc(cast(size_t)(g_cap_ct_vals * CtVal.sizeof));
        g_n_ct_vals = 0;
    }
}

int ctAllocVals(int count) {
    ctInit();
    if (g_n_ct_vals + count >= g_cap_ct_vals) {
        int ncap = g_cap_ct_vals * 2;
        while (ncap < g_n_ct_vals + count + 64) ncap *= 2;
        CtVal* nd = cast(CtVal*)realloc(g_ct_vals, cast(size_t)(ncap * CtVal.sizeof));
        if (nd == null) fatalMsg("oom ct_vals");
        g_ct_vals = nd;
        g_cap_ct_vals = ncap;
    }
    int start = g_n_ct_vals;
    g_n_ct_vals += count;
    for (int i = 0; i < count; i++) {
        memset(&g_ct_vals[start + i], 0, CtVal.sizeof);
    }
    return start;
}

void ctPushStr(int strOff) {
    if (g_n_ct_strlist >= g_cap_ct_strlist) {
        int ncap = g_cap_ct_strlist * 2;
        int* nd = cast(int*)realloc(g_ct_strlist, cast(size_t)(ncap * int.sizeof));
        if (nd == null) fatalMsg("oom ct_strlist");
        g_ct_strlist = nd;
        g_cap_ct_strlist = ncap;
    }
    g_ct_strlist[g_n_ct_strlist] = strOff;
    g_n_ct_strlist += 1;
}

CtVal ctInt(long v) {
    CtVal r;
    r.kind = CtValKind.CV_INT;
    r.ival = v;
    r.uval = cast(ulong)v;
    return r;
}

CtVal ctBool(bool b) {
    CtVal r;
    r.kind = CtValKind.CV_BOOL;
    r.ival = b ? 1 : 0;
    r.uval = b ? 1u : 0u;
    return r;
}

CtVal ctStr(const(char)* s, long n) {
    CtVal r;
    r.kind = CtValKind.CV_STR;
    r.strOff = spAddRawN(s, n);
    r.strLen = cast(int)n;
    return r;
}

CtVal ctStrOff(int off, int len) {
    CtVal r;
    r.kind = CtValKind.CV_STR;
    r.strOff = off;
    r.strLen = len;
    return r;
}

bool ctIsTrue(CtVal v) {
    if (v.kind == CtValKind.CV_BOOL || v.kind == CtValKind.CV_INT) return v.ival != 0;
    if (v.kind == CtValKind.CV_STR) return v.strOff > 0 || v.strLen > 0;
    if (v.kind == CtValKind.CV_TYPE) return v.typeId > 0 && v.typeId != g_ty_err;
    return false;
}

// =========================================================================
// CTFE Local Variable Environment (for interpreting small CTFE functions)
// =========================================================================

enum MAX_CT_VARS = 256;

struct CtEnv {
    int[MAX_CT_VARS]   names;
    CtVal[MAX_CT_VARS] vals;
    int                nVars;
    bool               returned;
    CtVal              retVal;
    int                depth;
}

int ctEnvFind(ref CtEnv env, int name) {
    for (int i = env.nVars - 1; i >= 0; i--) {
        if (env.names[i] == name) return i;
    }
    return -1;
}

void ctEnvSet(ref CtEnv env, int name, CtVal v) {
    int idx = ctEnvFind(env, name);
    if (idx >= 0) {
        env.vals[idx] = v;
        return;
    }
    if (env.nVars < MAX_CT_VARS) {
        env.names[env.nVars] = name;
        env.vals[env.nVars] = v;
        env.nVars += 1;
    }
}

// =========================================================================
// String Import Helper: import("VERSION")
// =========================================================================

CtVal evalStringImport(const(char)* fname) {
    for (int i = 0; i < g_n_str_import_paths; i++) {
        StrBuf path;
        sbInit(path);
        sbStr(path, spAt(g_str_import_paths[i]));
        sbChar(path, '/');
        sbStr(path, fname);
        long flen = 0;
        char* data = readEntireFile(path.data, flen);
        free(path.data);
        if (data != null) {
            CtVal r = ctStr(data, flen);
            free(data);
            return r;
        }
    }
    // Fallback for VERSION if -J not specified
    if (strcmp(fname, "VERSION") == 0) {
        return ctStr("v2.114.0", 8);
    }
    if (strcmp(fname, "SYSCONFDIR.imp") == 0) {
        return ctStr("/etc", 4);
    }
    return ctStr("", 0);
}

// =========================================================================
// Built-in BitFields Generator (exact match to dmd.common.bitfields.generateBitFields)
// =========================================================================

int bitWidthForType(int tid) {
    if (tid <= 0) return 1;
    int k = g_types[tid].kind;
    if (k == TypeKind.TY_BOOL) return 1;
    if (k == TypeKind.TY_ENUM) {
        // Compute max enumerator value in enum
        int esym = g_types[tid].sym;
        ulong maxv = 1;
        if (esym > 0 && g_syms[esym].ownScope > 0) {
            int cur = g_scopes[g_syms[esym].ownScope].firstSym;
            while (cur > 0) {
                if (g_syms[cur].cval > maxv) maxv = g_syms[cur].cval;
                cur = g_syms[cur].nextInScope;
            }
        }
        int bits = 1;
        ulong t = maxv;
        while (t > 1) { t >>>= 1; bits += 1; }
        if ((cast(ulong)1 << bits) <= maxv) bits += 1;
        return bits;
    }
    if (k == TypeKind.TY_U8 || k == TypeKind.TY_I8 || k == TypeKind.TY_CHAR) return 8;
    if (k == TypeKind.TY_U16 || k == TypeKind.TY_I16 || k == TypeKind.TY_WCHAR) return 16;
    if (k == TypeKind.TY_U32 || k == TypeKind.TY_I32 || k == TypeKind.TY_DCHAR) return 32;
    return 8;
}

CtVal evalGenerateBitFields(int sTypeId, int tTypeId, const(char)* fieldArg, int bitOff) {
    StrBuf sb;
    sbInit(sb);
    const(char)* fieldName = (fieldArg != null && fieldArg[0] != 0) ? fieldArg : "bitFields";
    const(char)* tName = spAt(evalTypeToString(tTypeId));

    sbStr(sb, "extern (C++) pure nothrow @nogc @safe final {\n");

    ulong initVal = 0;
    int curOff = bitOff;

    if (sTypeId > 0 && g_types[sTypeId].kind == TypeKind.TY_STRUCT && g_types[sTypeId].sym > 0) {
        int sSym = g_types[sTypeId].sym;
        resolveSymbolDecl(sSym);
        int sc = g_syms[sSym].ownScope;
        int cur = g_scopes[sc].firstSym;
        while (cur > 0) {
            if (g_syms[cur].kind == SymKind.SK_FIELD) {
                int fty = g_syms[cur].typeId;
                int bsz = bitWidthForType(fty);
                ulong mask = (cast(ulong)1 << bsz) - 1u;
                const(char)* mname = spAt(g_syms[cur].name);
                const(char)* mtype = spAt(evalTypeToString(fty));

                // Evaluate default initializer if present on field AST node
                int fnode = g_syms[cur].nodeId;
                if (fnode > 0 && g_nodes[fnode].b > 0) {
                    CtEnv dummy;
                    dummy.nVars = 0; dummy.returned = false; dummy.depth = 0;
                    CtVal dv = evalCtfeExpr(g_nodes[fnode].b, sc, dummy);
                    if (dv.kind == CtValKind.CV_INT || dv.kind == CtValKind.CV_BOOL) {
                        initVal |= ((dv.uval & mask) << curOff);
                    }
                }

                // Getter: MType name() const scope { return cast(MType)((field >>> shift) & mask); }
                sbStr(sb, mtype); sbChar(sb, ' '); sbStr(sb, mname);
                sbStr(sb, "() const scope { return cast("); sbStr(sb, mtype);
                sbStr(sb, ")(("); sbStr(sb, fieldName); sbStr(sb, " >>> ");
                sbInt(sb, cast(long)curOff); sbStr(sb, ") & ");
                sbUInt(sb, mask); sbStr(sb, "); }\n");

                // Setter: MType name(MType v) scope { field &= ~(mask << shift); field |= (cast(T)v) << shift; return v; }
                sbStr(sb, mtype); sbChar(sb, ' '); sbStr(sb, mname);
                sbChar(sb, '('); sbStr(sb, mtype); sbStr(sb, " v) scope { ");
                sbStr(sb, fieldName); sbStr(sb, " &= ~("); sbUInt(sb, mask);
                sbStr(sb, " << "); sbInt(sb, cast(long)curOff); sbStr(sb, "); ");
                sbStr(sb, fieldName); sbStr(sb, " |= (cast("); sbStr(sb, tName);
                sbStr(sb, ")v) << "); sbInt(sb, cast(long)curOff);
                sbStr(sb, "; return v; }\n");

                curOff += bsz;
            }
            cur = g_syms[cur].nextInScope;
        }
    }

    sbStr(sb, "}\n");
    if (fieldArg == null || fieldArg[0] == 0) {
        sbStr(sb, "private "); sbStr(sb, tName); sbChar(sb, ' ');
        sbStr(sb, fieldName); sbStr(sb, " = "); sbUInt(sb, initVal); sbStr(sb, ";\n");
    }

    CtVal res = ctStr(sb.data, sb.len);
    free(sb.data);
    return res;
}

// =========================================================================
// is(...) Expression Evaluator
// =========================================================================

bool typesEqual(int a, int b) {
    if (a == b) return true;
    if (a <= 0 || b <= 0) return false;
    if (g_types[a].kind != g_types[b].kind) return false;
    int k = g_types[a].kind;
    if (k == TypeKind.TY_PTR || k == TypeKind.TY_SLICE) return typesEqual(g_types[a].elem, g_types[b].elem);
    if (k == TypeKind.TY_SARRAY) return g_types[a].arrLen == g_types[b].arrLen && typesEqual(g_types[a].elem, g_types[b].elem);
    if (k == TypeKind.TY_STRUCT || k == TypeKind.TY_CLASS || k == TypeKind.TY_ENUM) return g_types[a].sym == g_types[b].sym;
    return true;
}

bool typesConvertible(int fromTy, int toTy) {
    if (typesEqual(fromTy, toTy)) return true;
    if (fromTy <= 0 || toTy <= 0) return false;
    int fk = g_types[fromTy].kind;
    int tk = g_types[toTy].kind;
    if (fk == TypeKind.TY_ENUM) return typesConvertible(g_types[fromTy].elem, toTy);
    if (isIntType(fromTy) && isIntType(toTy)) return true;
    if ((isIntType(fromTy) || isFloatType(fromTy)) && isFloatType(toTy)) return true;
    if (fk == TypeKind.TY_NULL && (isPointerLikeType(toTy) || tk == TypeKind.TY_SLICE)) return true;
    if (fk == TypeKind.TY_PTR && tk == TypeKind.TY_PTR && g_types[toTy].elem == g_ty_void) return true;
    if (fk == TypeKind.TY_SLICE && tk == TypeKind.TY_SLICE &&
        (g_types[fromTy].elem == g_ty_void || g_types[toTy].elem == g_ty_void ||
         typesConvertible(g_types[fromTy].elem, g_types[toTy].elem))) return true;
    if (fk == TypeKind.TY_SARRAY && tk == TypeKind.TY_SLICE &&
        typesConvertible(g_types[fromTy].elem, g_types[toTy].elem)) return true;
    if (fk == TypeKind.TY_CLASS && tk == TypeKind.TY_CLASS) {
        int cur = g_types[fromTy].sym;
        int target = g_types[toTy].sym;
        int guard = 0;
        while (cur > 0 && guard < 64) {
            if (cur == target) return true;
            cur = g_syms[cur].baseSym;
            guard += 1;
        }
    }
    return false;
}

bool evalIsExpr(int nodeId, int scopeId) {
    int tnode = g_nodes[nodeId].a;
    int tid = resolveTypeNode(tnode, scopeId);
    if (tid <= 0 || tid == g_ty_err) return false;

    int op = g_nodes[nodeId].op;
    if (op == 0) {
        // is(T) -> true if T is a valid type
        return true;
    }

    int specKw = g_nodes[nodeId].flags;
    if (specKw != 0) {
        int k = g_types[tid].kind;
        switch (specKw) {
            case TK_STRUCT:    return k == TypeKind.TY_STRUCT && g_syms[g_types[tid].sym].kind == SymKind.SK_STRUCT;
            case TK_UNION:     return k == TypeKind.TY_STRUCT && g_syms[g_types[tid].sym].kind == SymKind.SK_UNION;
            case TK_CLASS:     return k == TypeKind.TY_CLASS && g_syms[g_types[tid].sym].kind == SymKind.SK_CLASS;
            case TK_INTERFACE: return k == TypeKind.TY_CLASS && g_syms[g_types[tid].sym].kind == SymKind.SK_INTERFACE;
            case TK_ENUM:      return k == TypeKind.TY_ENUM;
            case TK_FUNCTION:  return k == TypeKind.TY_FUNC;
            case TK_DELEGATE:  return k == TypeKind.TY_DELEGATE;
            case TK_CONST:     return (g_types[tid].flags & 1) != 0;
            case TK_IMMUTABLE: return (g_types[tid].flags & 2) != 0;
            case TK_SHARED:    return (g_types[tid].flags & 4) != 0;
            default:           return false;
        }
    }

    // Pattern match with template params: is(T == U[], U) or is(T == U*, U)
    if (g_nodes[nodeId].kidsLen > 0) {
        int specNode = g_nodes[nodeId].b;
        if (specNode > 0 && g_nodes[specNode].kind == NodeKind.NK_TY_SLICE) {
            return g_types[tid].kind == TypeKind.TY_SLICE;
        }
        if (specNode > 0 && g_nodes[specNode].kind == NodeKind.NK_TY_PTR) {
            return g_types[tid].kind == TypeKind.TY_PTR;
        }
        if (specNode > 0 && g_nodes[specNode].kind == NodeKind.NK_TY_SARRAY) {
            return g_types[tid].kind == TypeKind.TY_SARRAY;
        }
        return false;
    }

    int specTy = resolveTypeNode(g_nodes[nodeId].b, scopeId);
    if (specTy <= 0 || specTy == g_ty_err) return false;
    if (op == TokKind.TK_EQEQ) return typesEqual(tid, specTy);
    return typesConvertible(tid, specTy);
}

// =========================================================================
// __traits(...) Evaluator
// =========================================================================

CtVal evalTraitsExpr(int nodeId, int scopeId) {
    int traitName = g_nodes[nodeId].name;
    int ks = g_nodes[nodeId].kidsStart;
    int kl = g_nodes[nodeId].kidsLen;

    if (spEqStr(traitName, "isUnsigned") && kl >= 1) {
        int tid = resolveTypeNode(g_kids[ks], scopeId);
        return ctBool(isUnsignedType(tid));
    }
    if (spEqStr(traitName, "isIntegral") && kl >= 1) {
        int tid = resolveTypeNode(g_kids[ks], scopeId);
        return ctBool(isIntType(tid));
    }
    if (spEqStr(traitName, "isFloating") && kl >= 1) {
        int tid = resolveTypeNode(g_kids[ks], scopeId);
        return ctBool(isFloatType(tid));
    }
    if (spEqStr(traitName, "isArithmetic") && kl >= 1) {
        int tid = resolveTypeNode(g_kids[ks], scopeId);
        return ctBool(isIntType(tid) || isFloatType(tid));
    }
    if (spEqStr(traitName, "isScalar") && kl >= 1) {
        int tid = resolveTypeNode(g_kids[ks], scopeId);
        return ctBool(isIntType(tid) || isFloatType(tid) || isPointerLikeType(tid));
    }
    if (spEqStr(traitName, "isStaticArray") && kl >= 1) {
        int tid = resolveTypeNode(g_kids[ks], scopeId);
        return ctBool(tid > 0 && g_types[tid].kind == TypeKind.TY_SARRAY);
    }
    if (spEqStr(traitName, "isPOD") && kl >= 1) {
        return ctBool(true);
    }
    if (spEqStr(traitName, "classInstanceSize") && kl >= 1) {
        int tid = resolveTypeNode(g_kids[ks], scopeId);
        if (tid > 0 && g_types[tid].kind == TypeKind.TY_CLASS && g_types[tid].sym > 0) {
            int cs = g_types[tid].sym;
            layoutClassAndVtable(cs);
            return ctInt(g_syms[cs].offset);
        }
        return ctInt(16);
    }
    if (spEqStr(traitName, "classInstanceAlignment") && kl >= 1) {
        int tid = resolveTypeNode(g_kids[ks], scopeId);
        if (tid > 0 && g_types[tid].kind == TypeKind.TY_CLASS && g_types[tid].sym > 0) {
            int cs = g_types[tid].sym;
            layoutClassAndVtable(cs);
            return ctInt(cast(long)g_syms[cs].alignBytes);
        }
        return ctInt(8);
    }
    if (spEqStr(traitName, "hasMember") && kl >= 2) {
        int tid = resolveTypeNode(g_kids[ks], scopeId);
        CtEnv dummy; dummy.nVars = 0; dummy.returned = false; dummy.depth = 0;
        CtVal mv = evalCtfeExpr(g_kids[ks + 1], scopeId, dummy);
        if (tid > 0 && mv.kind == CtValKind.CV_STR) {
            int mid = spInternN(spAt(mv.strOff), cast(long)mv.strLen);
            int sym = lookupMemberSym(tid, mid, scopeId);
            return ctBool(sym > 0);
        }
        return ctBool(false);
    }
    if (spEqStr(traitName, "allMembers") && kl >= 1) {
        int tid = resolveTypeNode(g_kids[ks], scopeId);
        CtVal res;
        res.kind = CtValKind.CV_STRLIST;
        res.listStart = g_n_ct_strlist;
        res.listLen = 0;
        if (tid > 0 && (g_types[tid].kind == TypeKind.TY_STRUCT ||
                        g_types[tid].kind == TypeKind.TY_CLASS ||
                        g_types[tid].kind == TypeKind.TY_ENUM) && g_types[tid].sym > 0) {
            int sc = g_syms[g_types[tid].sym].ownScope;
            int cur = g_scopes[sc].firstSym;
            while (cur > 0) {
                if (g_syms[cur].name != 0) {
                    ctPushStr(g_syms[cur].name);
                    res.listLen += 1;
                }
                cur = g_syms[cur].nextInScope;
            }
        }
        return res;
    }
    if (spEqStr(traitName, "identifier") && kl >= 1) {
        int arg = g_kids[ks];
        if (g_nodes[arg].kind == NodeKind.NK_IDENT_EXPR) {
            const(char)* nm = spAt(g_nodes[arg].name);
            return ctStr(nm, cast(long)strlen(nm));
        }
        int sym = resolveSymInExpr(arg, scopeId);
        if (sym > 0) {
            const(char)* nm = spAt(g_syms[sym].name);
            return ctStr(nm, cast(long)strlen(nm));
        }
        return ctStr("", 0);
    }
    if (spEqStr(traitName, "compiles") && kl >= 1) {
        int arg = g_kids[ks];
        int ak = g_nodes[arg].kind;
        if (ak == NodeKind.NK_CALL) {
            int cal = g_nodes[arg].a;
            int csym = 0;
            if (g_nodes[cal].kind == NodeKind.NK_IDENT_EXPR) {
                csym = scopeLookup(scopeId, g_nodes[cal].name);
            } else if (g_nodes[cal].kind == NodeKind.NK_DOT) {
                int bt = resolveExprType(g_nodes[cal].a, scopeId);
                csym = lookupMemberSym(bt, g_nodes[cal].name, scopeId);
                if (csym <= 0) csym = resolveSymInExpr(cal, scopeId);
                if (csym <= 0) csym = scopeLookupUfcs(scopeId, g_nodes[cal].name);
            } else {
                csym = resolveSymInExpr(cal, scopeId);
            }
            return ctBool(csym > 0);
        }
        if (ak == NodeKind.NK_IDENT_EXPR) {
            return ctBool(scopeLookup(scopeId, g_nodes[arg].name) > 0);
        }
        if (ak == NodeKind.NK_DOT) {
            int bt = resolveExprType(g_nodes[arg].a, scopeId);
            int m = lookupMemberSym(bt, g_nodes[arg].name, scopeId);
            if (m <= 0) m = resolveSymInExpr(arg, scopeId);
            if (m <= 0) m = scopeLookupUfcs(scopeId, g_nodes[arg].name);
            return ctBool(m > 0);
        }
        int ty = resolveExprType(arg, scopeId);
        return ctBool(ty > 0 && ty != g_ty_err);
    }
    return ctInt(0);
}

// =========================================================================
// CTFE Expression & Statement Interpreter
// =========================================================================

void evalCtfeStmt(int nodeId, int scopeId, ref CtEnv env) {
    if (nodeId <= 0 || env.returned || env.depth > 64) return;
    int k = g_nodes[nodeId].kind;

    if (k == NodeKind.NK_BLOCK) {
        int ks = g_nodes[nodeId].kidsStart;
        int kl = g_nodes[nodeId].kidsLen;
        for (int i = 0; i < kl; i++) {
            evalCtfeStmt(g_kids[ks + i], scopeId, env);
            if (env.returned) return;
        }
        return;
    }
    if (k == NodeKind.NK_RETURN) {
        if (g_nodes[nodeId].a > 0) {
            env.retVal = evalCtfeExpr(g_nodes[nodeId].a, scopeId, env);
        }
        env.returned = true;
        return;
    }
    if (k == NodeKind.NK_EXPR_STMT) {
        evalCtfeExpr(g_nodes[nodeId].a, scopeId, env);
        return;
    }
    if (k == NodeKind.NK_DECL_STMT) {
        int d = g_nodes[nodeId].a;
        if (d > 0 && g_nodes[d].kind == NodeKind.NK_VAR) {
            CtVal v;
            v.kind = CtValKind.CV_INT;
            v.ival = 0;
            if (g_nodes[d].b > 0) {
                v = evalCtfeExpr(g_nodes[d].b, scopeId, env);
            } else if (g_nodes[d].a > 0) {
                int ty = resolveTypeNode(g_nodes[d].a, scopeId);
                if (ty == g_ty_string) v = ctStr("", 0);
            }
            ctEnvSet(env, g_nodes[d].name, v);
        }
        return;
    }
    if (k == NodeKind.NK_IF) {
        CtVal cv = evalCtfeExpr(g_nodes[nodeId].a, scopeId, env);
        if (ctIsTrue(cv)) evalCtfeStmt(g_nodes[nodeId].b, scopeId, env);
        else if (g_nodes[nodeId].c > 0) evalCtfeStmt(g_nodes[nodeId].c, scopeId, env);
        return;
    }
    if (k == NodeKind.NK_WHILE) {
        int guard = 0;
        while (!env.returned && guard < 10000) {
            guard += 1;
            CtVal cv = evalCtfeExpr(g_nodes[nodeId].a, scopeId, env);
            if (!ctIsTrue(cv)) break;
            evalCtfeStmt(g_nodes[nodeId].b, scopeId, env);
        }
        return;
    }
    if (k == NodeKind.NK_FOR) {
        if (g_nodes[nodeId].a > 0) evalCtfeStmt(g_nodes[nodeId].a, scopeId, env);
        int guard = 0;
        while (!env.returned && guard < 10000) {
            guard += 1;
            if (g_nodes[nodeId].b > 0) {
                CtVal cv = evalCtfeExpr(g_nodes[nodeId].b, scopeId, env);
                if (!ctIsTrue(cv)) break;
            }
            evalCtfeStmt(g_nodes[nodeId].d, scopeId, env);
            if (env.returned) break;
            if (g_nodes[nodeId].c > 0) evalCtfeExpr(g_nodes[nodeId].c, scopeId, env);
        }
        return;
    }
    if (k == NodeKind.NK_FOREACH) {
        int ks = g_nodes[nodeId].kidsStart;
        int kl = g_nodes[nodeId].kidsLen;
        int valVarName = (kl >= 1) ? g_nodes[g_kids[ks + kl - 1]].name : 0;
        int idxVarName = (kl >= 2) ? g_nodes[g_kids[ks]].name : 0;

        if (g_nodes[nodeId].op == 1) {
            // Range foreach lo .. hi
            CtVal loV = evalCtfeExpr(g_nodes[nodeId].a, scopeId, env);
            CtVal hiV = evalCtfeExpr(g_nodes[nodeId].c, scopeId, env);
            for (long i = loV.ival; i < hiV.ival && !env.returned; i++) {
                if (valVarName != 0) ctEnvSet(env, valVarName, ctInt(i));
                evalCtfeStmt(g_nodes[nodeId].b, scopeId, env);
            }
        } else {
            CtVal agg = evalCtfeExpr(g_nodes[nodeId].a, scopeId, env);
            if (agg.kind == CtValKind.CV_STRLIST) {
                for (int i = 0; i < agg.listLen && !env.returned; i++) {
                    int sOff = g_ct_strlist[agg.listStart + i];
                    const(char)* s = spAt(sOff);
                    if (idxVarName != 0) ctEnvSet(env, idxVarName, ctInt(cast(long)i));
                    if (valVarName != 0) ctEnvSet(env, valVarName, ctStr(s, cast(long)strlen(s)));
                    evalCtfeStmt(g_nodes[nodeId].b, scopeId, env);
                }
            } else if (agg.kind == CtValKind.CV_ARRAY) {
                for (int i = 0; i < agg.listLen && !env.returned; i++) {
                    if (idxVarName != 0) ctEnvSet(env, idxVarName, ctInt(cast(long)i));
                    if (valVarName != 0) ctEnvSet(env, valVarName, g_ct_vals[agg.listStart + i]);
                    evalCtfeStmt(g_nodes[nodeId].b, scopeId, env);
                }
            } else if (agg.kind == CtValKind.CV_STR) {
                for (int i = 0; i < agg.strLen && !env.returned; i++) {
                    if (idxVarName != 0) ctEnvSet(env, idxVarName, ctInt(cast(long)i));
                    if (valVarName != 0) ctEnvSet(env, valVarName, ctInt(cast(long)(cast(ubyte)spAt(agg.strOff)[i])));
                    evalCtfeStmt(g_nodes[nodeId].b, scopeId, env);
                }
            }
        }
        return;
    }
}

CtVal evalCtfeStructLitWithType(int nodeId, int structSym, int scopeId, ref CtEnv env) {
    CtVal res;
    memset(&res, 0, CtVal.sizeof);
    res.kind = CtValKind.CV_STRUCT;
    res.ival = cast(long)structSym;
    res.typeId = (structSym > 0) ? g_syms[structSym].typeId : 0;
    // Count fields in structSym
    int nFields = 0;
    int[64] fNames;
    int[64] fNodes;
    if (structSym > 0 && g_syms[structSym].ownScope > 0) {
        int cur = g_scopes[g_syms[structSym].ownScope].firstSym;
        while (cur > 0 && nFields < 64) {
            if (g_syms[cur].kind == SymKind.SK_FIELD) {
                fNames[nFields] = g_syms[cur].name;
                fNodes[nFields] = g_syms[cur].nodeId;
                nFields += 1;
            }
            cur = g_syms[cur].nextInScope;
        }
    }
    int ks = g_nodes[nodeId].kidsStart;
    int kl = g_nodes[nodeId].kidsLen;
    if (nFields == 0) nFields = kl;
    int start = ctAllocVals(nFields);
    res.listStart = start;
    res.listLen = nFields;
    // Initialize defaults (null string for omitted fields so `name_ ? name_ : ident` works!)
    for (int i = 0; i < nFields; i++) {
        g_ct_vals[start + i] = ctStrOff(0, 0);
    }
    int pos = 0;
    for (int i = 0; i < kl; i++) {
        int el = g_kids[ks + i];
        if (g_nodes[el].kind == NodeKind.NK_NAMED_ARG) {
            int nm = g_nodes[el].name;
            CtVal v = evalCtfeExpr(g_nodes[el].a, scopeId, env);
            for (int fi = 0; fi < nFields; fi++) {
                if (fNames[fi] == nm) { g_ct_vals[start + fi] = v; break; }
            }
        } else {
            CtVal v = evalCtfeExpr(el, scopeId, env);
            if (pos < nFields) g_ct_vals[start + pos] = v;
            pos += 1;
        }
    }
    return res;
}

CtVal evalCtfeArrayLitWithElem(int nodeId, int elemStructSym, int scopeId, ref CtEnv env) {
    CtVal res;
    memset(&res, 0, CtVal.sizeof);
    res.kind = CtValKind.CV_ARRAY;
    int ks = g_nodes[nodeId].kidsStart;
    int kl = g_nodes[nodeId].kidsLen;
    int start = ctAllocVals(kl);
    res.listStart = start;
    res.listLen = kl;
    for (int i = 0; i < kl; i++) {
        int el = g_kids[ks + i];
        if (g_nodes[el].kind == NodeKind.NK_STRUCT_LIT) {
            g_ct_vals[start + i] = evalCtfeStructLitWithType(el, elemStructSym, scopeId, env);
        } else {
            g_ct_vals[start + i] = evalCtfeExpr(el, scopeId, env);
        }
    }
    return res;
}

CtVal evalCtfeMethodOnStruct(int fnSym, CtVal thisVal, int callNode, int scopeId, ref CtEnv env) {
    int fnNode = g_syms[fnSym].nodeId;
    int bodyNode = g_nodes[fnNode].b;
    if (bodyNode <= 0 || env.depth >= 32) return ctInt(0);
    CtEnv sub;
    sub.nVars = 0;
    sub.returned = false;
    sub.retVal.kind = CtValKind.CV_NONE;
    sub.depth = env.depth + 1;
    ctEnvSet(sub, spIntern("this"), thisVal);
    // Bind all struct fields into sub env for unqualified member access inside methods!
    int stSym = cast(int)thisVal.ival;
    if (stSym > 0 && g_syms[stSym].ownScope > 0) {
        int cur = g_scopes[g_syms[stSym].ownScope].firstSym;
        int fi = 0;
        while (cur > 0 && fi < thisVal.listLen) {
            if (g_syms[cur].kind == SymKind.SK_FIELD) {
                ctEnvSet(sub, g_syms[cur].name, g_ct_vals[thisVal.listStart + fi]);
                fi += 1;
            }
            cur = g_syms[cur].nextInScope;
        }
    }
    if (callNode > 0) {
        int pks = g_nodes[fnNode].kidsStart;
        int pkl = g_nodes[fnNode].kidsLen;
        int aks = g_nodes[callNode].kidsStart;
        int akl = g_nodes[callNode].kidsLen;
        for (int i = 0; i < pkl; i++) {
            int prm = g_kids[pks + i];
            CtVal av;
            if (i < akl) av = evalCtfeExpr(g_kids[aks + i], scopeId, env);
            else if (g_nodes[prm].b > 0) av = evalCtfeExpr(g_nodes[prm].b, g_syms[fnSym].scopeId, sub);
            else av = ctInt(0);
            ctEnvSet(sub, g_nodes[prm].name, av);
        }
    }
    evalCtfeStmt(bodyNode, g_syms[fnSym].scopeId, sub);
    return sub.retVal;
}

CtVal evalCtfeCall(int calleeNode, int callNode, int scopeId, ref CtEnv env) {
    // Check special built-in CTFE templates: generateBitFields!(S, T, [field], [bitOff])
    if (g_nodes[calleeNode].kind == NodeKind.NK_TMPL_INST) {
        int base = g_nodes[calleeNode].a;
        if (g_nodes[base].kind == NodeKind.NK_IDENT_EXPR && spEqStr(g_nodes[base].name, "generateBitFields")) {
            int ks = g_nodes[calleeNode].kidsStart;
            int kl = g_nodes[calleeNode].kidsLen;
            int sTy = (kl >= 1) ? resolveTypeNode(g_kids[ks], scopeId) : 0;
            int tTy = (kl >= 2) ? resolveTypeNode(g_kids[ks + 1], scopeId) : g_ty_u32;
            const(char)* fld = "";
            int bitOff = 0;
            if (kl >= 3) {
                CtVal fv = evalCtfeExpr(g_kids[ks + 2], scopeId, env);
                if (fv.kind == CtValKind.CV_STR) fld = spAt(fv.strOff);
            }
            if (kl >= 4) {
                CtVal ov = evalCtfeExpr(g_kids[ks + 3], scopeId, env);
                bitOff = cast(int)ov.ival;
            }
            return evalGenerateBitFields(sTy, tTy, fld, bitOff);
        }
    }

    int fnSym = 0;
    bool hasUfcsArg = false;
    CtVal ufcsArg;
    memset(&ufcsArg, 0, CtVal.sizeof);

    // Function-pointer variable call: `dg(m)`
    if (g_nodes[calleeNode].kind == NodeKind.NK_IDENT_EXPR) {
        int eidx = ctEnvFind(env, g_nodes[calleeNode].name);
        if (eidx >= 0 && env.vals[eidx].kind == CtValKind.CV_FUNC) {
            fnSym = cast(int)env.vals[eidx].ival;
        }
    }

    // Method call on CV_STRUCT or UFCS call: `msgtable.generate(&identifier)`
    if (fnSym <= 0 && g_nodes[calleeNode].kind == NodeKind.NK_DOT) {
        int mem = g_nodes[calleeNode].name;
        CtVal recv = evalCtfeExpr(g_nodes[calleeNode].a, scopeId, env);
        if (recv.kind == CtValKind.CV_STRUCT && recv.ival > 0) {
            int stSym = cast(int)recv.ival;
            int msym = unwrapAliasSym(scopeLookupLocal(g_syms[stSym].ownScope, mem));
            if (msym > 0 && g_syms[msym].kind == SymKind.SK_FUNC && g_syms[msym].nodeId > 0) {
                return evalCtfeMethodOnStruct(msym, recv, callNode, scopeId, env);
            }
        }
        int ufn = unwrapAliasSym(scopeLookup(scopeId, mem));
        if (ufn > 0 && g_syms[ufn].kind == SymKind.SK_FUNC && g_syms[ufn].nodeId > 0) {
            fnSym = ufn;
            hasUfcsArg = true;
            ufcsArg = recv;
        }
    }

    // General CTFE call to a known D function in scope
    if (fnSym <= 0) {
        fnSym = unwrapAliasSym(resolveSymInExpr(calleeNode, scopeId));
    }
    if (fnSym > 0 && g_syms[fnSym].kind == SymKind.SK_FUNC && g_syms[fnSym].nodeId > 0) {
        int fnNode = g_syms[fnSym].nodeId;
        int bodyNode = g_nodes[fnNode].b;
        if (bodyNode > 0 && env.depth < 32) {
            CtEnv sub;
            sub.nVars = 0;
            sub.returned = false;
            sub.retVal.kind = CtValKind.CV_NONE;
            sub.depth = env.depth + 1;

            int pks = g_nodes[fnNode].kidsStart;
            int pkl = g_nodes[fnNode].kidsLen;
            int aks = g_nodes[callNode].kidsStart;
            int akl = g_nodes[callNode].kidsLen;
            int ai = 0;
            for (int i = 0; i < pkl; i++) {
                int prm = g_kids[pks + i];
                CtVal av;
                if (i == 0 && hasUfcsArg) {
                    av = ufcsArg;
                } else if (ai < akl) {
                    av = evalCtfeExpr(g_kids[aks + ai], scopeId, env);
                    ai += 1;
                } else if (g_nodes[prm].b > 0) {
                    av = evalCtfeExpr(g_nodes[prm].b, g_syms[fnSym].scopeId, sub);
                } else {
                    av = ctInt(0);
                }
                ctEnvSet(sub, g_nodes[prm].name, av);
            }
            evalCtfeStmt(bodyNode, g_syms[fnSym].scopeId, sub);
            return sub.retVal;
        }
    }
    return ctInt(0);
}

CtVal evalCtfeExpr(int nodeId, int scopeId, ref CtEnv env) {
    if (nodeId <= 0) return ctInt(0);
    int k = g_nodes[nodeId].kind;

    if (k == NodeKind.NK_INT_LIT || k == NodeKind.NK_CHAR_LIT) {
        return ctInt(cast(long)g_nodes[nodeId].ival);
    }
    if (k == NodeKind.NK_BOOL_LIT) {
        return ctBool(g_nodes[nodeId].ival != 0);
    }
    if (k == NodeKind.NK_STR_LIT) {
        return ctStrOff(g_nodes[nodeId].name, cast(int)g_nodes[nodeId].ival);
    }
    if (k == NodeKind.NK_NULL_LIT) {
        return ctInt(0);
    }
    if (k == NodeKind.NK_SPECIAL_TOK) {
        int op = g_nodes[nodeId].op;
        if (op == TokKind.TK_VERSION_TOK) return ctInt(2095); // Bootstrap target D version 2.095!
        if (op == TokKind.TK_LINE_TOK)    return ctInt(cast(long)g_nodes[nodeId].line);
        if (op == TokKind.TK_FILE_TOK || op == TokKind.TK_FILE_FULL_TOK) return ctStr("d_s0.d", 6);
        if (op == TokKind.TK_VENDOR_TOK)  return ctStr("Digital Mars D", 14);
        if (op == TokKind.TK_DATE_TOK)    return ctStr("Dec 14 2026", 11);
        if (op == TokKind.TK_TIME_TOK)    return ctStr("00:00:00", 8);
        return ctStr("", 0);
    }
    if (k == NodeKind.NK_IMPORT_EXPR) {
        CtVal fnv = evalCtfeExpr(g_nodes[nodeId].a, scopeId, env);
        if (fnv.kind == CtValKind.CV_STR) {
            return evalStringImport(spAt(fnv.strOff));
        }
        return ctStr("", 0);
    }
    if (k == NodeKind.NK_IS_EXPR) {
        return ctBool(evalIsExpr(nodeId, scopeId));
    }
    if (k == NodeKind.NK_TRAITS_EXPR) {
        return evalTraitsExpr(nodeId, scopeId);
    }
    if (k == NodeKind.NK_IDENT_EXPR) {
        int name = g_nodes[nodeId].name;
        if (spEqStr(name, "__ctfe")) return ctBool(true);
        int eidx = ctEnvFind(env, name);
        if (eidx >= 0) return env.vals[eidx];
        int sym = scopeLookup(scopeId, name);
        if (sym > 0 && g_syms[sym].state < 2) resolveSymbolDecl(sym);
        sym = unwrapAliasSym(sym);
        if (sym > 0 && g_syms[sym].state < 2) resolveSymbolDecl(sym);
        if (sym > 0) {
            if (g_syms[sym].kind == SymKind.SK_ENUM_MEM) {
                if (g_syms[sym].cstrOff > 0) return ctStrOff(g_syms[sym].cstrOff, g_syms[sym].cstrLen);
                return ctInt(cast(long)g_syms[sym].cval);
            }
            if (g_syms[sym].kind == SymKind.SK_VAR && (g_syms[sym].flags & (AttrFlags.AF_ENUM | AttrFlags.AF_IMMUTABLE | AttrFlags.AF_CONST)) != 0) {
                if (g_syms[sym].cstrOff > 0) return ctStrOff(g_syms[sym].cstrOff, g_syms[sym].cstrLen);
                if (g_syms[sym].nodeId > 0 && g_nodes[g_syms[sym].nodeId].b > 0) {
                    int initN = g_nodes[g_syms[sym].nodeId].b;
                    if (g_nodes[initN].kind == NodeKind.NK_ARRAY_LIT) {
                        int elemStructSym = 0;
                        int tyN = g_nodes[g_syms[sym].nodeId].a;
                        if (tyN > 0) {
                            int vt = resolveTypeNode(tyN, g_syms[sym].scopeId);
                            if (vt > 0 && (g_types[vt].kind == TypeKind.TY_SLICE || g_types[vt].kind == TypeKind.TY_SARRAY)) {
                                int et = g_types[vt].elem;
                                if (et > 0 && g_types[et].kind == TypeKind.TY_STRUCT) elemStructSym = g_types[et].sym;
                            }
                        }
                        return evalCtfeArrayLitWithElem(initN, elemStructSym, g_syms[sym].scopeId, env);
                    }
                    return evalCtfeExpr(initN, g_syms[sym].scopeId, env);
                }
                return ctInt(cast(long)g_syms[sym].cval);
            }
        }
        return ctInt(0);
    }
    if (k == NodeKind.NK_DOT) {
        int mem = g_nodes[nodeId].name;
        // Type/value properties: .sizeof, .alignof, .min, .max, .length, .stringof, .init
        if (spEqStr(mem, "sizeof")) {
            int tid = resolveTypeNode(g_nodes[nodeId].a, scopeId);
            if (tid <= 0 || tid == g_ty_err) tid = resolveExprType(g_nodes[nodeId].a, scopeId);
            if (tid > 0 && g_types[tid].kind == TypeKind.TY_STRUCT && g_types[tid].sym > 0) {
                layoutStructOrUnion(g_types[tid].sym);
            }
            return ctInt(tid > 0 ? g_types[tid].size : 8);
        }
        if (spEqStr(mem, "alignof")) {
            int tid = resolveTypeNode(g_nodes[nodeId].a, scopeId);
            if (tid <= 0 || tid == g_ty_err) tid = resolveExprType(g_nodes[nodeId].a, scopeId);
            return ctInt(tid > 0 ? cast(long)g_types[tid].alignBytes : 8);
        }
        if (spEqStr(mem, "max")) {
            int tid = resolveTypeNode(g_nodes[nodeId].a, scopeId);
            if (tid == g_ty_bool) return ctInt(1);
            if (tid == g_ty_i8) return ctInt(127);
            if (tid == g_ty_u8 || tid == g_ty_char) return ctInt(255);
            if (tid == g_ty_i16) return ctInt(32767);
            if (tid == g_ty_u16 || tid == g_ty_wchar) return ctInt(65535);
            if (tid == g_ty_i32) return ctInt(2147483647);
            if (tid == g_ty_u32 || tid == g_ty_dchar) return ctInt(cast(long)4294967295u);
            if (tid == g_ty_i64) return ctInt(9223372036854775807L);
            if (tid == g_ty_u64) return ctInt(-1);
            if (tid > 0 && g_types[tid].kind == TypeKind.TY_ENUM && g_types[tid].sym > 0) {
                long mx = 0;
                int cur = g_scopes[g_syms[g_types[tid].sym].ownScope].firstSym;
                while (cur > 0) {
                    if (cast(long)g_syms[cur].cval > mx) mx = cast(long)g_syms[cur].cval;
                    cur = g_syms[cur].nextInScope;
                }
                return ctInt(mx);
            }
            return ctInt(0);
        }
        if (spEqStr(mem, "min")) {
            int tid = resolveTypeNode(g_nodes[nodeId].a, scopeId);
            if (tid == g_ty_i8) return ctInt(-128);
            if (tid == g_ty_i16) return ctInt(-32768);
            if (tid == g_ty_i32) return ctInt(-2147483648L);
            return ctInt(0);
        }
        if (spEqStr(mem, "length")) {
            CtVal bv = evalCtfeExpr(g_nodes[nodeId].a, scopeId, env);
            if (bv.kind == CtValKind.CV_STR) return ctInt(cast(long)bv.strLen);
            if (bv.kind == CtValKind.CV_STRLIST) return ctInt(cast(long)bv.listLen);
            return ctInt(0);
        }
        if (spEqStr(mem, "stringof")) {
            int tid = resolveTypeNode(g_nodes[nodeId].a, scopeId);
            if (tid > 0 && tid != g_ty_err) {
                int s = evalTypeToString(tid);
                return ctStr(spAt(s), cast(long)strlen(spAt(s)));
            }
            CtVal bv = evalCtfeExpr(g_nodes[nodeId].a, scopeId, env);
            if (bv.kind == CtValKind.CV_INT) {
                char[64] tmp;
                int n = snprintf(&tmp[0], 64, "%lld", bv.ival);
                return ctStr(&tmp[0], cast(long)n);
            }
            return ctStr("", 0);
        }
        // Field / property method on CTFE struct value (e.g. `m.ident`, `m.name`)
        CtVal lhsV = evalCtfeExpr(g_nodes[nodeId].a, scopeId, env);
        if (lhsV.kind == CtValKind.CV_STRUCT && lhsV.ival > 0) {
            int stSym = cast(int)lhsV.ival;
            if (g_syms[stSym].ownScope > 0) {
                int cur = g_scopes[g_syms[stSym].ownScope].firstSym;
                int fi = 0;
                while (cur > 0) {
                    if (g_syms[cur].kind == SymKind.SK_FIELD) {
                        if (g_syms[cur].name == mem && fi < lhsV.listLen) {
                            return g_ct_vals[lhsV.listStart + fi];
                        }
                        fi += 1;
                    } else if (g_syms[cur].kind == SymKind.SK_FUNC && g_syms[cur].name == mem) {
                        return evalCtfeMethodOnStruct(cur, lhsV, 0, scopeId, env);
                    }
                    cur = g_syms[cur].nextInScope;
                }
            }
        }
        // Enum member or scoped constant: `EnumName.Member` or `StructName.CONST`
        int sym = resolveSymInExpr(nodeId, scopeId);
        sym = unwrapAliasSym(sym);
        if (sym > 0) {
            if (g_syms[sym].ownerSym > 0 && g_syms[g_syms[sym].ownerSym].kind == SymKind.SK_ENUM &&
                g_syms[g_syms[sym].ownerSym].state < 2) {
                resolveSymbolDecl(g_syms[sym].ownerSym);
            }
            if (g_syms[sym].state < 2) resolveSymbolDecl(sym);
        }
        if (sym > 0 && (g_syms[sym].kind == SymKind.SK_ENUM_MEM || g_syms[sym].kind == SymKind.SK_VAR)) {
            if (g_syms[sym].cstrOff > 0) return ctStrOff(g_syms[sym].cstrOff, g_syms[sym].cstrLen);
            return ctInt(cast(long)g_syms[sym].cval);
        }
        return ctInt(0);
    }
    if (k == NodeKind.NK_ARRAY_LIT) {
        return evalCtfeArrayLitWithElem(nodeId, 0, scopeId, env);
    }
    if (k == NodeKind.NK_UNARY) {
        int op = g_nodes[nodeId].op;
        if (op == TokKind.TK_AMP) {
            int fs = unwrapAliasSym(resolveSymInExpr(g_nodes[nodeId].a, scopeId));
            if (fs > 0 && g_syms[fs].kind == SymKind.SK_FUNC) {
                CtVal fv;
                memset(&fv, 0, CtVal.sizeof);
                fv.kind = CtValKind.CV_FUNC;
                fv.ival = cast(long)fs;
                return fv;
            }
            CtVal noneV; memset(&noneV, 0, CtVal.sizeof);
            return noneV;
        }
        if (op == TokKind.TK_STAR) {
            CtVal noneV; memset(&noneV, 0, CtVal.sizeof);
            return noneV;
        }
        CtVal v = evalCtfeExpr(g_nodes[nodeId].a, scopeId, env);
        if (v.kind == CtValKind.CV_NONE) return v;
        if (op == TokKind.TK_BANG)  return ctBool(!ctIsTrue(v));
        if (op == TokKind.TK_MINUS) return ctInt(-v.ival);
        if (op == TokKind.TK_PLUS)  return v;
        if (op == TokKind.TK_TILDE) return ctInt(~v.ival);
        return v;
    }
    if (k == NodeKind.NK_CAST) {
        return evalCtfeExpr(g_nodes[nodeId].b, scopeId, env);
    }
    if (k == NodeKind.NK_BINARY) {
        int op = g_nodes[nodeId].op;
        if (op == TokKind.TK_ANDAND) {
            CtVal l = evalCtfeExpr(g_nodes[nodeId].a, scopeId, env);
            if (!ctIsTrue(l)) return ctBool(false);
            return ctBool(ctIsTrue(evalCtfeExpr(g_nodes[nodeId].b, scopeId, env)));
        }
        if (op == TokKind.TK_OROR) {
            CtVal l = evalCtfeExpr(g_nodes[nodeId].a, scopeId, env);
            if (ctIsTrue(l)) return ctBool(true);
            return ctBool(ctIsTrue(evalCtfeExpr(g_nodes[nodeId].b, scopeId, env)));
        }
        CtVal l = evalCtfeExpr(g_nodes[nodeId].a, scopeId, env);
        CtVal r = evalCtfeExpr(g_nodes[nodeId].b, scopeId, env);
        if (op == TokKind.TK_TILDE) {
            // String concatenation
            StrBuf sb;
            sbInit(sb);
            if (l.kind == CtValKind.CV_STR) sbStrN(sb, spAt(l.strOff), cast(long)l.strLen);
            else if (l.kind == CtValKind.CV_INT) sbChar(sb, cast(ubyte)l.ival);
            if (r.kind == CtValKind.CV_STR) sbStrN(sb, spAt(r.strOff), cast(long)r.strLen);
            else if (r.kind == CtValKind.CV_INT) sbChar(sb, cast(ubyte)r.ival);
            CtVal outv = ctStr(sb.data, sb.len);
            free(sb.data);
            return outv;
        }
        if (l.kind == CtValKind.CV_STR && r.kind == CtValKind.CV_STR) {
            bool eq = (l.strLen == r.strLen) &&
                      (l.strLen == 0 || memcmp(spAt(l.strOff), spAt(r.strOff), cast(size_t)l.strLen) == 0);
            if (op == TokKind.TK_EQEQ) return ctBool(eq);
            if (op == TokKind.TK_NEQ)  return ctBool(!eq);
        }
        switch (op) {
            case TK_PLUS:    return ctInt(l.ival + r.ival);
            case TK_MINUS:   return ctInt(l.ival - r.ival);
            case TK_STAR:    return ctInt(l.ival * r.ival);
            case TK_SLASH:   return ctInt(r.ival != 0 ? l.ival / r.ival : 0);
            case TK_PERCENT: return ctInt(r.ival != 0 ? l.ival % r.ival : 0);
            case TK_SHL:     return ctInt(l.ival << r.ival);
            case TK_SHR:     return ctInt(l.ival >> r.ival);
            case TK_USHR:    return ctInt(cast(long)(l.uval >>> r.ival));
            case TK_AMP:     return ctInt(l.ival & r.ival);
            case TK_PIPE:    return ctInt(l.ival | r.ival);
            case TK_CARET:   return ctInt(l.ival ^ r.ival);
            case TK_EQEQ, TK_IS:    return ctBool(l.ival == r.ival);
            case TK_NEQ, TK_NOTIS:  return ctBool(l.ival != r.ival);
            case TK_LT:      return ctBool(l.ival < r.ival);
            case TK_LE:      return ctBool(l.ival <= r.ival);
            case TK_GT:      return ctBool(l.ival > r.ival);
            case TK_GE:      return ctBool(l.ival >= r.ival);
            default:         return ctInt(0);
        }
    }
    if (k == NodeKind.NK_ASSIGN) {
        CtVal rv = evalCtfeExpr(g_nodes[nodeId].b, scopeId, env);
        int lhs = g_nodes[nodeId].a;
        if (g_nodes[lhs].kind == NodeKind.NK_IDENT_EXPR) {
            int nm = g_nodes[lhs].name;
            int op = g_nodes[nodeId].op;
            if (op == TokKind.TK_ASSIGN) {
                ctEnvSet(env, nm, rv);
                return rv;
            }
            int idx = ctEnvFind(env, nm);
            CtVal lv = (idx >= 0) ? env.vals[idx] : ctInt(0);
            if (op == TokKind.TK_TILDEEQ) {
                StrBuf sb; sbInit(sb);
                if (lv.kind == CtValKind.CV_STR) sbStrN(sb, spAt(lv.strOff), cast(long)lv.strLen);
                if (rv.kind == CtValKind.CV_STR) sbStrN(sb, spAt(rv.strOff), cast(long)rv.strLen);
                else if (rv.kind == CtValKind.CV_INT) sbChar(sb, cast(ubyte)rv.ival);
                CtVal nv = ctStr(sb.data, sb.len);
                free(sb.data);
                ctEnvSet(env, nm, nv);
                return nv;
            }
            if (op == TokKind.TK_PLUSEQ)  lv = ctInt(lv.ival + rv.ival);
            if (op == TokKind.TK_MINUSEQ) lv = ctInt(lv.ival - rv.ival);
            if (op == TokKind.TK_PIPEEQ)  lv = ctInt(lv.ival | rv.ival);
            if (op == TokKind.TK_AMPEQ)   lv = ctInt(lv.ival & rv.ival);
            ctEnvSet(env, nm, lv);
            return lv;
        }
        return rv;
    }
    if (k == NodeKind.NK_TERNARY) {
        CtVal cv = evalCtfeExpr(g_nodes[nodeId].a, scopeId, env);
        return ctIsTrue(cv) ? evalCtfeExpr(g_nodes[nodeId].b, scopeId, env)
                            : evalCtfeExpr(g_nodes[nodeId].c, scopeId, env);
    }
    if (k == NodeKind.NK_CALL) {
        return evalCtfeCall(g_nodes[nodeId].a, nodeId, scopeId, env);
    }
    if (k == NodeKind.NK_TMPL_INST) {
        // Parameterless CTFE template call: `generateBitFields!(S, T)` without trailing `()`
        int base = g_nodes[nodeId].a;
        if (g_nodes[base].kind == NodeKind.NK_IDENT_EXPR && spEqStr(g_nodes[base].name, "generateBitFields")) {
            return evalCtfeCall(nodeId, nodeId, scopeId, env);
        }
    }
    return ctInt(0);
}

// =========================================================================
// Mixin String Parser: lex & parse a CTFE string into declarations or stmts
// =========================================================================

int parseMixinDeclsFromStr(const(char)* code, long len, int inheritedFlags) {
    if (code == null || len <= 0) return 0;
    TokList tl;
    tlInit(tl);
    lexSource("<mixin>", code, len, tl);
    Parser p;
    pInit(p, "<mixin>", tl);
    int blk = newNode(NodeKind.NK_ATTR_BLK, 1);
    KidBuf kb;
    kbInit(kb);
    parseDeclList(p, TokKind.TK_EOF, inheritedFlags, kb);
    kbCommit(kb, blk);
    free(tl.data);
    return blk;
}

int parseMixinStmtsFromStr(const(char)* code, long len) {
    if (code == null || len <= 0) return 0;
    TokList tl;
    tlInit(tl);
    lexSource("<mixin>", code, len, tl);
    Parser p;
    pInit(p, "<mixin>", tl);
    int blk = newNode(NodeKind.NK_BLOCK, 1);
    KidBuf kb;
    kbInit(kb);
    while (pPeek(p) != TokKind.TK_EOF && !p.failed) {
        int s = parseStmt(p);
        if (s > 0) kbPush(kb, s);
    }
    kbCommit(kb, blk);
    free(tl.data);
    return blk;
}
