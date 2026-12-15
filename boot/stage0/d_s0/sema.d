// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT
//
// Stage-0 D -> PIR v1.0.0 HIR bootstrap compiler (d_s0): Module loader,
// declaration collector, template/mixin instantiator, and semantic analyzer.
module d_s0_sema;

import d_s0_common;
import d_s0_lex;
import d_s0_ast;
import d_s0_parse_expr;
import d_s0_parse_decl;
import d_s0_types;
import d_s0_ctfe;

// =========================================================================
// Template Instantiation Cache
// =========================================================================

struct TmplInstEntry {
    int tmplSym;
    int argKey;   // interned canonical argument signature string
    int resSym;   // instantiated SymId (struct/class/func/alias/var)
    int resScope; // scope holding the instantiation
}

__gshared TmplInstEntry* g_tinsts;
__gshared int            g_n_tinsts;
__gshared int            g_cap_tinsts;

// Queue of instantiated/root functions to emit
__gshared int* g_emit_funcs;
__gshared int  g_n_emit_funcs;
__gshared int  g_cap_emit_funcs;

// Queue of globals / classes to emit
__gshared int* g_emit_globals;
__gshared int  g_n_emit_globals;
__gshared int  g_cap_emit_globals;

__gshared int* g_emit_classes;
__gshared int  g_n_emit_classes;
__gshared int  g_cap_emit_classes;

__gshared int  g_cur_mod_sym;

void semaInit() {
    typesInit();
    symInit();
    ctInit();
    if (g_tinsts != null) return;
    g_cap_tinsts = 8192;
    g_tinsts = cast(TmplInstEntry*)calloc(cast(size_t)g_cap_tinsts, TmplInstEntry.sizeof);
    g_n_tinsts = 0;

    g_cap_emit_funcs = 32768;
    g_emit_funcs = cast(int*)malloc(cast(size_t)(g_cap_emit_funcs * int.sizeof));
    g_n_emit_funcs = 0;

    g_cap_emit_globals = 16384;
    g_emit_globals = cast(int*)malloc(cast(size_t)(g_cap_emit_globals * int.sizeof));
    g_n_emit_globals = 0;

    g_cap_emit_classes = 4096;
    g_emit_classes = cast(int*)malloc(cast(size_t)(g_cap_emit_classes * int.sizeof));
    g_n_emit_classes = 0;
}

void enqueueEmitFunc(int symId) {
    if (symId <= 0) return;
    if (g_n_emit_funcs >= g_cap_emit_funcs) {
        int ncap = g_cap_emit_funcs * 2;
        g_emit_funcs = cast(int*)realloc(g_emit_funcs, cast(size_t)(ncap * int.sizeof));
        g_cap_emit_funcs = ncap;
    }
    g_emit_funcs[g_n_emit_funcs] = symId;
    g_n_emit_funcs += 1;
}

void enqueueEmitGlobal(int symId) {
    if (symId <= 0) return;
    if (g_n_emit_globals >= g_cap_emit_globals) {
        int ncap = g_cap_emit_globals * 2;
        g_emit_globals = cast(int*)realloc(g_emit_globals, cast(size_t)(ncap * int.sizeof));
        g_cap_emit_globals = ncap;
    }
    g_emit_globals[g_n_emit_globals] = symId;
    g_n_emit_globals += 1;
}

struct DeferredMixin {
    int nodeId;
    int scopeId;
    int ownerSym;
    int modSym;
}

__gshared DeferredMixin* g_def_mixins;
__gshared int            g_n_def_mixins;
__gshared int            g_cap_def_mixins;

void enqueueDeferredMixin(int nodeId, int scopeId, int ownerSym, int modSym) {
    if (g_def_mixins == null) {
        g_cap_def_mixins = 256;
        g_def_mixins = cast(DeferredMixin*)malloc(cast(size_t)(g_cap_def_mixins * DeferredMixin.sizeof));
        g_n_def_mixins = 0;
    }
    if (g_n_def_mixins >= g_cap_def_mixins) {
        int ncap = g_cap_def_mixins * 2;
        g_def_mixins = cast(DeferredMixin*)realloc(g_def_mixins, cast(size_t)(ncap * DeferredMixin.sizeof));
        g_cap_def_mixins = ncap;
    }
    g_def_mixins[g_n_def_mixins].nodeId = nodeId;
    g_def_mixins[g_n_def_mixins].scopeId = scopeId;
    g_def_mixins[g_n_def_mixins].ownerSym = ownerSym;
    g_def_mixins[g_n_def_mixins].modSym = modSym;
    g_n_def_mixins += 1;
}

void enqueueEmitClass(int symId) {
    if (symId <= 0) return;
    if (g_n_emit_classes >= g_cap_emit_classes) {
        int ncap = g_cap_emit_classes * 2;
        g_emit_classes = cast(int*)realloc(g_emit_classes, cast(size_t)(ncap * int.sizeof));
        g_cap_emit_classes = ncap;
    }
    g_emit_classes[g_n_emit_classes] = symId;
    g_n_emit_classes += 1;
}

// =========================================================================
// Helper: Type -> String (for .stringof and template mangling)
// =========================================================================

int evalTypeToString(int tid) {
    if (tid <= 0) return spIntern("void");
    int k = g_types[tid].kind;
    switch (k) {
        case TY_VOID:   return spIntern("void");
        case TY_BOOL:   return spIntern("bool");
        case TY_I8:     return spIntern("byte");
        case TY_U8:     return spIntern("ubyte");
        case TY_CHAR:   return spIntern("char");
        case TY_I16:    return spIntern("short");
        case TY_U16:    return spIntern("ushort");
        case TY_WCHAR:  return spIntern("wchar");
        case TY_I32:    return spIntern("int");
        case TY_U32:    return spIntern("uint");
        case TY_DCHAR:  return spIntern("dchar");
        case TY_I64:    return spIntern("long");
        case TY_U64:    return spIntern("ulong");
        case TY_F32:    return spIntern("float");
        case TY_F64:    return spIntern("double");
        case TY_PTR: {
            int sub = evalTypeToString(g_types[tid].elem);
            return spConcat2(sub, spIntern("*"));
        }
        case TY_SLICE: {
            if (g_types[tid].elem == g_ty_char) return spIntern("string");
            int sub = evalTypeToString(g_types[tid].elem);
            return spConcat2(sub, spIntern("[]"));
        }
        case TY_SARRAY: {
            int sub = evalTypeToString(g_types[tid].elem);
            StrBuf sb; sbInit(sb);
            sbStr(sb, spAt(sub)); sbChar(sb, '['); sbInt(sb, g_types[tid].arrLen); sbChar(sb, ']');
            int r = spInternN(sb.data, sb.len);
            free(sb.data);
            return r;
        }
        case TY_STRUCT, TY_CLASS, TY_ENUM: {
            int s = g_types[tid].sym;
            if (s > 0 && g_syms[s].name != 0) return g_syms[s].name;
            return spIntern("_anon");
        }
        default:
            return spIntern("void*");
    }
}

int unwrapAliasSym(int symId) {
    int guard = 0;
    while (symId > 0 && g_syms[symId].kind == SymKind.SK_ALIAS && guard < 32) {
        if (g_syms[symId].targetSym == 0 && g_syms[symId].nodeId > 0 &&
            g_nodes[g_syms[symId].nodeId].kind == NodeKind.NK_IMPORT_BIND &&
            g_syms[symId].ownerSym > 0 && g_syms[g_syms[symId].ownerSym].ownScope > 0) {
            int t = scopeLookupLocal(g_syms[g_syms[symId].ownerSym].ownScope, g_nodes[g_syms[symId].nodeId].name);
            if (t <= 0) t = scopeLookup(g_syms[g_syms[symId].ownerSym].ownScope, g_nodes[g_syms[symId].nodeId].name);
            if (t > 0 && t != symId) g_syms[symId].targetSym = t;
        }
        if (g_syms[symId].targetSym <= 0) break;
        symId = g_syms[symId].targetSym;
        guard += 1;
    }
    return symId;
}

// =========================================================================
// Module Loading
// =========================================================================

int findLoadedModule(int modName) {
    for (int i = 0; i < g_n_mods; i++) {
        int ms = g_mod_syms[i];
        if (g_syms[ms].name == modName) return ms;
    }
    return 0;
}

int findLoadedModuleByFile(int fileOff) {
    for (int i = 0; i < g_n_mods; i++) {
        int ms = g_mod_syms[i];
        int nd = g_syms[ms].nodeId;
        if (nd > 0 && g_nodes[nd].name2 == fileOff) return ms;
    }
    return 0;
}

int loadModuleFromFile(const(char)* path, int explicitModName) {
    int fileOff = spIntern(path);
    int existing = findLoadedModuleByFile(fileOff);
    if (existing > 0) return existing;

    long flen = 0;
    char* src = readEntireFile(path, flen);
    if (src == null) return 0;

    TokList tl;
    tlInit(tl);
    lexSource(path, src, flen, tl);

    Parser p;
    pInit(p, path, tl);
    int modNode = parseModule(p);
    free(tl.data);
    free(src);

    int modName = g_nodes[modNode].name;
    if (modName == 0) modName = explicitModName;
    if (modName == 0) {
        // Derive module name from basename without .d
        long plen = cast(long)strlen(path);
        long start = plen;
        while (start > 0 && path[start - 1] != '/') start -= 1;
        long end = plen;
        if (end > start + 2 && path[end - 2] == '.' && path[end - 1] == 'd') end -= 2;
        modName = spInternN(path + start, end - start);
        g_nodes[modNode].name = modName;
    }

    int dup = findLoadedModule(modName);
    if (dup > 0) return dup;

    int modSym = newSym(SymKind.SK_MODULE, modName, g_univ_scope, modNode);
    int modSc = newScope(g_univ_scope, modSym);
    g_scopes[modSc].isModuleScope = true;
    g_syms[modSym].ownScope = modSc;
    g_nodes[modNode].semaSym = modSym;

    if (g_n_mods < MAX_MODS) {
        g_mod_syms[g_n_mods] = modSym;
        g_n_mods += 1;
    }
    if (spEqStr(modName, "object")) {
        g_object_mod_sym = modSym;
    }
    return modSym;
}

int loadModuleByName(int modName) {
    if (modName == 0) return 0;
    int existing = findLoadedModule(modName);
    if (existing > 0) return existing;

    // Convert foo.bar.baz -> foo/bar/baz
    const(char)* mn = spAt(modName);
    StrBuf rel;
    sbInit(rel);
    for (long i = 0; mn[i] != 0; i++) {
        sbChar(rel, mn[i] == '.' ? cast(ubyte)'/' : cast(ubyte)mn[i]);
    }

    for (int i = 0; i < g_n_import_paths; i++) {
        const(char)* dir = spAt(g_import_paths[i]);
        // Try <dir>/<rel>.d
        StrBuf path;
        sbInit(path);
        sbStr(path, dir); sbChar(path, '/'); sbStrN(path, rel.data, rel.len); sbStr(path, ".d");
        int ms = loadModuleFromFile(path.data, modName);
        if (ms > 0) { free(path.data); free(rel.data); return ms; }

        // Try <dir>/<rel>.di
        sbReset(path);
        sbStr(path, dir); sbChar(path, '/'); sbStrN(path, rel.data, rel.len); sbStr(path, ".di");
        ms = loadModuleFromFile(path.data, modName);
        if (ms > 0) { free(path.data); free(rel.data); return ms; }

        // Try <dir>/<rel>/package.d
        sbReset(path);
        sbStr(path, dir); sbChar(path, '/'); sbStrN(path, rel.data, rel.len); sbStr(path, "/package.d");
        ms = loadModuleFromFile(path.data, modName);
        free(path.data);
        if (ms > 0) { free(rel.data); return ms; }
    }
    free(rel.data);
    return 0;
}

// Register qualified module path `a.b.c` in scope so `a.b.c.sym` resolves
void registerQualifiedModule(int scopeId, int fullModName, int modSym) {
    const(char)* s = spAt(fullModName);
    long slen = cast(long)strlen(s);
    int curScope = scopeId;
    long pos = 0;
    while (pos < slen) {
        long start = pos;
        while (pos < slen && s[pos] != '.') pos += 1;
        int part = spInternN(s + start, pos - start);
        bool isLast = (pos >= slen);
        if (pos < slen && s[pos] == '.') pos += 1;

        int existing = scopeLookupLocal(curScope, part);
        if (isLast) {
            if (existing == 0) {
                int im = newSym(SymKind.SK_IMPORT_MOD, part, curScope, 0);
                g_syms[im].targetSym = modSym;
                g_syms[im].ownScope = g_syms[modSym].ownScope;
            }
        } else {
            if (existing == 0) {
                int pkg = newSym(SymKind.SK_IMPORT_MOD, part, curScope, 0);
                int pkgSc = newScope(0, pkg);
                g_syms[pkg].ownScope = pkgSc;
                curScope = pkgSc;
            } else {
                if (g_syms[existing].ownScope == 0) {
                    g_syms[existing].ownScope = newScope(0, existing);
                }
                curScope = g_syms[existing].ownScope;
            }
        }
    }
}

// =========================================================================
// Pass 1: Collect Declarations into Scopes
// =========================================================================

void collectDeclList(int kidsStart, int kidsLen, int scopeId, int ownerSym, int modSym);

void collectOneDecl(int nodeId, int scopeId, int ownerSym, int modSym) {
    if (nodeId <= 0) return;
    int k = g_nodes[nodeId].kind;

    if (k == NodeKind.NK_EMPTY || k == NodeKind.NK_UNITTEST ||
        k == NodeKind.NK_INVARIANT || k == NodeKind.NK_STATIC_ASSERT) {
        return;
    }

    if (k == NodeKind.NK_ATTR_BLK) {
        collectDeclList(g_nodes[nodeId].kidsStart, g_nodes[nodeId].kidsLen, scopeId, ownerSym, modSym);
        return;
    }

    if (k == NodeKind.NK_VERSION_ASSIGN) {
        if (g_nodes[nodeId].name != 0) addVersion(spAt(g_nodes[nodeId].name));
        return;
    }

    if (k == NodeKind.NK_VERSION_BLK) {
        bool take = (g_nodes[nodeId].flags == 0) ? hasVersion(g_nodes[nodeId].name) : false;
        if (take) collectOneDecl(g_nodes[nodeId].a, scopeId, ownerSym, modSym);
        else collectOneDecl(g_nodes[nodeId].b, scopeId, ownerSym, modSym);
        return;
    }

    if (k == NodeKind.NK_DEBUG_BLK) {
        // debug disabled in Stage-0 bootstrap
        collectOneDecl(g_nodes[nodeId].b, scopeId, ownerSym, modSym);
        return;
    }

    if (k == NodeKind.NK_STATIC_IF) {
        CtEnv env; env.nVars = 0; env.returned = false; env.depth = 0;
        CtVal cv = evalCtfeExpr(g_nodes[nodeId].a, scopeId, env);
        if (ctIsTrue(cv)) collectOneDecl(g_nodes[nodeId].b, scopeId, ownerSym, modSym);
        else collectOneDecl(g_nodes[nodeId].c, scopeId, ownerSym, modSym);
        return;
    }

    if (k == NodeKind.NK_IMPORT) {
        int impFlags = g_nodes[nodeId].flags;
        int ks = g_nodes[nodeId].kidsStart;
        int kl = g_nodes[nodeId].kidsLen;
        for (int i = 0; i < kl; i++) {
            int item = g_kids[ks + i];
            int modName = g_nodes[item].name;
            int targetMod = loadModuleByName(modName);
            if (targetMod <= 0) continue;
            // Ensure imported module's decls are collected if not yet done
            if (g_syms[targetMod].state == 0) {
                g_syms[targetMod].state = 1;
                int mn = g_syms[targetMod].nodeId;
                collectDeclList(g_nodes[mn].kidsStart, g_nodes[mn].kidsLen,
                                g_syms[targetMod].ownScope, targetMod, targetMod);
            }
            int targetSc = g_syms[targetMod].ownScope;
            if (g_nodes[item].flags == 1) {
                // Selective import: `import foo : Bar, local = Baz;`
                int bks = g_nodes[item].kidsStart;
                int bkl = g_nodes[item].kidsLen;
                for (int bi = 0; bi < bkl; bi++) {
                    int b = g_kids[bks + bi];
                    int origName = g_nodes[b].name;
                    int localName = g_nodes[b].name2 != 0 ? g_nodes[b].name2 : origName;
                    int target = scopeLookupLocal(targetSc, origName);
                    int al = newSym(SymKind.SK_ALIAS, localName, scopeId, b);
                    g_syms[al].targetSym = target;
                    g_syms[al].ownerSym = targetMod;
                    g_syms[al].flags = impFlags;
                }
            } else if (g_nodes[item].name2 != 0) {
                // Renamed import: `import myfoo = foo.bar;`
                int im = newSym(SymKind.SK_IMPORT_MOD, g_nodes[item].name2, scopeId, item);
                g_syms[im].targetSym = targetMod;
                g_syms[im].ownScope = targetSc;
            } else {
                // Always register qualified module path `foo.bar`
                registerQualifiedModule(scopeId, modName, targetMod);
                if ((impFlags & AttrFlags.AF_STATIC) == 0) {
                    scopeAddImport(scopeId, targetSc);
                    if ((impFlags & AttrFlags.AF_PUBLIC) != 0) {
                        scopeAddPubImport(scopeId, targetSc);
                    }
                }
            }
        }
        return;
    }

    if (k == NodeKind.NK_STRUCT || k == NodeKind.NK_UNION ||
        k == NodeKind.NK_CLASS || k == NodeKind.NK_INTERFACE) {
        int name = g_nodes[nodeId].name;
        // Template struct/class?
        if (g_nodes[nodeId].d > 0) {
            int ts = newSym(SymKind.SK_TEMPLATE, name, scopeId, nodeId);
            g_syms[ts].ownerSym = ownerSym;
            g_syms[ts].flags = g_nodes[nodeId].flags;
            g_nodes[nodeId].semaSym = ts;
            return;
        }
        // Anonymous struct/union inside another struct/union/class:
        // Create an anonymous aggregate for true union/struct layout, add an unnamed layout field
        // in the parent, and hoist named fields with offsets computed relative to the container!
        if (name == 0 && (k == NodeKind.NK_STRUCT || k == NodeKind.NK_UNION) &&
            ownerSym > 0 && (g_syms[ownerSym].kind == SymKind.SK_STRUCT ||
                             g_syms[ownerSym].kind == SymKind.SK_UNION ||
                             g_syms[ownerSym].kind == SymKind.SK_CLASS)) {
            int ask = (k == NodeKind.NK_UNION) ? SymKind.SK_UNION : SymKind.SK_STRUCT;
            int anonSym = newSym(ask, 0, 0, nodeId);
            g_syms[anonSym].ownerSym = ownerSym;
            g_syms[anonSym].flags = g_nodes[nodeId].flags;
            int anonSc = newScope(scopeId, anonSym);
            g_syms[anonSym].ownScope = anonSc;
            int atid = newType(TypeKind.TY_STRUCT, 0, 1);
            g_types[atid].sym = anonSym;
            g_syms[anonSym].typeId = atid;
            collectDeclList(g_nodes[nodeId].kidsStart, g_nodes[nodeId].kidsLen, anonSc, anonSym, modSym);
            // Unnamed container field in parent scope (drives layout)
            int lf = newSym(SymKind.SK_FIELD, 0, scopeId, nodeId);
            g_syms[lf].ownerSym = ownerSym;
            g_syms[lf].typeId = atid;
            g_syms[lf].targetSym = anonSym;
            // Hoist all named fields (and non-field symbols like methods/enums/types) into parent scope
            int cur = g_scopes[anonSc].firstSym;
            while (cur > 0) {
                if (g_syms[cur].kind == SymKind.SK_FIELD && g_syms[cur].name != 0) {
                    int hf = newSym(SymKind.SK_FIELD, g_syms[cur].name, scopeId, g_syms[cur].nodeId);
                    g_syms[hf].ownerSym = ownerSym;
                    g_syms[hf].flags = g_syms[cur].flags | 0x20000000;
                    g_syms[hf].targetSym = cur;
                    g_syms[hf].anonContainer = lf;
                }
                cur = g_syms[cur].nextInScope;
            }
            return;
        }
        int sk = SymKind.SK_STRUCT;
        if (k == NodeKind.NK_UNION) sk = SymKind.SK_UNION;
        else if (k == NodeKind.NK_CLASS) sk = SymKind.SK_CLASS;
        else if (k == NodeKind.NK_INTERFACE) sk = SymKind.SK_INTERFACE;

        // Reuse opaque forward declaration if already present
        int sym = (name != 0) ? scopeLookupLocal(scopeId, name) : 0;
        if (sym > 0 && g_syms[sym].kind == sk && g_nodes[g_syms[sym].nodeId].op == 1 && g_nodes[nodeId].op == 0) {
            g_syms[sym].nodeId = nodeId;
            g_syms[sym].flags |= g_nodes[nodeId].flags;
        } else {
            sym = newSym(sk, name, scopeId, nodeId);
            g_syms[sym].ownerSym = ownerSym;
            g_syms[sym].flags = g_nodes[nodeId].flags;
            int ownSc = newScope(scopeId, sym);
            if (sk == SymKind.SK_CLASS || sk == SymKind.SK_INTERFACE) g_scopes[ownSc].isClassScope = true;
            g_syms[sym].ownScope = ownSc;

            int tk = (sk == SymKind.SK_CLASS || sk == SymKind.SK_INTERFACE) ? TypeKind.TY_CLASS : TypeKind.TY_STRUCT;
            int tid = newType(tk, cast(long)g_ptr_size, g_ptr_size);
            g_types[tid].sym = sym;
            g_syms[sym].typeId = tid;
            if (sk == SymKind.SK_CLASS || sk == SymKind.SK_INTERFACE) enqueueEmitClass(sym);
        }
        g_nodes[nodeId].semaSym = sym;

        if (g_nodes[nodeId].op == 0) {
            collectDeclList(g_nodes[nodeId].kidsStart, g_nodes[nodeId].kidsLen,
                            g_syms[sym].ownScope, sym, modSym);
        }
        return;
    }

    if (k == NodeKind.NK_ENUM) {
        int name = g_nodes[nodeId].name;
        int targetSc = scopeId;
        int enumSym = 0;
        int enumTy = g_ty_i32;
        if (name != 0) {
            enumSym = newSym(SymKind.SK_ENUM, name, scopeId, nodeId);
            g_syms[enumSym].ownerSym = ownerSym;
            int ownSc = newScope(scopeId, enumSym);
            g_syms[enumSym].ownScope = ownSc;
            enumTy = newType(TypeKind.TY_ENUM, 4, 4);
            g_types[enumTy].sym = enumSym;
            g_types[enumTy].elem = g_ty_i32;
            g_syms[enumSym].typeId = enumTy;
            targetSc = ownSc;
        }
        long nextVal = 0;
        int ks = g_nodes[nodeId].kidsStart;
        int kl = g_nodes[nodeId].kidsLen;
        for (int i = 0; i < kl; i++) {
            int m = g_kids[ks + i];
            int ms = newSym(SymKind.SK_ENUM_MEM, g_nodes[m].name, targetSc, m);
            g_syms[ms].typeId = enumTy;
            g_syms[ms].ownerSym = enumSym;
            if (g_nodes[m].b > 0) {
                CtEnv env; env.nVars = 0; env.returned = false; env.depth = 0;
                CtVal cv = evalCtfeExpr(g_nodes[m].b, targetSc, env);
                if (cv.kind == CtValKind.CV_STR) {
                    g_syms[ms].cstrOff = cv.strOff;
                    g_syms[ms].cstrLen = cv.strLen;
                    g_syms[ms].typeId = g_ty_string;
                } else {
                    g_syms[ms].cval = cv.uval;
                    nextVal = cv.ival + 1;
                }
            } else {
                g_syms[ms].cval = cast(ulong)nextVal;
                nextVal += 1;
            }
        }
        return;
    }

    if (k == NodeKind.NK_ALIAS) {
        if (g_nodes[nodeId].d > 0) {
            int ts = newSym(SymKind.SK_TEMPLATE, g_nodes[nodeId].name, scopeId, nodeId);
            g_syms[ts].ownerSym = ownerSym;
            return;
        }
        int al = newSym(SymKind.SK_ALIAS, g_nodes[nodeId].name, scopeId, nodeId);
        g_syms[al].ownerSym = ownerSym;
        g_syms[al].flags = g_nodes[nodeId].flags;
        g_nodes[nodeId].semaSym = al;
        return;
    }

    if (k == NodeKind.NK_ALIAS_THIS) {
        if (ownerSym > 0) g_syms[ownerSym].aliasThis = g_nodes[nodeId].name;
        return;
    }

    if (k == NodeKind.NK_TEMPLATE) {
        int ts = newSym(SymKind.SK_TEMPLATE, g_nodes[nodeId].name, scopeId, nodeId);
        g_syms[ts].ownerSym = ownerSym;
        g_syms[ts].flags = g_nodes[nodeId].flags;
        g_nodes[nodeId].semaSym = ts;
        return;
    }

    if (k == NodeKind.NK_FUNC || k == NodeKind.NK_CTOR || k == NodeKind.NK_DTOR || k == NodeKind.NK_POSTBLIT) {
        if (g_nodes[nodeId].d > 0) {
            // Zero-template-parameter constrained function/ctor (`this()(T[] elems...) if (is(T == class))`):
            // evaluate constraint in current scope and register as a normal function overload if satisfied!
            if (g_nodes[g_nodes[nodeId].d].kidsLen == 0) {
                if (g_nodes[nodeId].c > 0) {
                    CtEnv env; env.nVars = 0; env.returned = false; env.depth = 0;
                    CtVal cv = evalCtfeExpr(g_nodes[nodeId].c, scopeId, env);
                    if (!ctIsTrue(cv)) return;
                }
                g_nodes[nodeId].d = 0;
            } else {
                // Template function
                int ts = newSym(SymKind.SK_TEMPLATE, g_nodes[nodeId].name, scopeId, nodeId);
                g_syms[ts].ownerSym = ownerSym;
                g_syms[ts].flags = g_nodes[nodeId].flags;
                g_nodes[nodeId].semaSym = ts;
                return;
            }
        }
        int fn = newSym(SymKind.SK_FUNC, g_nodes[nodeId].name, scopeId, nodeId);
        g_syms[fn].ownerSym = ownerSym;
        g_syms[fn].flags = g_nodes[nodeId].flags;
        int ownerNm = (ownerSym > 0 && g_syms[ownerSym].kind != SymKind.SK_MODULE) ? g_syms[ownerSym].name : 0;
        int modNm = (modSym > 0) ? g_syms[modSym].name : 0;
        // Special case: C main or D main
        if (spEqStr(g_nodes[nodeId].name, "main") && ownerNm == 0) {
            if ((g_nodes[nodeId].flags & AttrFlags.AF_EXTERN_C) != 0) {
                g_syms[fn].mangled = spIntern("main");
            } else {
                g_syms[fn].mangled = spIntern("_Dmain");
            }
        } else {
            g_syms[fn].mangled = makeMangledName(modNm, ownerNm, g_nodes[nodeId].name,
                                                 g_nodes[nodeId].flags, g_nodes[nodeId].name2);
        }
        g_nodes[nodeId].semaSym = fn;
        if (g_nodes[nodeId].b > 0) enqueueEmitFunc(fn);
        return;
    }

    if (k == NodeKind.NK_VAR) {
        int fl = g_nodes[nodeId].flags;
        // Manifest constant (`enum X = ...;`)
        if ((fl & AttrFlags.AF_ENUM) != 0) {
            if (g_nodes[nodeId].d > 0) {
                int ts = newSym(SymKind.SK_TEMPLATE, g_nodes[nodeId].name, scopeId, nodeId);
                g_syms[ts].ownerSym = ownerSym;
                return;
            }
            int ms = newSym(SymKind.SK_ENUM_MEM, g_nodes[nodeId].name, scopeId, nodeId);
            g_syms[ms].flags = fl;
            g_syms[ms].ownerSym = ownerSym;
            if (g_nodes[nodeId].b > 0) {
                CtEnv env; env.nVars = 0; env.returned = false; env.depth = 0;
                CtVal cv = evalCtfeExpr(g_nodes[nodeId].b, scopeId, env);
                if (cv.kind == CtValKind.CV_STR) {
                    g_syms[ms].cstrOff = cv.strOff;
                    g_syms[ms].cstrLen = cv.strLen;
                    g_syms[ms].typeId = g_ty_string;
                } else if (cv.kind == CtValKind.CV_INT || cv.kind == CtValKind.CV_BOOL) {
                    g_syms[ms].cval = cv.uval;
                    g_syms[ms].typeId = (cv.kind == CtValKind.CV_BOOL) ? g_ty_bool : g_ty_i64;
                } else {
                    g_syms[ms].flags |= 0x40000000;
                    g_syms[ms].typeId = g_ty_i64;
                }
            }
            return;
        }

        bool isAggMember = ownerSym > 0 &&
            (g_syms[ownerSym].kind == SymKind.SK_STRUCT ||
             g_syms[ownerSym].kind == SymKind.SK_UNION ||
             g_syms[ownerSym].kind == SymKind.SK_CLASS ||
             g_syms[ownerSym].kind == SymKind.SK_INTERFACE);
        bool isStatic = (fl & (AttrFlags.AF_STATIC | AttrFlags.AF_GSHARED)) != 0;

        int sk = (isAggMember && !isStatic) ? SymKind.SK_FIELD : SymKind.SK_VAR;
        int vs = newSym(sk, g_nodes[nodeId].name, scopeId, nodeId);
        g_syms[vs].ownerSym = ownerSym;
        g_syms[vs].flags = fl;
        if (sk == SymKind.SK_VAR) {
            int ownerNm = (ownerSym > 0 && g_syms[ownerSym].kind != SymKind.SK_MODULE) ? g_syms[ownerSym].name : 0;
            int modNm = (modSym > 0) ? g_syms[modSym].name : 0;
            g_syms[vs].mangled = makeMangledName(modNm, ownerNm, g_nodes[nodeId].name, fl, g_nodes[nodeId].name2);
            enqueueEmitGlobal(vs);
        }
        g_nodes[nodeId].semaSym = vs;
        return;
    }

    if (k == NodeKind.NK_MIXIN_DECL) {
        if (g_nodes[nodeId].op == 1) {
            // String mixin: `mixin(expr);` (g_nodes[nodeId].a is NK_MIXIN_EXPR wrapping expr in .a)
            int mxExpr = g_nodes[nodeId].a;
            int inner = (mxExpr > 0 && g_nodes[mxExpr].kind == NodeKind.NK_MIXIN_EXPR) ? g_nodes[mxExpr].a : mxExpr;
            CtEnv env; env.nVars = 0; env.returned = false; env.depth = 0;
            CtVal mv = evalCtfeExpr(inner, scopeId, env);
            if (mv.kind == CtValKind.CV_STR && mv.strLen > 0) {
                int parsed = parseMixinDeclsFromStr(spAt(mv.strOff), cast(long)mv.strLen, g_nodes[nodeId].flags);
                if (parsed > 0) collectOneDecl(parsed, scopeId, ownerSym, modSym);
            } else {
                enqueueDeferredMixin(nodeId, scopeId, ownerSym, modSym);
            }
        } else if (g_nodes[nodeId].op == 2) {
            // Template mixin: `mixin Foo!(args) [ident];`
            expandTemplateMixin(nodeId, scopeId, ownerSym, modSym);
        }
        return;
    }
}

void collectDeclList(int kidsStart, int kidsLen, int scopeId, int ownerSym, int modSym) {
    for (int i = 0; i < kidsLen; i++) {
        collectOneDecl(g_kids[kidsStart + i], scopeId, ownerSym, modSym);
    }
}

// =========================================================================
// Template & Mixin-Template Instantiation
// =========================================================================

void bindTemplateParams(int tparamsNode, int argsStart, int argsLen, int callScope, int instScope) {
    if (tparamsNode <= 0) return;
    int tks = g_nodes[tparamsNode].kidsStart;
    int tkl = g_nodes[tparamsNode].kidsLen;
    for (int i = 0; i < tkl; i++) {
        int tp = g_kids[tks + i];
        int pName = g_nodes[tp].name;
        if (pName == 0) continue;
        if ((g_nodes[tp].flags & 2) != 0) continue; // variadic tuple param handled separately
        int argNode = (i < argsLen) ? g_kids[argsStart + i] : g_nodes[tp].b;
        int argScope = (i < argsLen) ? callScope : instScope;
        if (argNode <= 0) continue;

        if ((g_nodes[tp].flags & 8) != 0) {
            // Value template param
            CtEnv env; env.nVars = 0; env.returned = false; env.depth = 0;
            CtVal cv = evalCtfeExpr(argNode, argScope, env);
            int ms = newSym(SymKind.SK_ENUM_MEM, pName, instScope, tp);
            g_syms[ms].state = 2;
            if (cv.kind == CtValKind.CV_STR) {
                g_syms[ms].cstrOff = cv.strOff;
                g_syms[ms].cstrLen = cv.strLen;
                g_syms[ms].typeId = g_ty_string;
            } else {
                g_syms[ms].cval = cv.uval;
                g_syms[ms].typeId = g_ty_i64;
            }
        } else if ((g_nodes[tp].flags & 1) != 0) {
            // Alias template param
            int targetSym = resolveSymInExpr(argNode, argScope);
            int al = newSym(SymKind.SK_ALIAS, pName, instScope, tp);
            g_syms[al].targetSym = targetSym;
            g_syms[al].state = 2;
            if (targetSym <= 0) {
                g_syms[al].typeId = resolveTypeNode(argNode, argScope);
            }
        } else {
            // Type template param
            int tid = resolveTypeNode(argNode, argScope);
            int al = newSym(SymKind.SK_ALIAS, pName, instScope, tp);
            g_syms[al].typeId = tid;
            g_syms[al].state = 2;
            if (tid > 0 && (g_types[tid].kind == TypeKind.TY_STRUCT ||
                            g_types[tid].kind == TypeKind.TY_CLASS ||
                            g_types[tid].kind == TypeKind.TY_ENUM)) {
                g_syms[al].targetSym = g_types[tid].sym;
            }
        }
    }
}

void expandTemplateMixin(int mixinNode, int scopeId, int ownerSym, int modSym) {
    int target = g_nodes[mixinNode].a;
    int tmplSym = 0;
    int argsStart = 0;
    int argsLen = 0;
    if (g_nodes[target].kind == NodeKind.NK_TMPL_INST) {
        tmplSym = resolveSymInExpr(g_nodes[target].a, scopeId);
        argsStart = g_nodes[target].kidsStart;
        argsLen = g_nodes[target].kidsLen;
    } else {
        tmplSym = resolveSymInExpr(target, scopeId);
    }
    tmplSym = unwrapAliasSym(tmplSym);
    if (tmplSym <= 0 || g_syms[tmplSym].kind != SymKind.SK_TEMPLATE) return;

    int tnode = g_syms[tmplSym].nodeId;
    int targetSc = scopeId;
    if (g_nodes[mixinNode].name != 0) {
        // Named mixin scope: `mixin ParseVisitMethods!ASTCodegen __methods;`
        int ms = newSym(SymKind.SK_IMPORT_MOD, g_nodes[mixinNode].name, scopeId, mixinNode);
        targetSc = newScope(scopeId, ownerSym);
        g_syms[ms].ownScope = targetSc;
    }
    int bindSc = newScope(g_syms[tmplSym].scopeId, ownerSym);
    bindTemplateParams(g_nodes[tnode].d, argsStart, argsLen, scopeId, bindSc);

    // Clone template body decls and collect into targetSc (with bindSc and template's defining scope imported)
    scopeAddImport(targetSc, bindSc);
    scopeAddImport(targetSc, g_syms[tmplSym].scopeId);
    int ks = g_nodes[tnode].kidsStart;
    int kl = g_nodes[tnode].kidsLen;
    for (int i = 0; i < kl; i++) {
        int cloned = cloneNode(g_kids[ks + i]);
        collectOneDecl(cloned, targetSc, ownerSym, modSym);
    }
}

int selectTemplateOverload(int firstSym, int argsStart, int argsLen, int callScope) {
    firstSym = unwrapAliasSym(firstSym);
    if (firstSym <= 0 || g_syms[firstSym].nextOverload <= 0) return firstSym;
    int best = firstSym;
    int bestScore = -1000000;
    int cur = firstSym;
    int guard = 0;
    while (cur > 0 && guard < 128) {
        guard += 1;
        int u = unwrapAliasSym(cur);
        if (u > 0 && g_syms[u].kind == SymKind.SK_TEMPLATE && g_syms[u].nodeId > 0) {
            int origNode = g_syms[u].nodeId;
            int tparams = g_nodes[origNode].d;
            if (tparams > 0) {
                int tks = g_nodes[tparams].kidsStart;
                int tkl = g_nodes[tparams].kidsLen;
                int minReq = 0;
                bool hasTuple = false;
                for (int ti = 0; ti < tkl; ti++) {
                    int tp = g_kids[tks + ti];
                    if ((g_nodes[tp].flags & 2) != 0) {
                        hasTuple = true;
                    } else if (g_nodes[tp].b == 0) {
                        minReq += 1;
                    }
                }
                bool ok = (argsLen >= minReq && (hasTuple || argsLen <= tkl));
                int score = hasTuple ? 1 : 2;
                for (int ti = 0; ok && ti < tkl && ti < argsLen; ti++) {
                    int tp = g_kids[tks + ti];
                    if ((g_nodes[tp].flags & 2) != 0) break;
                    if ((g_nodes[tp].flags & 15) == 0 && g_nodes[tp].c != 0) {
                        int argTy = resolveTypeNode(g_kids[argsStart + ti], callScope);
                        int specTy = resolveTypeNode(g_nodes[tp].c, g_syms[u].scopeId);
                        if (argTy > 0 && specTy > 0 && argTy == specTy) {
                            score += 20;
                        } else if (argTy > 0 && specTy > 0 &&
                                   g_types[argTy].kind == TypeKind.TY_CLASS &&
                                   g_types[specTy].kind == TypeKind.TY_CLASS &&
                                   typesConvertible(argTy, specTy)) {
                            score += 10;
                        } else {
                            ok = false;
                        }
                    }
                }
                if (ok && score > bestScore) {
                    bestScore = score;
                    best = u;
                }
            }
        }
        cur = g_syms[cur].nextOverload;
    }
    return best;
}

int makeVargName(int idx) {
    char[32] buf;
    buf[0] = '_'; buf[1] = '_'; buf[2] = 'v'; buf[3] = 'a'; buf[4] = 'r'; buf[5] = 'g'; buf[6] = '_';
    int pos = 7;
    if (idx >= 10) {
        buf[pos] = cast(char)('0' + (idx / 10));
        pos += 1;
    }
    buf[pos] = cast(char)('0' + (idx % 10));
    pos += 1;
    return spInternN(cast(const(char)*)&buf[0], pos);
}

void expandTupleArgInAst(int nodeId, int vParamName, int m) {
    if (nodeId <= 0) return;
    int k = g_nodes[nodeId].kind;
    if (k == NodeKind.NK_DOT && g_nodes[nodeId].a > 0 &&
        g_nodes[g_nodes[nodeId].a].kind == NodeKind.NK_IDENT_EXPR &&
        g_nodes[g_nodes[nodeId].a].name == vParamName &&
        spEqStr(g_nodes[nodeId].name, "length")) {
        g_nodes[nodeId].kind = NodeKind.NK_INT_LIT;
        g_nodes[nodeId].ival = cast(long)m;
        g_nodes[nodeId].a = 0;
        return;
    }
    if (k == NodeKind.NK_INDEX && g_nodes[nodeId].a > 0 &&
        g_nodes[g_nodes[nodeId].a].kind == NodeKind.NK_IDENT_EXPR &&
        g_nodes[g_nodes[nodeId].a].name == vParamName &&
        g_nodes[nodeId].b > 0 && g_nodes[g_nodes[nodeId].b].kind == NodeKind.NK_INT_LIT) {
        int idx = cast(int)g_nodes[g_nodes[nodeId].b].ival;
        if (idx >= 0 && idx < m) {
            g_nodes[nodeId].kind = NodeKind.NK_IDENT_EXPR;
            g_nodes[nodeId].name = makeVargName(idx);
            g_nodes[nodeId].a = 0;
            g_nodes[nodeId].b = 0;
            return;
        }
    }
    if (g_nodes[nodeId].a > 0) expandTupleArgInAst(g_nodes[nodeId].a, vParamName, m);
    if (g_nodes[nodeId].b > 0) expandTupleArgInAst(g_nodes[nodeId].b, vParamName, m);
    if (g_nodes[nodeId].c > 0) expandTupleArgInAst(g_nodes[nodeId].c, vParamName, m);
    if (g_nodes[nodeId].d > 0) expandTupleArgInAst(g_nodes[nodeId].d, vParamName, m);

    int ks = g_nodes[nodeId].kidsStart;
    int kl = g_nodes[nodeId].kidsLen;
    if (kl <= 0) return;

    if (k == NodeKind.NK_CALL || k == NodeKind.NK_NEW) {
        bool hasExpand = false;
        for (int i = 0; i < kl; i++) {
            int ch = g_kids[ks + i];
            if (ch > 0 && g_nodes[ch].kind == NodeKind.NK_IDENT_EXPR && g_nodes[ch].name == vParamName) {
                hasExpand = true;
                break;
            }
        }
        if (hasExpand) {
            KidBuf nk;
            kbInit(nk);
            for (int i = 0; i < kl; i++) {
                int ch = g_kids[ks + i];
                if (ch > 0 && g_nodes[ch].kind == NodeKind.NK_IDENT_EXPR && g_nodes[ch].name == vParamName) {
                    for (int j = 0; j < m; j++) {
                        int vn = newNode(NodeKind.NK_IDENT_EXPR, g_nodes[ch].line);
                        g_nodes[vn].name = makeVargName(j);
                        kbPush(nk, vn);
                    }
                } else {
                    expandTupleArgInAst(ch, vParamName, m);
                    kbPush(nk, ch);
                }
            }
            kbCommit(nk, nodeId);
            return;
        }
    }
    for (int i = 0; i < kl; i++) {
        expandTupleArgInAst(g_kids[ks + i], vParamName, m);
    }
}

int instantiateTemplateWithCallArgs(int tmplInstNode, int callArgsStart, int callArgsLen, int callScope) {
    int tmplSym = resolveSymInExpr(g_nodes[tmplInstNode].a, callScope);
    if (tmplSym > 0 && g_syms[unwrapAliasSym(tmplSym)].kind != SymKind.SK_TEMPLATE &&
        (g_nodes[g_nodes[tmplInstNode].a].kind == NodeKind.NK_IDENT_EXPR ||
         g_nodes[g_nodes[tmplInstNode].a].kind == NodeKind.NK_TY_IDENT)) {
        int sc = g_scopes[callScope].parent;
        while (sc > 0) {
            int cand = scopeLookup(sc, g_nodes[g_nodes[tmplInstNode].a].name);
            if (cand > 0 && g_syms[unwrapAliasSym(cand)].kind == SymKind.SK_TEMPLATE) {
                tmplSym = cand;
                break;
            }
            sc = g_scopes[sc].parent;
        }
    }
    int targsStart = g_nodes[tmplInstNode].kidsStart;
    int targsLen = g_nodes[tmplInstNode].kidsLen;
    tmplSym = selectTemplateOverload(tmplSym, targsStart, targsLen, callScope);
    if (tmplSym <= 0 || g_syms[tmplSym].kind != SymKind.SK_TEMPLATE) return 0;

    int origNode = g_syms[tmplSym].nodeId;
    int tparams = (origNode > 0) ? g_nodes[origNode].d : 0;
    int tupleTpName = 0;
    if (origNode > 0 && g_nodes[origNode].kind == NodeKind.NK_FUNC && tparams > 0) {
        int tks = g_nodes[tparams].kidsStart;
        int tkl = g_nodes[tparams].kidsLen;
        for (int ti = 0; ti < tkl; ti++) {
            int tp = g_kids[tks + ti];
            if ((g_nodes[tp].flags & 2) != 0) {
                tupleTpName = g_nodes[tp].name;
                break;
            }
        }
    }
    if (tupleTpName == 0) {
        return instantiateTemplate(tmplSym, targsStart, targsLen, callScope);
    }

    // Find function parameter whose type is `tupleTpName` (e.g. `Args args`)
    int pks = g_nodes[origNode].kidsStart;
    int pkl = g_nodes[origNode].kidsLen;
    int vParamIdx = -1;
    int vParamName = 0;
    for (int pi = 0; pi < pkl; pi++) {
        int prm = g_kids[pks + pi];
        int ptyN = g_nodes[prm].a;
        while (ptyN > 0 && g_nodes[ptyN].kind == NodeKind.NK_TY_QUAL) ptyN = g_nodes[ptyN].a;
        if (ptyN > 0 && g_nodes[ptyN].kind == NodeKind.NK_TY_IDENT && g_nodes[ptyN].name == tupleTpName) {
            vParamIdx = pi;
            vParamName = g_nodes[prm].name;
            break;
        }
    }
    if (vParamIdx < 0) {
        return instantiateTemplate(tmplSym, targsStart, targsLen, callScope);
    }

    int m = callArgsLen - vParamIdx;
    if (m < 0) m = 0;
    if (m > 32) m = 32;
    int[32] vTypes;
    for (int j = 0; j < m; j++) {
        int aty = resolveExprType(g_kids[callArgsStart + vParamIdx + j], callScope);
        if (aty <= 0 || aty == g_ty_err) aty = g_ty_i64;
        vTypes[j] = aty;
    }

    // Build deterministic cache key including deduced variadic argument types
    StrBuf key;
    sbInit(key);
    sbInt(key, cast(long)tmplSym);
    int vtks = (tparams > 0) ? g_nodes[tparams].kidsStart : 0;
    int vtkl = (tparams > 0) ? g_nodes[tparams].kidsLen : 0;
    for (int i = 0; i < targsLen; i++) {
        sbChar(key, ',');
        int a = g_kids[targsStart + i];
        bool isAliasParam = (i < vtkl && (g_nodes[g_kids[vtks + i]].flags & 1) != 0);
        bool isValParam = (i < vtkl && (g_nodes[g_kids[vtks + i]].flags & 8) != 0);
        if (isAliasParam) {
            int asym = unwrapAliasSym(resolveSymInExpr(a, callScope));
            if (asym > 0) {
                sbChar(key, 'A');
                sbInt(key, cast(long)asym);
                continue;
            }
            if (g_nodes[a].kind == NodeKind.NK_LAMBDA) {
                sbChar(key, 'L');
                sbInt(key, cast(long)a);
                continue;
            }
        }
        int tid = isValParam ? g_ty_err : resolveTypeNode(a, callScope);
        if (tid > 0 && tid != g_ty_err) {
            sbChar(key, 'T');
            sbInt(key, cast(long)tid);
        } else {
            CtEnv env; env.nVars = 0; env.returned = false; env.depth = 0;
            CtVal cv = evalCtfeExpr(a, callScope, env);
            if (cv.kind == CtValKind.CV_STR) {
                sbChar(key, 'S');
                sbStrN(key, spAt(cv.strOff), cast(long)cv.strLen);
            } else {
                sbChar(key, 'V');
                sbInt(key, cv.ival);
            }
        }
    }
    sbStr(key, ";V:");
    for (int j = 0; j < m; j++) {
        if (j > 0) sbChar(key, ',');
        sbChar(key, 'T');
        sbInt(key, cast(long)vTypes[j]);
    }
    int argKey = spInternN(key.data, key.len);
    free(key.data);

    for (int i = 0; i < g_n_tinsts; i++) {
        if (g_tinsts[i].tmplSym == tmplSym && g_tinsts[i].argKey == argKey) {
            return g_tinsts[i].resSym;
        }
    }

    int instScope = newScope(g_syms[tmplSym].scopeId, g_syms[tmplSym].ownerSym);
    bindTemplateParams(tparams, targsStart, targsLen, callScope, instScope);

    int cloned = cloneNode(origNode);
    g_nodes[cloned].d = 0;

    // Replace `Args args` parameter with `m` concrete typed parameters `__varg_0 .. __varg_{m-1}`
    int cpks = g_nodes[cloned].kidsStart;
    int cpkl = g_nodes[cloned].kidsLen;
    KidBuf newParams;
    kbInit(newParams);
    for (int pi = 0; pi < cpkl; pi++) {
        if (pi == vParamIdx) {
            for (int j = 0; j < m; j++) {
                int np = newNode(NodeKind.NK_PARAM, g_nodes[cloned].line);
                int te = newNode(NodeKind.NK_TYPE_EXPR, g_nodes[cloned].line);
                g_nodes[te].semaType = vTypes[j];
                g_nodes[np].a = te;
                g_nodes[np].name = makeVargName(j);
                kbPush(newParams, np);
            }
        } else {
            kbPush(newParams, g_kids[cpks + pi]);
        }
    }
    kbCommit(newParams, cloned);

    if (vParamName != 0 && g_nodes[cloned].b > 0) {
        expandTupleArgInAst(g_nodes[cloned].b, vParamName, m);
    }

    if (g_n_tinsts >= g_cap_tinsts) {
        int ncap = g_cap_tinsts * 2;
        g_tinsts = cast(TmplInstEntry*)realloc(g_tinsts, cast(size_t)(ncap * TmplInstEntry.sizeof));
        g_cap_tinsts = ncap;
    }
    int idx = g_n_tinsts;
    g_n_tinsts += 1;
    g_tinsts[idx].tmplSym = tmplSym;
    g_tinsts[idx].argKey = argKey;
    g_tinsts[idx].resSym = 0;
    g_tinsts[idx].resScope = instScope;

    collectOneDecl(cloned, instScope, g_syms[tmplSym].ownerSym, g_cur_mod_sym);
    int resSym = g_nodes[cloned].semaSym;
    if (resSym == 0) resSym = scopeLookupLocal(instScope, g_syms[tmplSym].name);
    g_tinsts[idx].resSym = resSym;
    if (resSym > 0) resolveSymbolDecl(resSym);
    return resSym;
}

int instantiateTemplate(int tmplSym, int argsStart, int argsLen, int callScope) {
    tmplSym = selectTemplateOverload(tmplSym, argsStart, argsLen, callScope);
    if (tmplSym <= 0 || g_syms[tmplSym].kind != SymKind.SK_TEMPLATE) return 0;

    // Build deterministic cache key from resolved argument types/values
    int origNode0 = g_syms[tmplSym].nodeId;
    int tp0 = (origNode0 > 0) ? g_nodes[origNode0].d : 0;
    int tks0 = (tp0 > 0) ? g_nodes[tp0].kidsStart : 0;
    int tkl0 = (tp0 > 0) ? g_nodes[tp0].kidsLen : 0;
    StrBuf key;
    sbInit(key);
    sbInt(key, cast(long)tmplSym);
    for (int i = 0; i < argsLen; i++) {
        sbChar(key, ',');
        int a = g_kids[argsStart + i];
        bool isAliasParam = (i < tkl0 && (g_nodes[g_kids[tks0 + i]].flags & 1) != 0);
        bool isValParam = (i < tkl0 && (g_nodes[g_kids[tks0 + i]].flags & 8) != 0);
        if (isAliasParam) {
            int asym = unwrapAliasSym(resolveSymInExpr(a, callScope));
            if (asym > 0) {
                sbChar(key, 'A');
                sbInt(key, cast(long)asym);
                continue;
            }
            if (g_nodes[a].kind == NodeKind.NK_LAMBDA) {
                sbChar(key, 'L');
                sbInt(key, cast(long)a);
                continue;
            }
        }
        int tid = isValParam ? g_ty_err : resolveTypeNode(a, callScope);
        if (tid > 0 && tid != g_ty_err) {
            sbChar(key, 'T');
            sbInt(key, cast(long)tid);
        } else {
            CtEnv env; env.nVars = 0; env.returned = false; env.depth = 0;
            CtVal cv = evalCtfeExpr(a, callScope, env);
            if (cv.kind == CtValKind.CV_STR) {
                sbChar(key, 'S');
                sbStrN(key, spAt(cv.strOff), cast(long)cv.strLen);
            } else {
                sbChar(key, 'V');
                sbInt(key, cv.ival);
            }
        }
    }
    int argKey = spInternN(key.data, key.len);
    free(key.data);

    for (int i = 0; i < g_n_tinsts; i++) {
        if (g_tinsts[i].tmplSym == tmplSym && g_tinsts[i].argKey == argKey) {
            return g_tinsts[i].resSym;
        }
    }

    int origNode = g_syms[tmplSym].nodeId;
    int instScope = newScope(g_syms[tmplSym].scopeId, g_syms[tmplSym].ownerSym);
    bindTemplateParams(g_nodes[origNode].d, argsStart, argsLen, callScope, instScope);

    // Clone the template node, strip its template parameter list (d = 0), and collect it!
    int cloned = cloneNode(origNode);
    int resSym = 0;
    int origKind = g_nodes[origNode].kind;

    // Reserve cache slot BEFORE collecting/resolving so self-referential templates (`Vec!T` inside `Vec(T)`) hit cache!
    if (g_n_tinsts >= g_cap_tinsts) {
        int ncap = g_cap_tinsts * 2;
        g_tinsts = cast(TmplInstEntry*)realloc(g_tinsts, cast(size_t)(ncap * TmplInstEntry.sizeof));
        g_cap_tinsts = ncap;
    }
    int idx = g_n_tinsts;
    g_n_tinsts += 1;
    g_tinsts[idx].tmplSym = tmplSym;
    g_tinsts[idx].argKey = argKey;
    g_tinsts[idx].resSym = 0;
    g_tinsts[idx].resScope = instScope;

    if (origKind == NodeKind.NK_TEMPLATE) {
        // Explicit `template Foo(T) { ... }` -> instantiate members into instScope and return eponymous member if present
        collectDeclList(g_nodes[cloned].kidsStart, g_nodes[cloned].kidsLen,
                        instScope, g_syms[tmplSym].ownerSym, g_cur_mod_sym);
        int mc = g_scopes[instScope].firstSym;
        while (mc > 0) {
            if (g_syms[mc].kind == SymKind.SK_FUNC && (g_syms[mc].flags & AttrFlags.AF_EXTERN_C) != 0) {
                int modNm = (g_cur_mod_sym > 0) ? g_syms[g_cur_mod_sym].name : 0;
                g_syms[mc].mangled = makeMangledName(modNm, 0, g_syms[mc].name,
                                                     g_syms[mc].flags & ~AttrFlags.AF_EXTERN_C, 0);
            }
            resolveSymbolDecl(mc);
            mc = g_syms[mc].nextInScope;
        }
        resSym = scopeLookupLocal(instScope, g_syms[tmplSym].name);
        if (resSym == 0) {
            resSym = newSym(SymKind.SK_IMPORT_MOD, g_syms[tmplSym].name, 0, cloned);
            g_syms[resSym].ownScope = instScope;
        }
        g_tinsts[idx].resSym = resSym;
    } else {
        g_nodes[cloned].d = 0; // no longer a template!
        collectOneDecl(cloned, instScope, g_syms[tmplSym].ownerSym, g_cur_mod_sym);
        resSym = g_nodes[cloned].semaSym;
        if (resSym == 0) resSym = scopeLookupLocal(instScope, g_syms[tmplSym].name);
        g_tinsts[idx].resSym = resSym;
    }

    // Resolve newly instantiated struct/class/func signature immediately
    if (resSym > 0) resolveSymbolDecl(resSym);
    return resSym;
}

int instantiateTemplateIfti(int tmplSym, int ufcsRecv, int argsStart, int argsLen, int callScope) {
    tmplSym = unwrapAliasSym(tmplSym);
    if (tmplSym <= 0 || g_syms[tmplSym].kind != SymKind.SK_TEMPLATE) return 0;
    int tmplNode = g_syms[tmplSym].nodeId;
    if (tmplNode <= 0 || g_nodes[tmplNode].d <= 0) return 0;
    int tparams = g_nodes[tmplNode].d;
    int tks = g_nodes[tparams].kidsStart;
    int tkl = g_nodes[tparams].kidsLen;
    if (tkl <= 0) return 0;

    int effArgs = (ufcsRecv > 0) ? (argsLen + 1) : argsLen;
    int pks = g_nodes[tmplNode].kidsStart;
    int pkl = g_nodes[tmplNode].kidsLen;
    KidBuf synthArgs;
    kbInit(synthArgs);
    for (int ti = 0; ti < tkl; ti++) {
        int tp = g_kids[tks + ti];
        if ((g_nodes[tp].flags & 2) != 0) {
            if (synthArgs.data != null) free(synthArgs.data);
            return 0; // variadic tuple template `foo(T...)(T args)` not handled by simple IFTI
        }
        int tpName = g_nodes[tp].name;
        int inferred = g_ty_err;
        for (int pi = 0; pi < pkl && pi < effArgs; pi++) {
            int prm = g_kids[pks + pi];
            int ptyN = g_nodes[prm].a;
            while (ptyN > 0 && g_nodes[ptyN].kind == NodeKind.NK_TY_QUAL) ptyN = g_nodes[ptyN].a;
            if (ptyN <= 0) continue;
            int argN = (ufcsRecv > 0) ? ((pi == 0) ? ufcsRecv : g_kids[argsStart + pi - 1])
                                      : g_kids[argsStart + pi];
            int aty = resolveExprType(argN, callScope);
            if (g_nodes[ptyN].kind == NodeKind.NK_TY_IDENT && g_nodes[ptyN].name == tpName) {
                inferred = aty;
                break;
            } else if (g_nodes[ptyN].kind == NodeKind.NK_TY_SLICE) {
                int inner = g_nodes[ptyN].a;
                while (inner > 0 && g_nodes[inner].kind == NodeKind.NK_TY_QUAL) inner = g_nodes[inner].a;
                if (inner > 0 && g_nodes[inner].kind == NodeKind.NK_TY_IDENT && g_nodes[inner].name == tpName &&
                    aty > 0 && (g_types[aty].kind == TypeKind.TY_SLICE || g_types[aty].kind == TypeKind.TY_SARRAY)) {
                    inferred = g_types[aty].elem;
                    break;
                }
            } else if (g_nodes[ptyN].kind == NodeKind.NK_TY_PTR) {
                int inner = g_nodes[ptyN].a;
                while (inner > 0 && g_nodes[inner].kind == NodeKind.NK_TY_QUAL) inner = g_nodes[inner].a;
                if (inner > 0 && g_nodes[inner].kind == NodeKind.NK_TY_IDENT && g_nodes[inner].name == tpName &&
                    aty > 0 && g_types[aty].kind == TypeKind.TY_PTR) {
                    inferred = g_types[aty].elem;
                    break;
                }
                if (inner > 0 && g_nodes[inner].kind == NodeKind.NK_TMPL_INST &&
                    aty > 0 && g_types[aty].kind == TypeKind.TY_PTR && g_types[aty].elem > 0) {
                    int esym = g_types[g_types[aty].elem].sym;
                    if (esym > 0 && g_syms[esym].scopeId > 0) {
                        int bnd = scopeLookupLocal(g_syms[esym].scopeId, tpName);
                        if (bnd > 0 && g_syms[bnd].typeId > 0) {
                            inferred = g_syms[bnd].typeId;
                            break;
                        }
                    }
                }
            } else if (g_nodes[ptyN].kind == NodeKind.NK_TMPL_INST && aty > 0) {
                int esym = g_types[aty].sym;
                if (esym > 0 && g_syms[esym].scopeId > 0) {
                    int bnd = scopeLookupLocal(g_syms[esym].scopeId, tpName);
                    if (bnd > 0 && g_syms[bnd].typeId > 0) {
                        inferred = g_syms[bnd].typeId;
                        break;
                    }
                }
            }
        }
        int te = newNode(NodeKind.NK_TYPE_EXPR, g_nodes[tp].line);
        g_nodes[te].semaType = (inferred > 0 && inferred != g_ty_err) ? inferred : g_ty_void;
        kbPush(synthArgs, te);
    }
    int wrap = newNode(NodeKind.NK_TMPL_INST, g_nodes[tmplNode].line);
    kbCommit(synthArgs, wrap);
    return instantiateTemplate(tmplSym, g_nodes[wrap].kidsStart, g_nodes[wrap].kidsLen, callScope);
}

// =========================================================================
// Type Resolution
// =========================================================================

int resolvePrimType(int tokKind) {
    switch (tokKind) {
        case TK_VOID:     return g_ty_void;
        case TK_BOOL:     return g_ty_bool;
        case TK_BYTE:     return g_ty_i8;
        case TK_UBYTE:    return g_ty_u8;
        case TK_CHAR_KW:  return g_ty_char;
        case TK_SHORT:    return g_ty_i16;
        case TK_USHORT:   return g_ty_u16;
        case TK_WCHAR:    return g_ty_wchar;
        case TK_INT_KW:   return g_ty_i32;
        case TK_UINT:     return g_ty_u32;
        case TK_DCHAR:    return g_ty_dchar;
        case TK_LONG:     return g_ty_i64;
        case TK_ULONG:    return g_ty_u64;
        case TK_FLOAT_KW: return g_ty_f32;
        case TK_DOUBLE, TK_REAL: return g_ty_f64;
        default:          return g_ty_err;
    }
}

int lookupMemberSym(int typeId, int name, int scopeId) {
    if (typeId <= 0 || name == 0) return 0;
    int k = g_types[typeId].kind;
    if (k == TypeKind.TY_PTR) {
        int elem = g_types[typeId].elem;
        if (elem > 0 && (g_types[elem].kind == TypeKind.TY_STRUCT || g_types[elem].kind == TypeKind.TY_CLASS)) {
            return lookupMemberSym(elem, name, scopeId);
        }
        return 0;
    }
    if (k == TypeKind.TY_CLASS && g_types[typeId].sym > 0) {
        return lookupInClassChain(g_types[typeId].sym, name);
    }
    if ((k == TypeKind.TY_STRUCT || k == TypeKind.TY_ENUM) && g_types[typeId].sym > 0) {
        int s = g_types[typeId].sym;
        int sc = g_syms[s].ownScope;
        int f = scopeLookupLocal(sc, name);
        if (f > 0) return f;
        // Check public imports inside struct (e.g. `struct ASTCodegen { public import dmd.expression; }`)
        for (int i = 0; i < g_scopes[sc].impLen; i++) {
            f = scopeLookupLocal(g_scopes[sc].imports[i], name);
            if (f > 0) return f;
        }
        // Check `alias X this;` forwarding (e.g. SmallBuffer!T `alias extent this;`)
        if (k == TypeKind.TY_STRUCT && g_syms[s].aliasThis != 0 && g_syms[s].aliasThis != name) {
            int atSym = unwrapAliasSym(scopeLookupLocal(sc, g_syms[s].aliasThis));
            if (atSym > 0) {
                if (g_syms[atSym].state < 2) resolveSymbolDecl(atSym);
                int atTy = g_syms[atSym].typeId;
                if (g_syms[atSym].kind == SymKind.SK_FUNC && atTy > 0) atTy = g_types[atTy].elem;
                if (atTy > 0 && atTy != typeId) {
                    return lookupMemberSym(atTy, name, scopeId);
                }
            }
        }
        // Check `alias X this;`
        if (g_syms[s].aliasThis != 0) {
            int atSym = scopeLookupLocal(sc, g_syms[s].aliasThis);
            if (atSym > 0 && g_syms[atSym].typeId > 0) {
                return lookupMemberSym(g_syms[atSym].typeId, name, scopeId);
            }
        }
    }
    return 0;
}

int resolveSymInExpr(int nodeId, int scopeId) {
    if (nodeId <= 0) return 0;
    int k = g_nodes[nodeId].kind;
    if (k == NodeKind.NK_TYPE_EXPR) return resolveSymInExpr(g_nodes[nodeId].a, scopeId);
    if (k == NodeKind.NK_IDENT_EXPR || k == NodeKind.NK_TY_IDENT) {
        int name = g_nodes[nodeId].name;
        int sym = (g_nodes[nodeId].flags == 1) ? scopeLookupModule(scopeId, name) : scopeLookup(scopeId, name);
        return sym;
    }
    if (k == NodeKind.NK_DOT) {
        int lhsSym = resolveSymInExpr(g_nodes[nodeId].a, scopeId);
        lhsSym = unwrapAliasSym(lhsSym);
        int mem = g_nodes[nodeId].name;
        if (lhsSym > 0) {
            int lk = g_syms[lhsSym].kind;
            if (lk == SymKind.SK_MODULE || lk == SymKind.SK_IMPORT_MOD) {
                int sc = g_syms[lhsSym].ownScope;
                if (sc > 0) {
                    int f = scopeLookupLocal(sc, mem);
                    if (f > 0) return f;
                    for (int i = 0; i < g_scopes[sc].impLen; i++) {
                        f = scopeLookupLocal(g_scopes[sc].imports[i], mem);
                        if (f > 0) return f;
                    }
                }
            }
            if (lk == SymKind.SK_STRUCT || lk == SymKind.SK_UNION ||
                lk == SymKind.SK_CLASS || lk == SymKind.SK_INTERFACE || lk == SymKind.SK_ENUM) {
                return lookupMemberSym(g_syms[lhsSym].typeId, mem, scopeId);
            }
            if (g_syms[lhsSym].typeId > 0) {
                return lookupMemberSym(g_syms[lhsSym].typeId, mem, scopeId);
            }
        }
        return 0;
    }
    if (k == NodeKind.NK_TMPL_INST) {
        int tmplSym = resolveSymInExpr(g_nodes[nodeId].a, scopeId);
        // If inner instantiated struct/class shadows its own template name (e.g. Vec!T inside Vec(T)),
        // walk up to parent scope to find the SK_TEMPLATE!
        if (tmplSym > 0 && g_syms[unwrapAliasSym(tmplSym)].kind != SymKind.SK_TEMPLATE &&
            (g_nodes[g_nodes[nodeId].a].kind == NodeKind.NK_IDENT_EXPR ||
             g_nodes[g_nodes[nodeId].a].kind == NodeKind.NK_TY_IDENT)) {
            int sc = g_scopes[scopeId].parent;
            while (sc > 0) {
                int cand = scopeLookup(sc, g_nodes[g_nodes[nodeId].a].name);
                if (cand > 0 && g_syms[unwrapAliasSym(cand)].kind == SymKind.SK_TEMPLATE) {
                    tmplSym = cand;
                    break;
                }
                sc = g_scopes[sc].parent;
            }
        }
        return instantiateTemplate(tmplSym, g_nodes[nodeId].kidsStart, g_nodes[nodeId].kidsLen, scopeId);
    }
    return 0;
}

int resolveTypeNode(int nodeId, int scopeId) {
    if (nodeId <= 0) return g_ty_err;
    int k = g_nodes[nodeId].kind;
    if (k == NodeKind.NK_TYPE_EXPR) {
        if (g_nodes[nodeId].semaType > 0) return g_nodes[nodeId].semaType;
        return resolveTypeNode(g_nodes[nodeId].a, scopeId);
    }
    if (k == NodeKind.NK_TY_PRIM) return resolvePrimType(g_nodes[nodeId].op);
    if (k == NodeKind.NK_TY_QUAL) {
        int inner = resolveTypeNode(g_nodes[nodeId].a, scopeId);
        return inner;
    }
    if (k == NodeKind.NK_TY_PTR) {
        int inner = resolveTypeNode(g_nodes[nodeId].a, scopeId);
        return makePtrType(inner > 0 ? inner : g_ty_void);
    }
    if (k == NodeKind.NK_TY_SLICE) {
        int inner = resolveTypeNode(g_nodes[nodeId].a, scopeId);
        return makeSliceType(inner > 0 ? inner : g_ty_u8);
    }
    if (k == NodeKind.NK_TY_SARRAY) {
        int elem = resolveTypeNode(g_nodes[nodeId].a, scopeId);
        // Check if dim is actually a type (e.g., `int[string]` parsed as SARRAY when key was ident!)
        int dimNode = g_nodes[nodeId].b;
        int dimSym = resolveSymInExpr(dimNode, scopeId);
        dimSym = unwrapAliasSym(dimSym);
        if (dimSym > 0 && (g_syms[dimSym].kind == SymKind.SK_STRUCT ||
                           g_syms[dimSym].kind == SymKind.SK_CLASS ||
                           g_syms[dimSym].kind == SymKind.SK_ENUM ||
                           (g_syms[dimSym].kind == SymKind.SK_ALIAS && g_syms[dimSym].typeId > 0))) {
            int keyTy = g_syms[dimSym].typeId;
            return makeAArrayType(elem, keyTy);
        }
        CtEnv env; env.nVars = 0; env.returned = false; env.depth = 0;
        CtVal dv = evalCtfeExpr(dimNode, scopeId, env);
        return makeSArrayType(elem > 0 ? elem : g_ty_u8, dv.ival > 0 ? dv.ival : 1);
    }
    if (k == NodeKind.NK_TY_AARRAY) {
        int valTy = resolveTypeNode(g_nodes[nodeId].a, scopeId);
        int keyTy = resolveTypeNode(g_nodes[nodeId].b, scopeId);
        return makeAArrayType(valTy, keyTy);
    }
    if (k == NodeKind.NK_TY_FUNC || k == NodeKind.NK_TY_DELEGATE) {
        int retTy = resolveTypeNode(g_nodes[nodeId].a, scopeId);
        int tk = (k == NodeKind.NK_TY_FUNC) ? TypeKind.TY_FUNC : TypeKind.TY_DELEGATE;
        long sz = (k == NodeKind.NK_TY_FUNC) ? cast(long)g_ptr_size : cast(long)(g_ptr_size * 2);
        int plen = g_nodes[nodeId].kidsLen;
        if (plen > 64) plen = 64;
        int[64] ptys;
        int[64] pfls;
        for (int i = 0; i < plen; i++) {
            int prm = g_kids[g_nodes[nodeId].kidsStart + i];
            int pty = resolveTypeNode(g_nodes[prm].a, scopeId);
            ptys[i] = (pty > 0 && pty != g_ty_err) ? pty : g_ty_i64;
            pfls[i] = g_nodes[prm].flags;
        }
        int ft = newType(tk, sz, g_ptr_size);
        g_types[ft].elem = retTy > 0 ? retTy : g_ty_void;
        g_types[ft].pStart = g_n_type_params;
        g_types[ft].pLen = plen;
        for (int i = 0; i < plen; i++) {
            addTypeParam(ptys[i], pfls[i]);
        }
        return ft;
    }
    if (k == NodeKind.NK_TY_TYPEOF) {
        if (g_nodes[nodeId].flags == 1) {
            // typeof(return): walk up to enclosing function scope and return its return type
            int sc = scopeId;
            int guard = 0;
            while (sc > 0 && guard < 64) {
                guard += 1;
                if (g_scopes[sc].isFuncScope && g_scopes[sc].ownerSym > 0) {
                    int ft = g_syms[g_scopes[sc].ownerSym].typeId;
                    if (ft > 0 && g_types[ft].elem > 0) return g_types[ft].elem;
                    break;
                }
                sc = g_scopes[sc].parent;
            }
            return g_ty_i64;
        }
        return resolveExprType(g_nodes[nodeId].a, scopeId);
    }
    if (k == NodeKind.NK_TY_VECTOR) {
        return resolveTypeNode(g_nodes[nodeId].a, scopeId);
    }
    if (k == NodeKind.NK_TY_AUTO) {
        return g_ty_err;
    }
    if (k == NodeKind.NK_TY_IDENT || k == NodeKind.NK_IDENT_EXPR ||
        k == NodeKind.NK_DOT || k == NodeKind.NK_TMPL_INST) {
        int sym = resolveSymInExpr(nodeId, scopeId);
        if (sym <= 0) return g_ty_err;
        if (g_syms[sym].kind == SymKind.SK_ALIAS) {
            if (g_syms[sym].typeId > 0) return g_syms[sym].typeId;
            if (g_syms[sym].state == 0) resolveSymbolDecl(sym);
            if (g_syms[sym].typeId > 0) return g_syms[sym].typeId;
            sym = unwrapAliasSym(sym);
            if (sym > 0 && g_syms[sym].typeId == 0 && g_syms[sym].state == 0) resolveSymbolDecl(sym);
        }
        if (sym > 0 && g_syms[sym].typeId > 0) return g_syms[sym].typeId;
        return g_ty_err;
    }
    return g_ty_err;
}

// =========================================================================
// Pass 2: Resolve Declaration Signatures, Aliases, Bases, Layouts
// =========================================================================

void resolveSymbolDecl(int symId) {
    if (symId <= 0 || g_syms[symId].state >= 2) return;
    int sk = g_syms[symId].kind;
    int nodeId = g_syms[symId].nodeId;
    int sc = g_syms[symId].scopeId;

    if (sk == SymKind.SK_ALIAS) {
        if (g_syms[symId].state == 1) return;
        g_syms[symId].state = 1;
        if (nodeId > 0 && g_nodes[nodeId].kind == NodeKind.NK_ALIAS) {
            if (g_nodes[nodeId].a > 0) {
                int tsym = resolveSymInExpr(g_nodes[nodeId].a, sc);
                if (tsym > 0) g_syms[symId].targetSym = tsym;
                int tid = resolveTypeNode(g_nodes[nodeId].a, sc);
                if (tid > 0 && tid != g_ty_err) g_syms[symId].typeId = tid;
            } else if (g_nodes[nodeId].b > 0) {
                int tsym = resolveSymInExpr(g_nodes[nodeId].b, sc);
                if (tsym > 0) {
                    if (g_syms[tsym].state == 0) resolveSymbolDecl(tsym);
                    g_syms[symId].targetSym = tsym;
                    g_syms[symId].typeId = g_syms[tsym].typeId;
                }
            }
        } else if (nodeId > 0 && g_nodes[nodeId].kind == NodeKind.NK_IMPORT_BIND &&
                   g_syms[symId].targetSym == 0 && g_syms[symId].ownerSym > 0 &&
                   g_syms[g_syms[symId].ownerSym].ownScope > 0) {
            int t = scopeLookupLocal(g_syms[g_syms[symId].ownerSym].ownScope, g_nodes[nodeId].name);
            if (t <= 0) t = scopeLookup(g_syms[g_syms[symId].ownerSym].ownScope, g_nodes[nodeId].name);
            if (t > 0 && t != symId) {
                if (g_syms[t].state == 0) resolveSymbolDecl(t);
                g_syms[symId].targetSym = t;
                g_syms[symId].typeId = g_syms[t].typeId;
            }
        }
        g_syms[symId].state = 2;
        return;
    }

    if (sk == SymKind.SK_ENUM_MEM) {
        if (g_syms[symId].state == 1) return;
        g_syms[symId].state = 1;
        if (nodeId > 0 && g_nodes[nodeId].kind == NodeKind.NK_VAR && g_nodes[nodeId].b > 0) {
            CtEnv env; env.nVars = 0; env.returned = false; env.depth = 0;
            CtVal cv = evalCtfeExpr(g_nodes[nodeId].b, sc, env);
            if (cv.kind == CtValKind.CV_STR) {
                g_syms[symId].cstrOff = cv.strOff;
                g_syms[symId].cstrLen = cv.strLen;
                g_syms[symId].typeId = g_ty_string;
                g_syms[symId].flags &= ~0x40000000;
            } else if (cv.kind == CtValKind.CV_INT || cv.kind == CtValKind.CV_BOOL) {
                g_syms[symId].cval = cv.uval;
                if (g_syms[symId].typeId == 0 || g_syms[symId].typeId == g_ty_err) {
                    g_syms[symId].typeId = (cv.kind == CtValKind.CV_BOOL) ? g_ty_bool : g_ty_i64;
                }
                g_syms[symId].flags &= ~0x40000000;
            }
        }
        if (nodeId > 0 && g_nodes[nodeId].kind == NodeKind.NK_VAR) {
            int declTy = (g_nodes[nodeId].a > 0) ? resolveTypeNode(g_nodes[nodeId].a, sc)
                                                 : (g_nodes[nodeId].b > 0 ? resolveExprType(g_nodes[nodeId].b, sc) : g_ty_err);
            if (declTy > 0 && declTy != g_ty_err) {
                if (g_nodes[nodeId].a > 0 && g_nodes[nodeId].b > 0 && sc > 0 && g_scopes[sc].isModuleScope &&
                    isAggValueType(declTy) && declTy != g_ty_string) {
                    int modSym = g_scopes[sc].ownerSym;
                    int modNm = (modSym > 0) ? g_syms[modSym].name : 0;
                    g_syms[symId].kind = SymKind.SK_VAR;
                    g_syms[symId].typeId = declTy;
                    g_syms[symId].flags &= ~0x40000000;
                    if (g_syms[symId].mangled == 0) {
                        g_syms[symId].mangled = makeMangledName(modNm, 0, g_syms[symId].name, g_syms[symId].flags, 0);
                    }
                    enqueueEmitGlobal(symId);
                    g_syms[symId].state = 2;
                    return;
                }
                if (isIntType(declTy)) {
                    g_syms[symId].typeId = declTy;
                    int sz = cast(int)g_types[unwrapEnumType(declTy)].size;
                    if (sz == 1) g_syms[symId].cval = g_syms[symId].cval & 0xFFuL;
                    else if (sz == 2) g_syms[symId].cval = g_syms[symId].cval & 0xFFFFuL;
                    else if (sz == 4) g_syms[symId].cval = g_syms[symId].cval & 0xFFFFFFFFuL;
                }
            }
        }
        if ((g_syms[symId].flags & 0x40000000) != 0 && nodeId > 0 && g_nodes[nodeId].b > 0) {
            CtEnv env; env.nVars = 0; env.returned = false; env.depth = 0;
            CtVal cv = evalCtfeExpr(g_nodes[nodeId].b, sc, env);
            if (cv.kind == CtValKind.CV_STR) {
                g_syms[symId].cstrOff = cv.strOff;
                g_syms[symId].cstrLen = cv.strLen;
                g_syms[symId].typeId = g_ty_string;
                g_syms[symId].flags &= ~0x40000000;
            } else if (cv.kind == CtValKind.CV_INT || cv.kind == CtValKind.CV_BOOL) {
                g_syms[symId].cval = cv.uval;
                g_syms[symId].typeId = (cv.kind == CtValKind.CV_BOOL) ? g_ty_bool : g_ty_i64;
                g_syms[symId].flags &= ~0x40000000;
            } else {
                int ty = (g_nodes[nodeId].a > 0) ? resolveTypeNode(g_nodes[nodeId].a, sc) : g_ty_err;
                if (ty <= 0 || ty == g_ty_err) ty = resolveExprType(g_nodes[nodeId].b, sc);
                if (ty > 0 && ty != g_ty_err) g_syms[symId].typeId = ty;
            }
        }
        g_syms[symId].state = 2;
        return;
    }

    if (sk == SymKind.SK_ENUM) {
        if (g_syms[symId].state == 1) return;
        g_syms[symId].state = 1;
        if (nodeId > 0 && g_nodes[nodeId].a > 0) {
            int bt = resolveTypeNode(g_nodes[nodeId].a, sc);
            if (bt > 0 && bt != g_ty_err) {
                int et = g_syms[symId].typeId;
                g_types[et].elem = bt;
                g_types[et].size = g_types[bt].size;
                g_types[et].alignBytes = g_types[bt].alignBytes;
            }
        }
        // Re-evaluate enum member initializers now that all imports & other enums are collected!
        int ownSc = g_syms[symId].ownScope;
        if (ownSc > 0) {
            long nextVal = 0;
            int mc = g_scopes[ownSc].firstSym;
            while (mc > 0) {
                if (g_syms[mc].kind == SymKind.SK_ENUM_MEM) {
                    int mn = g_syms[mc].nodeId;
                    if (mn > 0 && g_nodes[mn].b > 0) {
                        CtEnv env; env.nVars = 0; env.returned = false; env.depth = 0;
                        CtVal cv = evalCtfeExpr(g_nodes[mn].b, ownSc, env);
                        if (cv.kind == CtValKind.CV_STR) {
                            g_syms[mc].cstrOff = cv.strOff;
                            g_syms[mc].cstrLen = cv.strLen;
                            g_syms[mc].typeId = g_ty_string;
                        } else {
                            g_syms[mc].cval = cv.uval;
                            nextVal = cv.ival + 1;
                        }
                    } else {
                        g_syms[mc].cval = cast(ulong)nextVal;
                        nextVal += 1;
                    }
                    g_syms[mc].state = 2;
                }
                mc = g_syms[mc].nextInScope;
            }
        }
        g_syms[symId].state = 2;
        return;
    }

    if (sk == SymKind.SK_VAR || sk == SymKind.SK_FIELD) {
        if (g_syms[symId].state == 1) return;
        g_syms[symId].state = 1;
        if (sk == SymKind.SK_FIELD && g_syms[symId].name == 0 && g_syms[symId].targetSym > 0) {
            resolveSymbolDecl(g_syms[symId].targetSym);
            g_syms[symId].typeId = g_syms[g_syms[symId].targetSym].typeId;
            g_syms[symId].state = 2;
            return;
        }
        if (sk == SymKind.SK_FIELD && (g_syms[symId].flags & 0x20000000) != 0 && g_syms[symId].targetSym > 0) {
            resolveSymbolDecl(g_syms[symId].targetSym);
            g_syms[symId].typeId = g_syms[g_syms[symId].targetSym].typeId;
            g_syms[symId].state = 2;
            return;
        }
        if (nodeId > 0) {
            int ty = g_ty_i64;
            if (g_nodes[nodeId].a > 0 && g_nodes[nodeId].kind == NodeKind.NK_VAR) {
                ty = resolveTypeNode(g_nodes[nodeId].a, sc);
            }
            if ((ty <= 0 || ty == g_ty_err) && g_nodes[nodeId].b > 0) {
                ty = resolveExprType(g_nodes[nodeId].b, sc);
            }
            if (ty <= 0 || ty == g_ty_err) ty = g_ty_i64;
            g_syms[symId].typeId = ty;
        }
        g_syms[symId].state = 2;
        return;
    }

    if (sk == SymKind.SK_FUNC) {
        if (g_syms[symId].state == 1) return;
        g_syms[symId].state = 1;
        if (nodeId <= 0) { g_syms[symId].state = 2; return; }
        int retTy = g_ty_void;
        if (g_nodes[nodeId].kind == NodeKind.NK_FUNC && g_nodes[nodeId].a > 0) {
            retTy = resolveTypeNode(g_nodes[nodeId].a, sc);
            if (retTy <= 0 || retTy == g_ty_err) retTy = g_ty_void;
        }
        int plen = g_nodes[nodeId].kidsLen;
        if (plen > 64) plen = 64;
        int[64] ptys;
        int[64] pfls;
        for (int i = 0; i < plen; i++) {
            int prm = g_kids[g_nodes[nodeId].kidsStart + i];
            int pty = resolveTypeNode(g_nodes[prm].a, sc);
            if (pty <= 0 || pty == g_ty_err || pty == g_ty_void) pty = g_ty_i64;
            if ((g_nodes[prm].flags & AttrFlags.AF_LAZY) != 0) {
                int lret = (g_nodes[prm].a > 0) ? resolveTypeNode(g_nodes[prm].a, sc) : pty;
                int dt = newType(TypeKind.TY_DELEGATE, 16, 8);
                g_types[dt].elem = (lret > 0 && lret != g_ty_err) ? lret : g_ty_void;
                pty = dt;
            }
            g_nodes[prm].semaType = pty;
            ptys[i] = pty;
            pfls[i] = g_nodes[prm].flags;
        }
        int ft = newType(TypeKind.TY_FUNC, cast(long)g_ptr_size, g_ptr_size);
        g_types[ft].elem = retTy;
        if ((g_syms[symId].flags & AttrFlags.AF_EXTERN_C) != 0) g_types[ft].flags |= 8;
        if ((g_syms[symId].flags & AttrFlags.AF_VARIADIC) != 0) g_types[ft].flags |= 16;
        if ((g_syms[symId].flags & AttrFlags.AF_REF) != 0)      g_types[ft].flags |= 32;
        g_types[ft].pStart = g_n_type_params;
        g_types[ft].pLen = plen;
        for (int i = 0; i < plen; i++) {
            addTypeParam(ptys[i], pfls[i]);
        }
        g_syms[symId].typeId = ft;
        // Infer return type for `auto` functions (`a == 0` or `a == NK_TY_AUTO`)
        if (g_nodes[nodeId].kind == NodeKind.NK_FUNC &&
            (g_nodes[nodeId].a == 0 || g_nodes[g_nodes[nodeId].a].kind == NodeKind.NK_TY_AUTO) &&
            g_nodes[nodeId].b > 0) {
            int infSc = newScope(sc, symId);
            for (int i = 0; i < plen; i++) {
                int prm = g_kids[g_nodes[nodeId].kidsStart + i];
                if (g_nodes[prm].name != 0) {
                    int ps = newSym(SymKind.SK_PARAM, g_nodes[prm].name, infSc, prm);
                    g_syms[ps].typeId = ptys[i];
                    g_syms[ps].state = 2;
                }
            }
            int infRet = inferLambdaRetTypeSema(g_nodes[nodeId].b, infSc, 0);
            if (infRet > 0 && infRet != g_ty_err) {
                g_types[ft].elem = infRet;
            }
        }
        g_syms[symId].state = 2;
        return;
    }

    if (sk == SymKind.SK_STRUCT || sk == SymKind.SK_UNION) {
        if (g_syms[symId].state == 1) return;
        g_syms[symId].state = 1;
        int ownSc = g_syms[symId].ownScope;
        int cur = g_scopes[ownSc].firstSym;
        while (cur > 0) {
            int ov = cur;
            while (ov > 0) {
                resolveSymbolDecl(ov);
                ov = g_syms[ov].nextOverload;
            }
            cur = g_syms[cur].nextInScope;
        }
        g_syms[symId].layoutState = 0;
        layoutStructOrUnion(symId);
        g_syms[symId].state = 2;
        return;
    }

    if (sk == SymKind.SK_CLASS || sk == SymKind.SK_INTERFACE) {
        if (g_syms[symId].state == 1) return;
        g_syms[symId].state = 1;
        // Resolve base class first
        if (nodeId > 0 && g_nodes[nodeId].a > 0) {
            int bases = g_nodes[nodeId].a;
            if (g_nodes[bases].kidsLen > 0) {
                int bty = resolveTypeNode(g_kids[g_nodes[bases].kidsStart], sc);
                if (bty > 0 && g_types[bty].kind == TypeKind.TY_CLASS && g_types[bty].sym > 0) {
                    int bk = g_syms[g_types[bty].sym].kind;
                    if (bk == SymKind.SK_CLASS || bk == SymKind.SK_INTERFACE) {
                        g_syms[symId].baseSym = g_types[bty].sym;
                    }
                }
            }
        }
        // Default base class is `Object` for extern(D) classes (not Object itself)
        if (sk == SymKind.SK_CLASS && g_syms[symId].baseSym == 0 &&
            !spEqStr(g_syms[symId].name, "Object") &&
            (g_syms[symId].flags & AttrFlags.AF_EXTERN_CPP) == 0 &&
            g_object_mod_sym > 0) {
            int objSym = scopeLookupLocal(g_syms[g_object_mod_sym].ownScope, spIntern("Object"));
            if (objSym > 0 && objSym != symId) g_syms[symId].baseSym = objSym;
        }
        if (g_syms[symId].baseSym > 0 && g_syms[g_syms[symId].baseSym].state < 2) {
            resolveSymbolDecl(g_syms[symId].baseSym);
        }
        int ownSc = g_syms[symId].ownScope;
        int cur = g_scopes[ownSc].firstSym;
        while (cur > 0) {
            int ov = cur;
            while (ov > 0) {
                resolveSymbolDecl(ov);
                ov = g_syms[ov].nextOverload;
            }
            cur = g_syms[cur].nextInScope;
        }
        g_syms[symId].layoutState = 0;
        layoutClassAndVtable(symId);
        g_syms[symId].state = 2;
        return;
    }
}

void resolveNewlyLoadedModules() {
    bool anyNew = false;
    int firstNewMod = -1;
    for (int i = 0; i < g_n_mods; i++) {
        int ms = g_mod_syms[i];
        if (g_syms[ms].state < 2) {
            anyNew = true;
            if (firstNewMod < 0) firstNewMod = i;
        }
    }
    if (!anyNew) return;
    int savedSymStart = g_n_syms;
    // Collect any uncollected modules
    for (int i = 0; i < g_n_mods; i++) {
        int ms = g_mod_syms[i];
        if (g_syms[ms].state == 0) {
            g_cur_mod_sym = ms;
            g_syms[ms].state = 1;
            int mn = g_syms[ms].nodeId;
            collectDeclList(g_nodes[mn].kidsStart, g_nodes[mn].kidsLen,
                            g_syms[ms].ownScope, ms, ms);
        }
    }
    // Resolve enums & aliases first in newly loaded modules so enum base types (`enum Class : ubyte`) are known
    for (int i = 0; i < g_n_mods; i++) {
        int ms = g_mod_syms[i];
        if (g_syms[ms].state >= 2) continue;
        g_cur_mod_sym = ms;
        int sc = g_syms[ms].ownScope;
        int cur = g_scopes[sc].firstSym;
        while (cur > 0) {
            int sk = g_syms[cur].kind;
            if (sk == SymKind.SK_ENUM || sk == SymKind.SK_ENUM_MEM || sk == SymKind.SK_ALIAS) {
                resolveSymbolDecl(cur);
            }
            cur = g_syms[cur].nextInScope;
        }
    }
    // Resolve all symbols in newly loaded modules
    for (int i = 0; i < g_n_mods; i++) {
        int ms = g_mod_syms[i];
        if (g_syms[ms].state >= 2) continue;
        g_syms[ms].state = 2;
        g_cur_mod_sym = ms;
        int sc = g_syms[ms].ownScope;
        int cur = g_scopes[sc].firstSym;
        while (cur > 0) {
            int ov = cur;
            while (ov > 0) {
                resolveSymbolDecl(ov);
                ov = g_syms[ov].nextOverload;
            }
            cur = g_syms[cur].nextInScope;
        }
    }
    // Re-layout newly loaded structs, static arrays, and classes
    for (int pass = 0; pass < 2; pass++) {
        for (int i = firstNewMod; i < g_n_mods; i++) {
            int sc = g_syms[g_mod_syms[i]].ownScope;
            int cur = g_scopes[sc].firstSym;
            while (cur > 0) {
                if (g_syms[cur].kind == SymKind.SK_STRUCT || g_syms[cur].kind == SymKind.SK_UNION) {
                    g_syms[cur].layoutState = 0;
                    layoutStructOrUnion(cur);
                }
                cur = g_syms[cur].nextInScope;
            }
        }
        for (int t = 1; t < g_n_types; t++) {
            if (g_types[t].kind == TypeKind.TY_SARRAY) {
                int et = g_types[t].elem;
                if (et > 0 && g_types[et].size > 0) {
                    g_types[t].size = g_types[et].size * g_types[t].arrLen;
                    g_types[t].alignBytes = g_types[et].alignBytes;
                }
            }
        }
    }
    for (int i = firstNewMod; i < g_n_mods; i++) {
        int sc = g_syms[g_mod_syms[i]].ownScope;
        int cur = g_scopes[sc].firstSym;
        while (cur > 0) {
            if (g_syms[cur].kind == SymKind.SK_CLASS || g_syms[cur].kind == SymKind.SK_INTERFACE) {
                g_syms[cur].layoutState = 0;
                layoutClassAndVtable(cur);
            }
            cur = g_syms[cur].nextInScope;
        }
    }
}

void resolveAllModules() {
    // Pass 1: Collect declarations for all loaded modules (may load imported modules on the fly!)
    for (int i = 0; i < g_n_mods; i++) {
        int ms = g_mod_syms[i];
        if (g_syms[ms].state == 0) {
            g_cur_mod_sym = ms;
            g_syms[ms].state = 1;
            int mn = g_syms[ms].nodeId;
            collectDeclList(g_nodes[mn].kidsStart, g_nodes[mn].kidsLen,
                            g_syms[ms].ownScope, ms, ms);
        }
    }
    // Pass 1b: Re-evaluate deferred string mixins whose CTFE helpers were declared later in the module (e.g. dmd/id.d)
    for (int di = 0; di < g_n_def_mixins; di++) {
        int nodeId = g_def_mixins[di].nodeId;
        int sc = g_def_mixins[di].scopeId;
        int ow = g_def_mixins[di].ownerSym;
        int ms = g_def_mixins[di].modSym;
        int mxExpr = g_nodes[nodeId].a;
        int inner = (mxExpr > 0 && g_nodes[mxExpr].kind == NodeKind.NK_MIXIN_EXPR) ? g_nodes[mxExpr].a : mxExpr;
        CtEnv env; env.nVars = 0; env.returned = false; env.depth = 0;
        CtVal mv = evalCtfeExpr(inner, sc, env);
        if (mv.kind == CtValKind.CV_STR && mv.strLen > 0) {
            int parsed = parseMixinDeclsFromStr(spAt(mv.strOff), cast(long)mv.strLen, g_nodes[nodeId].flags);
            if (parsed > 0) collectOneDecl(parsed, sc, ow, ms);
        }
    }
    // Pass 2: Resolve aliases, types, signatures, and layouts across all loaded modules
    for (int i = 0; i < g_n_mods; i++) {
        int ms = g_mod_syms[i];
        g_syms[ms].state = 2;
        g_cur_mod_sym = ms;
        int sc = g_syms[ms].ownScope;
        int cur = g_scopes[sc].firstSym;
        while (cur > 0) {
            int ov = cur;
            while (ov > 0) {
                resolveSymbolDecl(ov);
                ov = g_syms[ov].nextOverload;
            }
            cur = g_syms[cur].nextInScope;
        }
    }
    // Pass 3: Re-resolve any template-instantiated aggregates and recompute all
    // struct/union/static-array/class layouts now that every field type is known!
    for (int s = 1; s < g_n_syms; s++) {
        int sk = g_syms[s].kind;
        if ((sk == SymKind.SK_STRUCT || sk == SymKind.SK_UNION ||
             sk == SymKind.SK_CLASS || sk == SymKind.SK_INTERFACE) && g_syms[s].state < 2) {
            resolveSymbolDecl(s);
        }
    }
    for (int pass = 0; pass < 2; pass++) {
        for (int s = 1; s < g_n_syms; s++) {
            if (g_syms[s].kind == SymKind.SK_STRUCT || g_syms[s].kind == SymKind.SK_UNION) {
                g_syms[s].layoutState = 0;
            }
        }
        for (int s = 1; s < g_n_syms; s++) {
            if (g_syms[s].kind == SymKind.SK_STRUCT || g_syms[s].kind == SymKind.SK_UNION) {
                layoutStructOrUnion(s);
            }
        }
        for (int t = 1; t < g_n_types; t++) {
            if (g_types[t].kind == TypeKind.TY_SARRAY) {
                int et = g_types[t].elem;
                if (et > 0 && g_types[et].size > 0) {
                    g_types[t].size = g_types[et].size * g_types[t].arrLen;
                    g_types[t].alignBytes = g_types[et].alignBytes;
                }
            }
        }
    }
    for (int s = 1; s < g_n_syms; s++) {
        if (g_syms[s].kind == SymKind.SK_CLASS || g_syms[s].kind == SymKind.SK_INTERFACE) {
            g_syms[s].layoutState = 0;
        }
    }
    for (int s = 1; s < g_n_syms; s++) {
        if (g_syms[s].kind == SymKind.SK_CLASS || g_syms[s].kind == SymKind.SK_INTERFACE) {
            layoutClassAndVtable(s);
        }
    }
    // Pass 3b: Re-infer return types for `auto` / omitted-type functions now that all aggregate fields are resolved
    for (int s = 1; s < g_n_syms; s++) {
        if (g_syms[s].kind != SymKind.SK_FUNC) continue;
        int fnNode = g_syms[s].nodeId;
        if (fnNode <= 0 || g_nodes[fnNode].kind != NodeKind.NK_FUNC || g_nodes[fnNode].b <= 0) continue;
        if (g_nodes[fnNode].a != 0 && g_nodes[g_nodes[fnNode].a].kind != NodeKind.NK_TY_AUTO) continue;
        int ft = g_syms[s].typeId;
        if (ft <= 0 || g_types[ft].kind != TypeKind.TY_FUNC) continue;
        int fsc = g_syms[s].scopeId;
        int infSc = newScope(fsc, s);
        int plen = g_nodes[fnNode].kidsLen;
        for (int i = 0; i < plen; i++) {
            int prm = g_kids[g_nodes[fnNode].kidsStart + i];
            if (g_nodes[prm].name != 0) {
                int ps = newSym(SymKind.SK_PARAM, g_nodes[prm].name, infSc, prm);
                g_syms[ps].typeId = (i < g_types[ft].pLen) ? g_type_params[g_types[ft].pStart + i].typeId : g_ty_i64;
                g_syms[ps].state = 2;
            }
        }
        int infRet = inferLambdaRetTypeSema(g_nodes[fnNode].b, infSc, 0);
        if (infRet > 0 && infRet != g_ty_err) {
            g_types[ft].elem = infRet;
        }
    }
}

// =========================================================================
// Expression Type Inference & Overload Selection
// =========================================================================

int selectOverloadScored(int firstSym, int ufcsRecvNode, int argsStart, int argsLen, int scopeId, ref int outBestScore) {
    firstSym = unwrapAliasSym(firstSym);
    int best = firstSym;
    int bestScore = -1;
    int effArgsLen = (ufcsRecvNode > 0) ? (argsLen + 1) : argsLen;
    int targetName = (firstSym > 0) ? g_syms[firstSym].name : 0;
    int clsSym = (firstSym > 0 && g_syms[firstSym].ownerSym > 0 &&
                  g_syms[g_syms[firstSym].ownerSym].kind == SymKind.SK_CLASS)
                 ? g_syms[firstSym].ownerSym : 0;
    int depthBonus = 16;
    int curChain = firstSym;
    int clsGuard = 0;
    while (curChain > 0 && clsGuard < 32) {
        clsGuard += 1;
        int cur = curChain;
        int guard = 0;
        while (cur > 0 && guard < 256) {
            guard += 1;
            int sym = unwrapAliasSym(cur);
            if (sym > 0 && g_syms[sym].kind == SymKind.SK_FUNC && g_syms[sym].state < 2) {
                resolveSymbolDecl(sym);
            }
            if (sym > 0 && g_syms[sym].kind == SymKind.SK_FUNC && g_syms[sym].typeId > 0) {
                int ft = g_syms[sym].typeId;
                int plen = g_types[ft].pLen;
                int fnNode = g_syms[sym].nodeId;
                int minReq = plen;
                if (fnNode > 0) {
                    for (int i = plen - 1; i >= 0; i--) {
                        int prm = g_kids[g_nodes[fnNode].kidsStart + i];
                        if (g_nodes[prm].b > 0) minReq = i;
                        else break;
                    }
                }
                bool isVar = (g_types[ft].flags & 16) != 0;
                bool isSliceVar = (plen > 0 && (g_type_params[g_types[ft].pStart + plen - 1].flags & AttrFlags.AF_VARIADIC) != 0 &&
                                   g_types[g_type_params[g_types[ft].pStart + plen - 1].typeId].kind == TypeKind.TY_SLICE);
                if (isSliceVar && minReq == plen) minReq = plen - 1;
                bool countOk = (effArgsLen >= minReq && (effArgsLen <= plen || isVar || isSliceVar));
                if (countOk) {
                    int score = 100 + depthBonus;
                    if (fnNode > 0 && g_nodes[fnNode].b > 0) score += 50;
                    for (int i = 0; i < effArgsLen && (i < plen || isSliceVar); i++) {
                        int argN = (ufcsRecvNode > 0)
                                   ? ((i == 0) ? ufcsRecvNode : g_kids[argsStart + i - 1])
                                   : g_kids[argsStart + i];
                        int aty = resolveExprType(argN, scopeId);
                        int pi = (i < plen) ? i : (plen - 1);
                        int pty = g_type_params[g_types[ft].pStart + pi].typeId;
                        if (isSliceVar && pi == plen - 1 && g_types[pty].kind == TypeKind.TY_SLICE) {
                            int elemTy = g_types[pty].elem;
                            if (effArgsLen == plen && typesEqual(aty, pty)) {
                                score += 10;
                            } else if (typesEqual(aty, elemTy)) {
                                score += 10;
                            } else if (typesConvertible(aty, elemTy)) {
                                score += 3;
                            } else {
                                score -= 5;
                            }
                            continue;
                        }
                        if (pty > 0 && (g_types[pty].kind == TypeKind.TY_DELEGATE || g_types[pty].kind == TypeKind.TY_FUNC)) {
                            if (g_nodes[argN].kind == NodeKind.NK_LAMBDA) {
                                if (g_nodes[argN].kidsLen == g_types[pty].pLen) score += 20;
                                else score -= 20;
                            } else if (aty > 0 && (g_types[aty].kind == TypeKind.TY_FUNC || g_types[aty].kind == TypeKind.TY_DELEGATE)) {
                                if (g_types[aty].pLen == g_types[pty].pLen) score += 20;
                                else score -= 20;
                            }
                        }
                        if (typesEqual(aty, pty)) {
                            score += 10;
                            // Distinguish `const(T)[]` vs `string`/`immutable(T)[]` vs mutable `T[]`
                            if (fnNode > 0 && i < g_nodes[fnNode].kidsLen) {
                                int prmN = g_kids[g_nodes[fnNode].kidsStart + i];
                                int ptyN = g_nodes[prmN].a;
                                bool pIsConst = false;
                                bool pIsImm = false;
                                if (ptyN > 0) {
                                    int pk = g_nodes[ptyN].kind;
                                    if (pk == NodeKind.NK_TY_QUAL) {
                                        if (g_nodes[ptyN].op == TokKind.TK_CONST) pIsConst = true;
                                        if (g_nodes[ptyN].op == TokKind.TK_IMMUTABLE) pIsImm = true;
                                    } else if (pk == NodeKind.NK_TY_SLICE && g_nodes[ptyN].a > 0 &&
                                               g_nodes[g_nodes[ptyN].a].kind == NodeKind.NK_TY_QUAL) {
                                        if (g_nodes[g_nodes[ptyN].a].op == TokKind.TK_CONST) pIsConst = true;
                                        if (g_nodes[g_nodes[ptyN].a].op == TokKind.TK_IMMUTABLE) pIsImm = true;
                                    } else if (pk == NodeKind.NK_TY_IDENT && spEqStr(g_nodes[ptyN].name, "string")) {
                                        pIsImm = true;
                                    }
                                }
                                if (g_nodes[argN].kind == NodeKind.NK_CAST && g_nodes[argN].a > 0) {
                                    int ctN = g_nodes[argN].a;
                                    bool aIsConst = (g_nodes[ctN].kind == NodeKind.NK_TY_QUAL && g_nodes[ctN].op == TokKind.TK_CONST) ||
                                                    (g_nodes[ctN].kind == NodeKind.NK_TY_SLICE && g_nodes[ctN].a > 0 &&
                                                     g_nodes[g_nodes[ctN].a].kind == NodeKind.NK_TY_QUAL && g_nodes[g_nodes[ctN].a].op == TokKind.TK_CONST);
                                    if (aIsConst && pIsConst) score += 8;
                                    if (aIsConst && pIsImm) score -= 4;
                                } else if (g_nodes[argN].kind == NodeKind.NK_STR_LIT && pIsImm) {
                                    score += 4;
                                }
                            }
                        } else if (typesConvertible(aty, pty)) score += 3;
                        else score -= 5;
                    }
                    if (effArgsLen == plen) score += 2;
                    if (score > bestScore) {
                        bestScore = score;
                        best = sym;
                    }
                }
            }
            cur = g_syms[cur].nextOverload;
        }
        // Walk base classes for `alias visit = Base.visit;` overload-set merging
        if (clsSym > 0 && g_syms[clsSym].baseSym > 0 && targetName != 0) {
            clsSym = g_syms[clsSym].baseSym;
            if (depthBonus > 0) depthBonus -= 1;
            curChain = scopeLookupLocal(g_syms[clsSym].ownScope, targetName);
            while (curChain == 0 && clsSym > 0 && g_syms[clsSym].baseSym > 0 && clsGuard < 32) {
                clsGuard += 1;
                clsSym = g_syms[clsSym].baseSym;
                if (depthBonus > 0) depthBonus -= 1;
                curChain = scopeLookupLocal(g_syms[clsSym].ownScope, targetName);
            }
        } else {
            break;
        }
    }
    outBestScore = bestScore;
    return best;
}

int selectOverloadUfcs(int firstSym, int ufcsRecvNode, int argsStart, int argsLen, int scopeId) {
    int sc = -1;
    return selectOverloadScored(firstSym, ufcsRecvNode, argsStart, argsLen, scopeId, sc);
}

int selectOverloadInScope(int name, bool ufcsOnly, int ufcsRecvNode, int argsStart, int argsLen, int scopeId) {
    if (name == 0) return 0;
    int sc = scopeId;
    int guard = 0;
    while (sc > 0 && guard < 128) {
        guard += 1;
        int f = scopeLookupLocal(sc, name);
        if (f > 0) {
            bool allowDirect = !ufcsOnly || g_scopes[sc].isModuleScope ||
                               (g_syms[f].kind == SymKind.SK_ALIAS && g_syms[f].nodeId > 0 &&
                                g_nodes[g_syms[f].nodeId].kind == NodeKind.NK_IMPORT_BIND);
            if (allowDirect) {
                // Score ALL same-name direct symbols and selective import aliases in `sc`
                int bestLocal = 0;
                int bestLocalScore = -2;
                int curS = g_scopes[sc].firstSym;
                while (curS > 0) {
                    if (g_syms[curS].name == name) {
                        int uf = unwrapAliasSym(curS);
                        if (uf > 0 && g_syms[uf].kind == SymKind.SK_FUNC) {
                            int sScore = -1;
                            int cand = selectOverloadScored(uf, ufcsRecvNode, argsStart, argsLen, scopeId, sScore);
                            if (cand > 0 && sScore > bestLocalScore) {
                                bestLocalScore = sScore;
                                bestLocal = cand;
                            }
                        }
                    }
                    curS = g_syms[curS].nextInScope;
                }
                if (bestLocal > 0) return bestLocal;
                return f;
            }
        }
        if (!ufcsOnly && g_scopes[sc].isClassScope && g_scopes[sc].ownerSym > 0) {
            int bc = g_syms[g_scopes[sc].ownerSym].baseSym;
            if (bc > 0) {
                int cf = lookupInClassChain(bc, name);
                if (cf > 0) {
                    int uf = unwrapAliasSym(cf);
                    if (uf > 0 && g_syms[uf].kind == SymKind.SK_FUNC) {
                        return selectOverloadUfcs(uf, ufcsRecvNode, argsStart, argsLen, scopeId);
                    }
                    return cf;
                }
            }
        }
        // Check ALL imports at this scope level as a single overload set
        int bestSym = 0;
        int bestScore = -2;
        int firstAny = 0;
        for (int i = 0; i < g_scopes[sc].impLen; i++) {
            int impSc = g_scopes[sc].imports[i];
            int inf = scopeLookupInImported(impSc, name, 0);
            if (inf <= 0) continue;
            if (firstAny == 0) firstAny = inf;
            int uinf = unwrapAliasSym(inf);
            if (uinf > 0 && g_syms[uinf].kind == SymKind.SK_FUNC) {
                int s = -1;
                int cand = selectOverloadScored(uinf, ufcsRecvNode, argsStart, argsLen, scopeId, s);
                if (s > bestScore) {
                    bestScore = s;
                    bestSym = cand;
                }
            }
        }
        if (bestSym > 0) return bestSym;
        if (firstAny > 0) return firstAny;
        sc = g_scopes[sc].parent;
    }
    if (g_object_mod_sym > 0 && g_syms[g_object_mod_sym].ownScope > 0) {
        int f = scopeLookupLocal(g_syms[g_object_mod_sym].ownScope, name);
        if (f > 0) {
            int uf = unwrapAliasSym(f);
            if (uf > 0 && g_syms[uf].kind == SymKind.SK_FUNC) {
                return selectOverloadUfcs(uf, ufcsRecvNode, argsStart, argsLen, scopeId);
            }
            return f;
        }
    }
    return 0;
}

int selectOverload(int firstSym, int argsStart, int argsLen, int scopeId) {
    return selectOverloadUfcs(firstSym, 0, argsStart, argsLen, scopeId);
}

int inferLambdaRetTypeSema(int bodyNode, int scopeId, int depth) {
    if (bodyNode <= 0 || depth > 24) return g_ty_void;
    int k = g_nodes[bodyNode].kind;
    if (k == NodeKind.NK_RETURN) {
        return (g_nodes[bodyNode].a > 0) ? resolveExprType(g_nodes[bodyNode].a, scopeId) : g_ty_void;
    }
    if (k == NodeKind.NK_BLOCK) {
        int subSc = newScope(scopeId, g_scopes[scopeId].ownerSym);
        int ks = g_nodes[bodyNode].kidsStart;
        int kl = g_nodes[bodyNode].kidsLen;
        for (int i = 0; i < kl; i++) {
            int st = g_kids[ks + i];
            if (g_nodes[st].kind == NodeKind.NK_DECL_STMT && g_nodes[st].a > 0) {
                int d = g_nodes[st].a;
                if (g_nodes[d].kind == NodeKind.NK_VAR && g_nodes[d].name != 0) {
                    int vty = (g_nodes[d].a > 0) ? resolveTypeNode(g_nodes[d].a, subSc) : g_ty_err;
                    if ((vty <= 0 || vty == g_ty_err) && g_nodes[d].b > 0) {
                        vty = resolveExprType(g_nodes[d].b, subSc);
                    }
                    if (vty > 0 && vty != g_ty_err) {
                        int vs = newSym(SymKind.SK_VAR, g_nodes[d].name, subSc, d);
                        g_syms[vs].typeId = vty;
                        g_syms[vs].state = 2;
                    }
                } else if (g_nodes[d].kind == NodeKind.NK_STRUCT || g_nodes[d].kind == NodeKind.NK_UNION ||
                           g_nodes[d].kind == NodeKind.NK_CLASS || g_nodes[d].kind == NodeKind.NK_ENUM ||
                           g_nodes[d].kind == NodeKind.NK_ALIAS || g_nodes[d].kind == NodeKind.NK_FUNC) {
                    collectOneDecl(d, subSc, g_scopes[subSc].ownerSym, g_cur_mod_sym);
                    int ds = g_nodes[d].semaSym;
                    if (ds > 0) resolveSymbolDecl(ds);
                }
            } else {
                int rt = inferLambdaRetTypeSema(st, subSc, depth + 1);
                if (rt > 0 && rt != g_ty_void && rt != g_ty_err) return rt;
            }
        }
        return g_ty_void;
    }
    if (k == NodeKind.NK_IF) {
        int rt = inferLambdaRetTypeSema(g_nodes[bodyNode].b, scopeId, depth + 1);
        if (rt > 0 && rt != g_ty_void && rt != g_ty_err) return rt;
        return inferLambdaRetTypeSema(g_nodes[bodyNode].c, scopeId, depth + 1);
    }
    if (k == NodeKind.NK_WITH || k == NodeKind.NK_WHILE || k == NodeKind.NK_FOR || k == NodeKind.NK_FOREACH) {
        return inferLambdaRetTypeSema(g_nodes[bodyNode].b, scopeId, depth + 1);
    }
    return g_ty_void;
}

int resolveExprType(int nodeId, int scopeId) {
    if (nodeId <= 0) return g_ty_void;
    int k = g_nodes[nodeId].kind;
    if (k == NodeKind.NK_TYPE_EXPR && g_nodes[nodeId].semaType > 0) return g_nodes[nodeId].semaType;
    int ty = g_ty_i64;

    if (k == NodeKind.NK_INT_LIT) {
        int fl = g_nodes[nodeId].flags;
        if ((fl & 2) != 0) ty = ((fl & 1) != 0) ? g_ty_u64 : g_ty_i64;
        else if ((fl & 1) != 0) ty = (g_nodes[nodeId].ival > 0xFFFFFFFFu) ? g_ty_u64 : g_ty_u32;
        else ty = (g_nodes[nodeId].ival > 0x7FFFFFFFu) ? g_ty_i64 : g_ty_i32;
    } else if (k == NodeKind.NK_FLOAT_LIT) {
        ty = ((g_nodes[nodeId].flags & 4) != 0) ? g_ty_f32 : g_ty_f64;
    } else if (k == NodeKind.NK_CHAR_LIT) {
        ty = g_ty_char;
    } else if (k == NodeKind.NK_STR_LIT || k == NodeKind.NK_IMPORT_EXPR) {
        ty = g_ty_string;
    } else if (k == NodeKind.NK_BOOL_LIT || k == NodeKind.NK_IS_EXPR) {
        ty = g_ty_bool;
    } else if (k == NodeKind.NK_NULL_LIT) {
        ty = g_ty_null;
    } else if (k == NodeKind.NK_DOLLAR_EXPR) {
        ty = g_ty_u64;
    } else if (k == NodeKind.NK_SPECIAL_TOK) {
        int op = g_nodes[nodeId].op;
        if (op == TokKind.TK_LINE_TOK || op == TokKind.TK_VERSION_TOK) ty = g_ty_u32;
        else ty = g_ty_string;
    } else if (k == NodeKind.NK_THIS_EXPR) {
        int sym = scopeLookup(scopeId, spIntern("this"));
        if (sym > 0 && g_syms[sym].typeId > 0) {
            ty = g_syms[sym].typeId;
            if (g_types[ty].kind == TypeKind.TY_PTR && g_types[ty].elem > 0 &&
                g_types[g_types[ty].elem].kind == TypeKind.TY_STRUCT) {
                ty = g_types[ty].elem;
            }
        } else {
            // Inside struct/class scope (e.g. `typeof(this)` in parameter/return type!)
            int sc = scopeId;
            int guard = 0;
            ty = g_ty_voidptr;
            while (sc > 0 && guard < 64) {
                guard += 1;
                int ow = g_scopes[sc].ownerSym;
                if (ow > 0 && (g_syms[ow].kind == SymKind.SK_STRUCT || g_syms[ow].kind == SymKind.SK_UNION ||
                               g_syms[ow].kind == SymKind.SK_CLASS || g_syms[ow].kind == SymKind.SK_INTERFACE)) {
                    ty = g_syms[ow].typeId;
                    break;
                }
                sc = g_scopes[sc].parent;
            }
        }
    } else if (k == NodeKind.NK_SUPER_EXPR) {
        int sym = scopeLookup(scopeId, spIntern("this"));
        if (sym > 0 && g_syms[sym].typeId > 0 && g_types[g_syms[sym].typeId].kind == TypeKind.TY_CLASS) {
            int cs = g_types[g_syms[sym].typeId].sym;
            if (cs > 0 && g_syms[cs].baseSym > 0) ty = g_syms[g_syms[cs].baseSym].typeId;
            else ty = g_syms[sym].typeId;
        } else {
            ty = g_ty_voidptr;
        }
    } else if (k == NodeKind.NK_IDENT_EXPR) {
        if (spEqStr(g_nodes[nodeId].name, "__ctfe")) {
            g_nodes[nodeId].semaType = g_ty_bool;
            return g_ty_bool;
        }
        int sym = (g_nodes[nodeId].flags == 1) ? scopeLookupModule(scopeId, g_nodes[nodeId].name)
                                               : scopeLookup(scopeId, g_nodes[nodeId].name);
        sym = unwrapAliasSym(sym);
        g_nodes[nodeId].semaSym = sym;
        if (sym > 0) {
            if (g_syms[sym].state == 0) resolveSymbolDecl(sym);
            if (g_syms[sym].kind == SymKind.SK_FUNC && g_syms[sym].typeId > 0 && g_syms[sym].nodeId > 0) {
                int fnN = g_syms[sym].nodeId;
                int plen = g_types[g_syms[sym].typeId].pLen;
                bool allDefault = true;
                for (int pi = 0; pi < plen; pi++) {
                    if (pi >= g_nodes[fnN].kidsLen || g_nodes[g_kids[g_nodes[fnN].kidsStart + pi]].b == 0) {
                        allDefault = false; break;
                    }
                }
                if (allDefault) ty = g_types[g_syms[sym].typeId].elem;
                else ty = g_syms[sym].typeId;
            } else {
                ty = g_syms[sym].typeId > 0 ? g_syms[sym].typeId : g_ty_i64;
            }
        } else {
            ty = g_ty_err;
        }
    } else if (k == NodeKind.NK_CAST) {
        if (g_nodes[nodeId].a > 0) ty = resolveTypeNode(g_nodes[nodeId].a, scopeId);
        else ty = resolveExprType(g_nodes[nodeId].b, scopeId);
    } else if (k == NodeKind.NK_NEW) {
        int baseTy = resolveTypeNode(g_nodes[nodeId].a, scopeId);
        if (g_nodes[nodeId].flags == 1) ty = makeSliceType(baseTy);
        else if (baseTy > 0 && g_types[baseTy].kind == TypeKind.TY_CLASS) ty = baseTy;
        else ty = makePtrType(baseTy);
    } else if (k == NodeKind.NK_UNARY) {
        int op = g_nodes[nodeId].op;
        int sub = resolveExprType(g_nodes[nodeId].a, scopeId);
        if (op == TokKind.TK_AMP) ty = makePtrType(sub);
        else if (op == TokKind.TK_STAR) {
            if (sub > 0 && g_types[sub].kind == TypeKind.TY_FUNC) ty = sub;
            else ty = (sub > 0 && g_types[sub].kind == TypeKind.TY_PTR) ? g_types[sub].elem : g_ty_i64;
        } else if (op == TokKind.TK_BANG) ty = g_ty_bool;
        else ty = sub;
    } else if (k == NodeKind.NK_BINARY) {
        int op = g_nodes[nodeId].op;
        int lt = resolveExprType(g_nodes[nodeId].a, scopeId);
        int rt = resolveExprType(g_nodes[nodeId].b, scopeId);
        if (op == TokKind.TK_EQEQ || op == TokKind.TK_NEQ || op == TokKind.TK_IS ||
            op == TokKind.TK_NOTIS || op == TokKind.TK_LT || op == TokKind.TK_LE ||
            op == TokKind.TK_GT || op == TokKind.TK_GE || op == TokKind.TK_ANDAND ||
            op == TokKind.TK_OROR || op == TokKind.TK_NOTIN) {
            ty = g_ty_bool;
        } else if (op == TokKind.TK_IN) {
            if (rt > 0 && g_types[rt].kind == TypeKind.TY_AARRAY) ty = makePtrType(g_types[rt].elem);
            else ty = g_ty_voidptr;
        } else if (op == TokKind.TK_TILDE) {
            if (lt > 0 && g_types[lt].kind == TypeKind.TY_SLICE) ty = lt;
            else if (rt > 0 && g_types[rt].kind == TypeKind.TY_SLICE) ty = rt;
            else ty = makeSliceType(lt);
        } else if (lt > 0 && g_types[lt].kind == TypeKind.TY_PTR) {
            if (op == TokKind.TK_MINUS && rt > 0 && g_types[rt].kind == TypeKind.TY_PTR) ty = g_ty_i64;
            else ty = lt;
        } else {
            ty = commonArithType(lt, rt);
        }
    } else if (k == NodeKind.NK_ASSIGN) {
        ty = resolveExprType(g_nodes[nodeId].a, scopeId);
    } else if (k == NodeKind.NK_TERNARY) {
        int tt = resolveExprType(g_nodes[nodeId].b, scopeId);
        int ft = resolveExprType(g_nodes[nodeId].c, scopeId);
        ty = (tt != g_ty_null && tt != g_ty_err) ? tt : ft;
    } else if (k == NodeKind.NK_INDEX) {
        int bt = resolveExprType(g_nodes[nodeId].a, scopeId);
        if (bt > 0 && (g_types[bt].kind == TypeKind.TY_PTR ||
                       g_types[bt].kind == TypeKind.TY_SLICE ||
                       g_types[bt].kind == TypeKind.TY_SARRAY ||
                       g_types[bt].kind == TypeKind.TY_AARRAY)) {
            ty = g_types[bt].elem;
        } else {
            // Check opIndex on struct/class
            int oi = lookupMemberSym(bt, spIntern("opIndex"), scopeId);
            if (oi > 0 && g_syms[oi].typeId > 0) ty = g_types[g_syms[oi].typeId].elem;
            else ty = g_ty_i64;
        }
    } else if (k == NodeKind.NK_SLICE) {
        int bt = resolveExprType(g_nodes[nodeId].a, scopeId);
        if (bt > 0 && (g_types[bt].kind == TypeKind.TY_PTR ||
                       g_types[bt].kind == TypeKind.TY_SLICE ||
                       g_types[bt].kind == TypeKind.TY_SARRAY)) {
            ty = makeSliceType(g_types[bt].elem);
        } else {
            int os = lookupMemberSym(bt, spIntern("opSlice"), scopeId);
            if (os > 0 && g_syms[os].typeId > 0) ty = g_types[g_syms[os].typeId].elem;
            else ty = makeSliceType(g_ty_u8);
        }
    } else if (k == NodeKind.NK_DOT) {
        int mem = g_nodes[nodeId].name;
        if (spEqStr(mem, "sizeof") || spEqStr(mem, "alignof") || spEqStr(mem, "offsetof") || spEqStr(mem, "length")) {
            ty = g_ty_u64;
        } else if (spEqStr(mem, "stringof")) {
            ty = g_ty_string;
        } else if (spEqStr(mem, "ptr")) {
            int bt = resolveExprType(g_nodes[nodeId].a, scopeId);
            if (bt > 0 && (g_types[bt].kind == TypeKind.TY_SLICE || g_types[bt].kind == TypeKind.TY_SARRAY)) {
                ty = makePtrType(g_types[bt].elem);
            } else {
                ty = g_ty_voidptr;
            }
        } else if (spEqStr(mem, "dup") || spEqStr(mem, "idup")) {
            ty = resolveExprType(g_nodes[nodeId].a, scopeId);
        } else if (spEqStr(mem, "initializer") && g_nodes[g_nodes[nodeId].a].kind == NodeKind.NK_TYPEID_EXPR) {
            ty = makeSliceType(g_ty_u8);
        } else if (spEqStr(mem, "init") || spEqStr(mem, "min") || spEqStr(mem, "max") ||
                   spEqStr(mem, "min_normal") || spEqStr(mem, "nan") || spEqStr(mem, "infinity") || spEqStr(mem, "epsilon")) {
            int psym = unwrapAliasSym(resolveSymInExpr(nodeId, scopeId));
            if (psym > 0 && (g_syms[psym].kind == SymKind.SK_VAR || g_syms[psym].kind == SymKind.SK_FIELD || g_syms[psym].kind == SymKind.SK_FUNC)) {
                g_nodes[nodeId].semaSym = psym;
                if (g_syms[psym].kind == SymKind.SK_FUNC && g_syms[psym].typeId > 0) ty = g_types[g_syms[psym].typeId].elem;
                else ty = g_syms[psym].typeId > 0 ? g_syms[psym].typeId : g_ty_i64;
            } else {
                int bt = resolveExprType(g_nodes[nodeId].a, scopeId);
                int rm = unwrapAliasSym(lookupMemberSym(bt, mem, scopeId));
                if (rm > 0 && (g_syms[rm].kind == SymKind.SK_VAR || g_syms[rm].kind == SymKind.SK_FIELD || g_syms[rm].kind == SymKind.SK_FUNC)) {
                    g_nodes[nodeId].semaSym = rm;
                    if (g_syms[rm].kind == SymKind.SK_FUNC && g_syms[rm].typeId > 0) ty = g_types[g_syms[rm].typeId].elem;
                    else ty = g_syms[rm].typeId > 0 ? g_syms[rm].typeId : g_ty_i64;
                } else {
                    int t = resolveTypeNode(g_nodes[nodeId].a, scopeId);
                    if (t <= 0 || t == g_ty_err) t = bt;
                    ty = t;
                }
            }
        } else if (spEqStr(mem, "dig") || spEqStr(mem, "mant_dig") ||
                   spEqStr(mem, "max_exp") || spEqStr(mem, "min_exp") ||
                   spEqStr(mem, "max_10_exp") || spEqStr(mem, "min_10_exp")) {
            int psym = unwrapAliasSym(resolveSymInExpr(nodeId, scopeId));
            if (psym > 0 && (g_syms[psym].kind == SymKind.SK_VAR || g_syms[psym].kind == SymKind.SK_FIELD || g_syms[psym].kind == SymKind.SK_FUNC)) {
                g_nodes[nodeId].semaSym = psym;
                if (g_syms[psym].kind == SymKind.SK_FUNC && g_syms[psym].typeId > 0) ty = g_types[g_syms[psym].typeId].elem;
                else ty = g_syms[psym].typeId > 0 ? g_syms[psym].typeId : g_ty_i64;
            } else {
                int bt = resolveExprType(g_nodes[nodeId].a, scopeId);
                int rm = unwrapAliasSym(lookupMemberSym(bt, mem, scopeId));
                if (rm > 0 && (g_syms[rm].kind == SymKind.SK_VAR || g_syms[rm].kind == SymKind.SK_FIELD || g_syms[rm].kind == SymKind.SK_FUNC)) {
                    g_nodes[nodeId].semaSym = rm;
                    if (g_syms[rm].kind == SymKind.SK_FUNC && g_syms[rm].typeId > 0) ty = g_types[g_syms[rm].typeId].elem;
                    else ty = g_syms[rm].typeId > 0 ? g_syms[rm].typeId : g_ty_i64;
                } else {
                    ty = g_ty_i32;
                }
            }
        } else {
            int sym = resolveSymInExpr(nodeId, scopeId);
            sym = unwrapAliasSym(sym);
            if (sym > 0) {
                g_nodes[nodeId].semaSym = sym;
                if (g_syms[sym].kind == SymKind.SK_FUNC && g_syms[sym].typeId > 0) {
                    ty = g_types[g_syms[sym].typeId].elem; // property / parens-less call or func type
                } else {
                    ty = g_syms[sym].typeId > 0 ? g_syms[sym].typeId : g_ty_i64;
                }
            } else {
                int bt = resolveExprType(g_nodes[nodeId].a, scopeId);
                int msym = lookupMemberSym(bt, mem, scopeId);
                msym = unwrapAliasSym(msym);
                if (msym > 0) {
                    g_nodes[nodeId].semaSym = msym;
                    if (g_syms[msym].kind == SymKind.SK_FUNC && g_syms[msym].typeId > 0) {
                        ty = g_types[g_syms[msym].typeId].elem;
                    } else {
                        ty = g_syms[msym].typeId > 0 ? g_syms[msym].typeId : g_ty_i64;
                    }
                } else {
                    // UFCS property lookup (function OR struct ctor like `loc.SourceLoc`!)
                    int uf = scopeLookupUfcs(scopeId, mem);
                    uf = unwrapAliasSym(uf);
                    if (uf > 0 && g_syms[uf].kind == SymKind.SK_FUNC && g_syms[uf].typeId > 0) {
                        g_nodes[nodeId].semaSym = uf;
                        ty = g_types[g_syms[uf].typeId].elem;
                    } else if (uf > 0 && g_syms[uf].kind == SymKind.SK_TEMPLATE) {
                        int inst = unwrapAliasSym(instantiateTemplateIfti(uf, g_nodes[nodeId].a, 0, 0, scopeId));
                        if (inst > 0 && g_syms[inst].kind == SymKind.SK_FUNC && g_syms[inst].typeId > 0) {
                            g_nodes[nodeId].semaSym = inst;
                            ty = g_types[g_syms[inst].typeId].elem;
                        } else {
                            ty = g_ty_i64;
                        }
                    } else if (uf > 0 && g_syms[uf].kind == SymKind.SK_STRUCT && g_syms[uf].typeId > 0) {
                        g_nodes[nodeId].semaSym = uf;
                        ty = g_syms[uf].typeId;
                    } else {
                        ty = g_ty_i64;
                    }
                }
            }
        }
    } else if (k == NodeKind.NK_CALL) {
        int callee = g_nodes[nodeId].a;
        int csym = 0;
        if (g_nodes[callee].kind == NodeKind.NK_IDENT_EXPR) {
            if (g_nodes[callee].flags == 1) {
                csym = scopeLookupModule(scopeId, g_nodes[callee].name);
                if (csym > 0 && g_syms[csym].kind == SymKind.SK_FUNC) {
                    csym = selectOverload(csym, g_nodes[nodeId].kidsStart, g_nodes[nodeId].kidsLen, scopeId);
                }
            } else {
                csym = selectOverloadInScope(g_nodes[callee].name, false, 0,
                                             g_nodes[nodeId].kidsStart, g_nodes[nodeId].kidsLen, scopeId);
            }
        } else if (g_nodes[callee].kind == NodeKind.NK_DOT) {
            int bt = resolveExprType(g_nodes[callee].a, scopeId);
            csym = lookupMemberSym(bt, g_nodes[callee].name, scopeId);
            if (csym <= 0) csym = resolveSymInExpr(callee, scopeId);
            if (csym > 0) {
                csym = unwrapAliasSym(csym);
                if (g_syms[csym].kind == SymKind.SK_FUNC) {
                    csym = selectOverloadUfcs(csym, 0, g_nodes[nodeId].kidsStart, g_nodes[nodeId].kidsLen, scopeId);
                }
            } else {
                csym = selectOverloadInScope(g_nodes[callee].name, true, g_nodes[callee].a,
                                             g_nodes[nodeId].kidsStart, g_nodes[nodeId].kidsLen, scopeId);
            }
        } else if (g_nodes[callee].kind == NodeKind.NK_TMPL_INST) {
            csym = instantiateTemplateWithCallArgs(callee, g_nodes[nodeId].kidsStart, g_nodes[nodeId].kidsLen, scopeId);
        }
        csym = unwrapAliasSym(csym);
        if (csym > 0 && g_syms[csym].kind == SymKind.SK_TEMPLATE) {
            int recvN = (g_nodes[callee].kind == NodeKind.NK_DOT) ? g_nodes[callee].a : 0;
            csym = instantiateTemplateIfti(csym, recvN, g_nodes[nodeId].kidsStart, g_nodes[nodeId].kidsLen, scopeId);
            csym = unwrapAliasSym(csym);
        }
        g_nodes[nodeId].semaSym = csym;
        if (csym > 0 && g_syms[csym].kind == SymKind.SK_FUNC && g_syms[csym].typeId > 0) {
            ty = g_types[g_syms[csym].typeId].elem;
        } else if (csym > 0 && (g_syms[csym].kind == SymKind.SK_STRUCT || g_syms[csym].kind == SymKind.SK_UNION)) {
            ty = g_syms[csym].typeId; // Struct literal construction `Point(1, 2)`!
        } else {
            int ct = resolveExprType(callee, scopeId);
            if (ct > 0 && (g_types[ct].kind == TypeKind.TY_FUNC || g_types[ct].kind == TypeKind.TY_DELEGATE)) {
                ty = g_types[ct].elem;
            } else {
                ty = g_ty_i64;
            }
        }
    } else if (k == NodeKind.NK_ARRAY_LIT) {
        if (g_nodes[nodeId].kidsLen > 0) {
            int first = g_kids[g_nodes[nodeId].kidsStart];
            if (g_nodes[first].kind == NodeKind.NK_KEY_VAL) {
                int kt = resolveExprType(g_nodes[first].a, scopeId);
                int vt = resolveExprType(g_nodes[first].b, scopeId);
                ty = makeAArrayType(vt, kt);
            } else {
                int et = resolveExprType(first, scopeId);
                ty = makeSliceType(et);
            }
        } else {
            ty = makeSliceType(g_ty_void);
        }
    } else if (k == NodeKind.NK_COMMA_EXPR) {
        int kl = g_nodes[nodeId].kidsLen;
        ty = (kl > 0) ? resolveExprType(g_kids[g_nodes[nodeId].kidsStart + kl - 1], scopeId) : g_ty_void;
    } else if (k == NodeKind.NK_ASSERT_EXPR) {
        ty = g_ty_void;
    } else if (k == NodeKind.NK_LAMBDA) {
        int rt = (g_nodes[nodeId].a > 0) ? resolveTypeNode(g_nodes[nodeId].a, scopeId) : g_ty_void;
        if (rt <= 0 || rt == g_ty_void || rt == g_ty_err) {
            int b = g_nodes[nodeId].b;
            if (b > 0 && g_nodes[b].kind == NodeKind.NK_BLOCK) {
                rt = inferLambdaRetTypeSema(b, scopeId, 0);
            } else if (b > 0) {
                rt = resolveExprType(b, scopeId);
            }
        }
        int ft = newType(TypeKind.TY_FUNC, cast(long)g_ptr_size, g_ptr_size);
        g_types[ft].elem = (rt > 0 && rt != g_ty_err) ? rt : g_ty_void;
        ty = ft;
    } else if (k == NodeKind.NK_TMPL_INST) {
        int base = g_nodes[nodeId].a;
        if (base > 0 && g_nodes[base].kind == NodeKind.NK_DOT && spEqStr(g_nodes[base].name, "toCStringThen") &&
            g_nodes[nodeId].kidsLen >= 1) {
            int dg = g_kids[g_nodes[nodeId].kidsStart];
            if (dg > 0 && g_nodes[dg].kind == NodeKind.NK_LAMBDA && g_nodes[dg].b > 0) {
                int subSc = newScope(scopeId, g_scopes[scopeId].ownerSym);
                if (g_nodes[dg].kidsLen >= 1) {
                    int pn = g_nodes[g_kids[g_nodes[dg].kidsStart]].name;
                    int ps = newSym(SymKind.SK_PARAM, pn, subSc, g_kids[g_nodes[dg].kidsStart]);
                    g_syms[ps].typeId = g_ty_string;
                    g_syms[ps].state = 2;
                }
                int b = g_nodes[dg].b;
                ty = (g_nodes[b].kind == NodeKind.NK_BLOCK) ? inferLambdaRetTypeSema(b, subSc, 0)
                                                            : resolveExprType(b, subSc);
            }
        } else {
            int sym = unwrapAliasSym(resolveSymInExpr(nodeId, scopeId));
            if (sym > 0 && g_syms[sym].kind == SymKind.SK_FUNC && g_syms[sym].typeId > 0) {
                ty = g_types[g_syms[sym].typeId].elem;
            } else if (sym > 0 && g_syms[sym].typeId > 0) {
                ty = g_syms[sym].typeId;
            }
        }
    } else if (k == NodeKind.NK_TRAITS_EXPR) {
        if (spEqStr(g_nodes[nodeId].name, "initSymbol")) {
            ty = makeSliceType(g_ty_u8);
        } else {
            CtVal cv = evalTraitsExpr(nodeId, scopeId);
            if (cv.kind == CtValKind.CV_BOOL) ty = g_ty_bool;
            else if (cv.kind == CtValKind.CV_STR) ty = g_ty_string;
            else ty = g_ty_u64;
        }
    }

    return ty;
}
