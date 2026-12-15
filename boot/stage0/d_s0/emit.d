// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT
//
// Stage-0 D -> PIR v1.0.0 HIR bootstrap compiler (d_s0): PIR v1.0.0 HIR emitter.
module d_s0_emit;

import d_s0_common;
import d_s0_lex;
import d_s0_ast;
import d_s0_types;
import d_s0_ctfe;
import d_s0_sema;

// =========================================================================
// Emitter State & Deduplication Tables
// =========================================================================

struct PirVal {
    int  reg;    // SSA %v<reg> id (or -1 if constant/void)
    int  typeId; // SemType id
    bool isAddr; // true if reg holds an address of an aggregate value
}

struct LoopCtx {
    int  breakLbl;
    int  contLbl;
    int  labelName; // optional labeled loop/switch name
    int  deferBase;
    bool isSwitch;
    int  defLbl;      // for `goto default;`
    int  nextCaseLbl; // for `goto case;`
    int  dispatchLbl; // for `goto case expr;`
    int  scrutSlot;   // stack slot holding switch scrutinee
    bool isStrSw;
}

struct DeferEntry {
    int stmtNode;
    int scopeId;
    int blockDepth;
}

struct LabelEntry {
    int name;
    int lblId;
}

struct EmitCtx {
    StrBuf typesBuf;
    StrBuf sigsBuf;
    StrBuf externsBuf;
    StrBuf dataBuf;
    StrBuf funcsBuf;
    StrBuf entryBuf;
    StrBuf bodyBuf;
    StrBuf initBuf;

    int    curFuncSym;
    int    curScope;
    int    curRetType;
    bool   curRetByPtr;
    bool   curRetByRef;
    bool   curFnHasNested;
    int    curThisReg;
    int    curRetPtrReg;
    int    curDollarReg;
    int    pendingLabelName;
    int    regCnt;
    int    lblCnt;
    int    strCnt;
    int    sigCnt;
    bool   terminated;
    int    blockDepth;

    LoopCtx[64]    loops;
    int            nLoops;
    DeferEntry[64] defers;
    int            nDefers;
    LabelEntry[64] labels;
    int            nLabels;
    int[32]        withExprRegs;
    int[32]        withExprTypes;
    int            nWiths;
    int[256]       savedCapSyms;
    int[256]       savedCapSlots;
    int            nSavedCaps;
    bool           curIsOpApply;
    int            curOpApplyRetSym;
    int            curOpApplyRetTy;
    int            curOpApplyInfoIdx;
}

struct OpApplyInfo {
    int   lamSym;
    int[8] gotoNames;
    int   nGotos;
}
__gshared OpApplyInfo[512] g_opapply_infos;
__gshared int g_n_opapply_infos;

bool astHasLabel(int nodeId, int lblName, int depth) {
    if (nodeId <= 0 || depth > 48) return false;
    if (g_nodes[nodeId].kind == NodeKind.NK_LABEL && g_nodes[nodeId].name == lblName) return true;
    if (g_nodes[nodeId].a > 0 && astHasLabel(g_nodes[nodeId].a, lblName, depth + 1)) return true;
    if (g_nodes[nodeId].b > 0 && astHasLabel(g_nodes[nodeId].b, lblName, depth + 1)) return true;
    if (g_nodes[nodeId].c > 0 && astHasLabel(g_nodes[nodeId].c, lblName, depth + 1)) return true;
    int ks = g_nodes[nodeId].kidsStart;
    int kl = g_nodes[nodeId].kidsLen;
    for (int i = 0; i < kl; i++) {
        if (astHasLabel(g_kids[ks + i], lblName, depth + 1)) return true;
    }
    return false;
}

void astCollectOuterGotos(int nodeId, int rootBody, int infoIdx, int depth) {
    if (nodeId <= 0 || depth > 48 || infoIdx < 0) return;
    if (g_nodes[nodeId].kind == NodeKind.NK_GOTO && g_nodes[nodeId].op == 0 && g_nodes[nodeId].name != 0) {
        int nm = g_nodes[nodeId].name;
        if (!astHasLabel(rootBody, nm, 0)) {
            bool dup = false;
            for (int j = 0; j < g_opapply_infos[infoIdx].nGotos; j++) {
                if (g_opapply_infos[infoIdx].gotoNames[j] == nm) { dup = true; break; }
            }
            if (!dup && g_opapply_infos[infoIdx].nGotos < 8) {
                g_opapply_infos[infoIdx].gotoNames[g_opapply_infos[infoIdx].nGotos] = nm;
                g_opapply_infos[infoIdx].nGotos += 1;
            }
        }
    }
    if (g_nodes[nodeId].a > 0) astCollectOuterGotos(g_nodes[nodeId].a, rootBody, infoIdx, depth + 1);
    if (g_nodes[nodeId].b > 0) astCollectOuterGotos(g_nodes[nodeId].b, rootBody, infoIdx, depth + 1);
    if (g_nodes[nodeId].c > 0) astCollectOuterGotos(g_nodes[nodeId].c, rootBody, infoIdx, depth + 1);
    int ks = g_nodes[nodeId].kidsStart;
    int kl = g_nodes[nodeId].kidsLen;
    for (int i = 0; i < kl; i++) {
        astCollectOuterGotos(g_kids[ks + i], rootBody, infoIdx, depth + 1);
    }
}

int findOpApplyInfo(int lamSym) {
    for (int i = 0; i < g_n_opapply_infos; i++) {
        if (g_opapply_infos[i].lamSym == lamSym) return i;
    }
    return -1;
}

// Extern & Signature deduplication pools
__gshared int* g_emitted_externs;
__gshared int  g_n_emitted_externs;
__gshared int  g_cap_emitted_externs;

__gshared int* g_sig_keys;
__gshared int  g_n_sig_keys;
__gshared int  g_cap_sig_keys;

__gshared int* g_emitted_funcs;
__gshared int  g_n_emitted_funcs;
__gshared int  g_cap_emitted_funcs;

void emitInit(ref EmitCtx e) {
    sbInit(e.typesBuf);
    sbInit(e.sigsBuf);
    sbInit(e.externsBuf);
    sbInit(e.dataBuf);
    sbInit(e.funcsBuf);
    sbInit(e.entryBuf);
    sbInit(e.bodyBuf);
    sbInit(e.initBuf);
    e.regCnt = 0;
    e.lblCnt = 0;
    e.strCnt = 0;
    e.sigCnt = 0;
    e.terminated = false;
    e.nLoops = 0;
    e.nDefers = 0;
    e.nLabels = 0;
    e.nWiths = 0;
    e.curDollarReg = -1;

    g_cap_emitted_externs = 1024;
    g_emitted_externs = cast(int*)malloc(cast(size_t)(g_cap_emitted_externs * int.sizeof));
    g_n_emitted_externs = 0;

    g_cap_sig_keys = 1024;
    g_sig_keys = cast(int*)malloc(cast(size_t)(g_cap_sig_keys * int.sizeof));
    g_n_sig_keys = 0;

    g_cap_emitted_funcs = 16384;
    g_emitted_funcs = cast(int*)malloc(cast(size_t)(g_cap_emitted_funcs * int.sizeof));
    g_n_emitted_funcs = 0;
}

int freshReg(ref EmitCtx e) {
    e.regCnt += 1;
    return e.regCnt;
}

int freshLbl(ref EmitCtx e) {
    e.lblCnt += 1;
    return e.lblCnt;
}

void emitLbl(ref EmitCtx e, int lbl) {
    sbStr(e.bodyBuf, ".L");
    sbInt(e.bodyBuf, cast(long)lbl);
    sbStr(e.bodyBuf, ":\n");
    e.terminated = false;
}

void ensureLive(ref EmitCtx e) {
    if (e.terminated) {
        int dead = freshLbl(e);
        emitLbl(e, dead);
    }
}

const(char)* pirScalarTy(int tid) {
    if (tid <= 0) return "i64";
    tid = unwrapEnumType(tid);
    int k = g_types[tid].kind;
    switch (k) {
        case TY_VOID, TY_NORETURN:          return "void";
        case TY_BOOL, TY_I8, TY_U8, TY_CHAR: return "i8";
        case TY_I16, TY_U16, TY_WCHAR:      return "i16";
        case TY_I32, TY_U32, TY_DCHAR:      return "i32";
        case TY_I64, TY_U64:                return "i64";
        case TY_F32:                        return "f32";
        case TY_F64:                        return "f64";
        default:                            return "ptr";
    }
}

int pirIntBits(int tid) {
    tid = unwrapEnumType(tid);
    if (tid <= 0) return 64;
    int k = g_types[tid].kind;
    if (k == TypeKind.TY_BOOL || k == TypeKind.TY_I8 || k == TypeKind.TY_U8 || k == TypeKind.TY_CHAR) return 8;
    if (k == TypeKind.TY_I16 || k == TypeKind.TY_U16 || k == TypeKind.TY_WCHAR) return 16;
    if (k == TypeKind.TY_I32 || k == TypeKind.TY_U32 || k == TypeKind.TY_DCHAR) return 32;
    return 64;
}

// =========================================================================
// Escaped PIR String Constant Emission
// =========================================================================

void sbPirEscapedBytes(ref StrBuf sb, const(char)* s, long n) {
    sbChar(sb, '"');
    for (long i = 0; i < n; i++) {
        ubyte c = cast(ubyte)s[i];
        if (c == '"')       sbStr(sb, "\\\"");
        else if (c == '\\') sbStr(sb, "\\\\");
        else if (c == 10)   sbStr(sb, "\\n");
        else if (c == 13)   sbStr(sb, "\\r");
        else if (c == 9)    sbStr(sb, "\\t");
        else if (c >= 32 && c < 127) sbChar(sb, c);
        else {
            char[8] hx;
            snprintf(&hx[0], 8, "\\x%02x", cast(int)c);
            sbStr(sb, &hx[0]);
        }
    }
    sbChar(sb, '"');
}

int emitStrDataGlobal(ref EmitCtx e, const(char)* s, long n) {
    e.strCnt += 1;
    int id = e.strCnt;
    sbStr(e.dataBuf, "@__d_str_");
    sbInt(e.dataBuf, cast(long)id);
    sbStr(e.dataBuf, " = data align 1 { ");
    if (n > 0) {
        sbPirEscapedBytes(e.dataBuf, s, n);
        sbStr(e.dataBuf, ", ");
    }
    sbStr(e.dataBuf, "i8 0 }\n");
    return id;
}

// =========================================================================
// Extern Function & Indirect Call Signature Deduplication
// =========================================================================

bool hasEmittedExtern(int nameOff) {
    if (nameOff <= 0) return false;
    nameOff = spIntern(spAt(nameOff));
    for (int i = 0; i < g_n_emitted_externs; i++) {
        if (g_emitted_externs[i] == nameOff) return true;
    }
    return false;
}

void markEmittedExtern(int nameOff) {
    if (nameOff <= 0) return;
    nameOff = spIntern(spAt(nameOff));
    if (hasEmittedExtern(nameOff)) return;
    if (g_n_emitted_externs >= g_cap_emitted_externs) {
        int ncap = g_cap_emitted_externs * 2;
        g_emitted_externs = cast(int*)realloc(g_emitted_externs, cast(size_t)(ncap * int.sizeof));
        g_cap_emitted_externs = ncap;
    }
    g_emitted_externs[g_n_emitted_externs] = nameOff;
    g_n_emitted_externs += 1;
}

void ensureRtExtern(ref EmitCtx e, const(char)* name, const(char)* declLine) {
    int id = spIntern(name);
    if (hasEmittedExtern(id)) return;
    markEmittedExtern(id);
    sbStr(e.externsBuf, declLine);
    sbNl(e.externsBuf);
}

int internSig(ref EmitCtx e, const(char)* sigText) {
    int k = spIntern(sigText);
    for (int i = 0; i < g_n_sig_keys; i++) {
        if (g_sig_keys[i] == k) return i + 1;
    }
    if (g_n_sig_keys >= g_cap_sig_keys) {
        int ncap = g_cap_sig_keys * 2;
        g_sig_keys = cast(int*)realloc(g_sig_keys, cast(size_t)(ncap * int.sizeof));
        g_cap_sig_keys = ncap;
    }
    int idx = g_n_sig_keys;
    g_sig_keys[idx] = k;
    g_n_sig_keys += 1;
    sbStr(e.sigsBuf, "sig @__sig_");
    sbInt(e.sigsBuf, cast(long)(idx + 1));
    sbStr(e.sigsBuf, " = ");
    sbStr(e.sigsBuf, sigText);
    sbNl(e.sigsBuf);
    return idx + 1;
}

// =========================================================================
// Value Coercion & Alloca Helpers
// =========================================================================

int emitAllocaBytes(ref EmitCtx e, long sz, int al) {
    if (sz <= 0) sz = 1;
    if (al < 1) al = 1;
    int r = freshReg(e);
    sbStr(e.entryBuf, "    ");
    sbReg(e.entryBuf, r);
    sbStr(e.entryBuf, " = alloca [");
    sbInt(e.entryBuf, sz);
    sbStr(e.entryBuf, " x i8], align ");
    sbInt(e.entryBuf, cast(long)al);
    sbNl(e.entryBuf);
    return r;
}

int emitAllocaScalar(ref EmitCtx e, int tid) {
    int r = freshReg(e);
    if (tid <= 0 || tid == g_ty_void || tid == g_ty_noreturn) tid = g_ty_i64;
    const(char)* st = pirScalarTy(tid);
    int al = (g_types[tid].alignBytes > 0) ? g_types[tid].alignBytes : 8;
    sbStr(e.entryBuf, "    ");
    sbReg(e.entryBuf, r);
    sbStr(e.entryBuf, " = alloca ");
    sbStr(e.entryBuf, st);
    sbStr(e.entryBuf, ", align ");
    sbInt(e.entryBuf, cast(long)al);
    sbNl(e.entryBuf);
    return r;
}

void emitZeroMem(ref EmitCtx e, int ptrReg, long sz, int al) {
    if (sz <= 0) return;
    if (al < 1) al = 1;
    sbStr(e.bodyBuf, "    memset ");
    sbReg(e.bodyBuf, ptrReg);
    sbStr(e.bodyBuf, ", 0, ");
    sbInt(e.bodyBuf, sz);
    sbStr(e.bodyBuf, ", align ");
    sbInt(e.bodyBuf, cast(long)al);
    sbNl(e.bodyBuf);
}

void emitCopyMem(ref EmitCtx e, int dstReg, int srcReg, long sz, int al) {
    if (sz <= 0) return;
    if (al < 1) al = 1;
    sbStr(e.bodyBuf, "    memcpy ");
    sbReg(e.bodyBuf, dstReg);
    sbStr(e.bodyBuf, ", ");
    sbReg(e.bodyBuf, srcReg);
    sbStr(e.bodyBuf, ", ");
    sbInt(e.bodyBuf, sz);
    sbStr(e.bodyBuf, ", align ");
    sbInt(e.bodyBuf, cast(long)al);
    sbNl(e.bodyBuf);
}

int emitConstInt(ref EmitCtx e, int tid, long val) {
    if (tid <= 0 || tid == g_ty_void || tid == g_ty_noreturn) tid = g_ty_i64;
    if (isPointerLikeType(tid)) return emitConstNull(e);
    if (isFloatType(tid)) return emitConstFloat(e, tid, cast(double)val);
    int bits = pirIntBits(tid);
    if (bits == 8) val = val & 0xFFL;
    else if (bits == 16) val = val & 0xFFFFL;
    else if (bits == 32) val = cast(long)(cast(int)val);
    int r = freshReg(e);
    sbStr(e.bodyBuf, "    ");
    sbReg(e.bodyBuf, r);
    sbStr(e.bodyBuf, " = const.");
    sbStr(e.bodyBuf, pirScalarTy(tid));
    sbChar(e.bodyBuf, ' ');
    sbInt(e.bodyBuf, val);
    sbNl(e.bodyBuf);
    return r;
}

int emitConstNull(ref EmitCtx e) {
    int r = freshReg(e);
    sbStr(e.bodyBuf, "    ");
    sbReg(e.bodyBuf, r);
    sbStr(e.bodyBuf, " = const.ptr null\n");
    return r;
}

int emitConstFloat(ref EmitCtx e, int tid, double val) {
    int r = freshReg(e);
    char[64] tmp;
    snprintf(&tmp[0], 64, "%.17g", val);
    // Ensure it has a '.' or 'e' for PIR float literal
    bool hasDot = false;
    for (int i = 0; tmp[i] != 0; i++) {
        if (tmp[i] == '.' || tmp[i] == 'e' || tmp[i] == 'E') { hasDot = true; break; }
    }
    sbStr(e.bodyBuf, "    ");
    sbReg(e.bodyBuf, r);
    sbStr(e.bodyBuf, " = const.");
    sbStr(e.bodyBuf, (tid == g_ty_f32) ? "f32 " : "f64 ");
    sbStr(e.bodyBuf, &tmp[0]);
    if (!hasDot) sbStr(e.bodyBuf, ".0");
    sbNl(e.bodyBuf);
    return r;
}

int emitCoerce(ref EmitCtx e, PirVal v, int dstTy) {
    if (dstTy <= 0 || dstTy == g_ty_void) return v.reg;
    int srcTy = v.typeId;
    if (srcTy <= 0) srcTy = g_ty_i64;
    if (v.reg <= 0) {
        if (isPointerLikeType(dstTy)) return emitConstNull(e);
        if (isFloatType(dstTy)) return emitConstFloat(e, dstTy, 0.0);
        return emitConstInt(e, dstTy, 0);
    }

    int su = unwrapEnumType(srcTy);
    int du = unwrapEnumType(dstTy);
    // If v is an aggregate address (isAddr), never confuse its ptr register with an int/float scalar!
    if (v.isAddr && !isPointerLikeType(du) && du != g_ty_bool) {
        if (g_types[su].kind == TypeKind.TY_SLICE) {
            // Coercing slice to int -> load .length
            int lreg = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, lreg);
            sbStr(e.bodyBuf, " = load.i64 "); sbReg(e.bodyBuf, v.reg); sbStr(e.bodyBuf, ", align 8\n");
            PirVal lv; lv.reg = lreg; lv.typeId = g_ty_u64; lv.isAddr = false;
            return emitCoerce(e, lv, du);
        }
        PirVal pv; pv.reg = v.reg; pv.typeId = g_ty_voidptr; pv.isAddr = false;
        return emitCoerce(e, pv, du);
    }
    if (su == du) return v.reg;

    // To bool
    if (du == g_ty_bool) {
        int r = freshReg(e);
        if (isPointerLikeType(su)) {
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
            sbStr(e.bodyBuf, " = cmp_ne.ptr "); sbReg(e.bodyBuf, v.reg); sbStr(e.bodyBuf, ", null\n");
            return r;
        }
        if (g_types[su].kind == TypeKind.TY_SLICE && v.isAddr) {
            int pslot = emitPtrOffset(e, v.reg, 8);
            int preg = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, preg);
            sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, pslot); sbStr(e.bodyBuf, ", align 8\n");
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
            sbStr(e.bodyBuf, " = cmp_ne.ptr "); sbReg(e.bodyBuf, preg); sbStr(e.bodyBuf, ", null\n");
            return r;
        }
        if (g_types[su].kind == TypeKind.TY_DELEGATE && v.isAddr) {
            int fps = emitPtrOffset(e, v.reg, 8);
            int fp = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, fp);
            sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, fps); sbStr(e.bodyBuf, ", align 8\n");
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
            sbStr(e.bodyBuf, " = cmp_ne.ptr "); sbReg(e.bodyBuf, fp); sbStr(e.bodyBuf, ", null\n");
            return r;
        }
        if (isFloatType(su)) {
            int z = emitConstFloat(e, su, 0.0);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
            sbStr(e.bodyBuf, " = fcmp_one."); sbStr(e.bodyBuf, pirScalarTy(su));
            sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, v.reg); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, z); sbNl(e.bodyBuf);
            return r;
        }
        if (isIntType(su)) {
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
            sbStr(e.bodyBuf, " = cmp_ne."); sbStr(e.bodyBuf, pirScalarTy(su));
            sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, v.reg); sbStr(e.bodyBuf, ", 0\n");
            return r;
        }
        return emitConstInt(e, g_ty_bool, 1);
    }

    // Slice -> Ptr (e.g. string literal passed to const(char)* C parameter!)
    if (g_types[su].kind == TypeKind.TY_SLICE && isPointerLikeType(du) && v.isAddr) {
        int ps = emitPtrOffset(e, v.reg, 8);
        int pr = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, pr);
        sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, ps); sbStr(e.bodyBuf, ", align 8\n");
        return pr;
    }

    // Ptr <-> Ptr (no-op in untyped PIR ptr!)
    if (isPointerLikeType(su) && isPointerLikeType(du)) {
        return v.reg;
    }

    // Ptr <-> Int
    if (isPointerLikeType(su) && isIntType(du)) {
        int r = freshReg(e);
        int db = pirIntBits(du);
        if (db < 32) {
            int r64 = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r64);
            sbStr(e.bodyBuf, " = ptrtoint.i64 "); sbReg(e.bodyBuf, v.reg); sbNl(e.bodyBuf);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
            sbStr(e.bodyBuf, " = trunc."); sbStr(e.bodyBuf, pirScalarTy(du));
            sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, r64); sbNl(e.bodyBuf);
            return r;
        }
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
        sbStr(e.bodyBuf, " = ptrtoint."); sbStr(e.bodyBuf, pirScalarTy(du));
        sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, v.reg); sbNl(e.bodyBuf);
        return r;
    }
    if (isIntType(su) && isPointerLikeType(du)) {
        int ir = v.reg;
        if (pirIntBits(su) < 64) {
            PirVal pv; pv.reg = ir; pv.typeId = su; pv.isAddr = false;
            ir = emitCoerce(e, pv, g_ty_u64);
        }
        int r = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
        sbStr(e.bodyBuf, " = inttoptr.ptr "); sbReg(e.bodyBuf, ir); sbNl(e.bodyBuf);
        return r;
    }

    // Int <-> Int
    if (isIntType(su) && isIntType(du)) {
        int sb = pirIntBits(su);
        int db = pirIntBits(du);
        if (sb == db) return v.reg;
        int r = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
        if (db < sb) {
            sbStr(e.bodyBuf, " = trunc."); sbStr(e.bodyBuf, pirScalarTy(du));
        } else if (isUnsignedType(su)) {
            sbStr(e.bodyBuf, " = zext."); sbStr(e.bodyBuf, pirScalarTy(du));
        } else {
            sbStr(e.bodyBuf, " = sext."); sbStr(e.bodyBuf, pirScalarTy(du));
        }
        sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, v.reg); sbNl(e.bodyBuf);
        return r;
    }

    // Int <-> Float
    if (isIntType(su) && isFloatType(du)) {
        int r = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
        sbStr(e.bodyBuf, isUnsignedType(su) ? " = uitofp." : " = sitofp.");
        sbStr(e.bodyBuf, pirScalarTy(du));
        sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, v.reg); sbNl(e.bodyBuf);
        return r;
    }
    if (isFloatType(su) && isIntType(du)) {
        int r = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
        sbStr(e.bodyBuf, isUnsignedType(du) ? " = fptoui." : " = fptosi.");
        sbStr(e.bodyBuf, pirScalarTy(du));
        sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, v.reg); sbStr(e.bodyBuf, " [sat]\n");
        return r;
    }
    if (isFloatType(su) && isFloatType(du)) {
        int r = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
        sbStr(e.bodyBuf, (du == g_ty_f64) ? " = fpext.f64 " : " = fptrunc.f32 ");
        sbReg(e.bodyBuf, v.reg); sbNl(e.bodyBuf);
        return r;
    }
    if (isPointerLikeType(su) && isFloatType(du)) {
        return emitConstFloat(e, du, 0.0);
    }
    if (isFloatType(su) && isPointerLikeType(du)) {
        return emitConstNull(e);
    }
    if (strcmp(pirScalarTy(su), pirScalarTy(du)) != 0) {
        if (isPointerLikeType(du)) return emitConstNull(e);
        if (isFloatType(du)) return emitConstFloat(e, du, 0.0);
        return emitConstInt(e, du, 0);
    }
    return v.reg;
}

int ensureSliceAddr(ref EmitCtx e, PirVal sv) {
    if (sv.reg > 0 && (sv.isAddr || isPointerLikeType(sv.typeId))) return sv.reg;
    int z = emitAllocaBytes(e, 16, 8);
    emitZeroMem(e, z, 16, 8);
    return z;
}

// =========================================================================
// Expression & LValue Emission
// =========================================================================

PirVal emitExpr(ref EmitCtx e, int nodeId, int scopeId);
int emitLValue(ref EmitCtx e, int nodeId, int scopeId, ref int outType);
void emitStmt(ref EmitCtx e, int nodeId, int scopeId);

int symFuncOwner(int sym) {
    if (sym <= 0) return 0;
    int sc = g_syms[sym].scopeId;
    int guard = 0;
    while (sc > 0 && guard < 64) {
        if (g_scopes[sc].isFuncScope) return g_scopes[sc].ownerSym;
        sc = g_scopes[sc].parent;
        guard += 1;
    }
    return 0;
}

void ensureCapGlobal(ref EmitCtx e, int sym) {
    char[64] nm;
    snprintf(&nm[0], 64, "__d_cap_%d", sym);
    int id = spIntern(&nm[0]);
    if (hasEmittedExtern(id)) return;
    markEmittedExtern(id);
    sbStr(e.dataBuf, "@"); sbStr(e.dataBuf, &nm[0]);
    sbStr(e.dataBuf, " = global ptr = null, align 8\n");
}

bool astHasNestedFuncOrLambda(int nodeId, int depth) {
    if (nodeId <= 0 || depth > 48) return false;
    int k = g_nodes[nodeId].kind;
    if (k == NodeKind.NK_FUNC || k == NodeKind.NK_LAMBDA) return true;
    if (k == NodeKind.NK_FOREACH && g_nodes[nodeId].c == 0) return true;
    if (g_nodes[nodeId].a > 0 && astHasNestedFuncOrLambda(g_nodes[nodeId].a, depth + 1)) return true;
    if (g_nodes[nodeId].b > 0 && astHasNestedFuncOrLambda(g_nodes[nodeId].b, depth + 1)) return true;
    if (g_nodes[nodeId].c > 0 && astHasNestedFuncOrLambda(g_nodes[nodeId].c, depth + 1)) return true;
    if (g_nodes[nodeId].d > 0 && astHasNestedFuncOrLambda(g_nodes[nodeId].d, depth + 1)) return true;
    int ks = g_nodes[nodeId].kidsStart;
    int kl = g_nodes[nodeId].kidsLen;
    for (int i = 0; i < kl; i++) {
        if (astHasNestedFuncOrLambda(g_kids[ks + i], depth + 1)) return true;
    }
    return false;
}

void registerCapturedLocal(ref EmitCtx e, int sym, int slotReg) {
    if (!e.curFnHasNested || sym <= 0 || slotReg <= 0) return;
    ensureCapGlobal(e, sym);
    int capAddr = freshReg(e);
    sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, capAddr);
    sbStr(e.bodyBuf, " = addr @__d_cap_"); sbInt(e.bodyBuf, cast(long)sym); sbNl(e.bodyBuf);
    if (e.nSavedCaps < 256) {
        int saveSlot = emitAllocaScalar(e, g_ty_voidptr);
        int oldVal = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, oldVal);
        sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, capAddr); sbStr(e.bodyBuf, ", align 8\n");
        sbStr(e.bodyBuf, "    store.ptr "); sbReg(e.bodyBuf, oldVal);
        sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, saveSlot); sbStr(e.bodyBuf, ", align 8\n");
        e.savedCapSyms[e.nSavedCaps] = sym;
        e.savedCapSlots[e.nSavedCaps] = saveSlot;
        e.nSavedCaps += 1;
    }
    sbStr(e.bodyBuf, "    store.ptr "); sbReg(e.bodyBuf, slotReg);
    sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, capAddr); sbStr(e.bodyBuf, ", align 8\n");
}

void restoreSavedCapsDownTo(ref EmitCtx e, int base) {
    for (int i = e.nSavedCaps - 1; i >= base; i--) {
        int oldVal = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, oldVal);
        sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, e.savedCapSlots[i]); sbStr(e.bodyBuf, ", align 8\n");
        int capAddr = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, capAddr);
        sbStr(e.bodyBuf, " = addr @__d_cap_"); sbInt(e.bodyBuf, cast(long)e.savedCapSyms[i]); sbNl(e.bodyBuf);
        sbStr(e.bodyBuf, "    store.ptr "); sbReg(e.bodyBuf, oldVal);
        sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, capAddr); sbStr(e.bodyBuf, ", align 8\n");
    }
}

void restoreSavedCaps(ref EmitCtx e) {
    restoreSavedCapsDownTo(e, 0);
}

bool funcReturnsByRef(int fnSym) {
    if (fnSym <= 0) return false;
    return (g_syms[fnSym].flags & AttrFlags.AF_REF) != 0;
}

void emitInitToAddr(ref EmitCtx e, int dstAddr, int initNode, int dstTy, int scopeId);

void emitInitStructDefaults(ref EmitCtx e, int basePtr, int aggSym, int scopeId, int depth) {
    if (aggSym <= 0 || basePtr <= 0 || depth > 16) return;
    if (g_syms[aggSym].kind == SymKind.SK_CLASS && g_syms[aggSym].baseSym > 0) {
        emitInitStructDefaults(e, basePtr, g_syms[aggSym].baseSym, scopeId, depth + 1);
    }
    int ownSc = g_syms[aggSym].ownScope;
    if (ownSc <= 0) return;
    int cur = g_scopes[ownSc].firstSym;
    while (cur > 0) {
        if (g_syms[cur].kind == SymKind.SK_FIELD) {
            int fnode = g_syms[cur].nodeId;
            int fty = g_syms[cur].typeId;
            int fptr = emitPtrOffset(e, basePtr, g_syms[cur].offset);
            if (fnode > 0 && g_nodes[fnode].b > 0 && g_nodes[g_nodes[fnode].b].kind != NodeKind.NK_VOID_INIT) {
                emitInitToAddr(e, fptr, g_nodes[fnode].b, fty, ownSc);
            } else if (fty > 0 && g_types[fty].kind == TypeKind.TY_STRUCT && g_types[fty].sym > 0 && g_types[fty].sym != aggSym) {
                emitInitStructDefaults(e, fptr, g_types[fty].sym, scopeId, depth + 1);
            }
        }
        cur = g_syms[cur].nextInScope;
    }
}

void emitInitToAddr(ref EmitCtx e, int dstAddr, int initNode, int dstTy, int scopeId) {
    if (initNode <= 0 || dstAddr <= 0 || dstTy <= 0 || dstTy == g_ty_void) return;
    int ik = g_nodes[initNode].kind;
    if (ik == NodeKind.NK_VOID_INIT) return;

    if (ik == NodeKind.NK_CALL && g_nodes[initNode].a > 0 &&
        g_nodes[g_nodes[initNode].a].kind == NodeKind.NK_LAMBDA) {
        // IIFE initializer `T x = () { ... }();` — supply expected return type `dstTy`!
        hoistLambdaSym(g_nodes[initNode].a, scopeId, dstTy, 0);
    }

    // Static array initializer: `[e0, e1, ...]` or `[k0: v0, k1: v1, ...]` or scalar broadcast `T[N] a = x;`
    if (g_types[dstTy].kind == TypeKind.TY_SARRAY) {
        int elemTy = g_types[dstTy].elem;
        long arrLen = g_types[dstTy].arrLen;
        long esz = (elemTy > 0 && g_types[elemTy].size > 0) ? g_types[elemTy].size : 1;
        emitZeroMem(e, dstAddr, g_types[dstTy].size, g_types[dstTy].alignBytes);
        if (ik == NodeKind.NK_ARRAY_LIT) {
            int ks = g_nodes[initNode].kidsStart;
            int kl = g_nodes[initNode].kidsLen;
            for (int i = 0; i < kl; i++) {
                int item = g_kids[ks + i];
                if (g_nodes[item].kind == NodeKind.NK_KEY_VAL) {
                    PirVal kv = emitExpr(e, g_nodes[item].a, scopeId);
                    int k64 = emitCoerce(e, kv, g_ty_i64);
                    int ep = emitPtrOffsetReg(e, dstAddr, k64, esz);
                    emitInitToAddr(e, ep, g_nodes[item].b, elemTy, scopeId);
                } else {
                    int ep = emitPtrOffset(e, dstAddr, cast(long)i * esz);
                    emitInitToAddr(e, ep, item, elemTy, scopeId);
                }
            }
            return;
        }
        // Evaluate initializer expression (could be IIFE returning TY_SARRAY, another TY_SARRAY, or scalar broadcast)
        PirVal v = emitExpr(e, initNode, scopeId);
        if (v.isAddr && v.reg > 0 && v.typeId > 0 && g_types[v.typeId].kind == TypeKind.TY_SARRAY) {
            emitCopyMem(e, dstAddr, v.reg, g_types[dstTy].size, g_types[dstTy].alignBytes);
            return;
        }
        if (!v.isAddr) {
            if (arrLen <= 8) {
                for (long i = 0; i < arrLen; i++) {
                    int ep = emitPtrOffset(e, dstAddr, i * esz);
                    emitStoreToAddr(e, ep, v, elemTy);
                }
            } else {
                int idxSlot = emitAllocaScalar(e, g_ty_i64);
                int z = emitConstInt(e, g_ty_i64, 0);
                sbStr(e.bodyBuf, "    store.i64 "); sbReg(e.bodyBuf, z); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, idxSlot); sbStr(e.bodyBuf, ", align 8\n");
                int hLbl = freshLbl(e); int bLbl = freshLbl(e); int eLbl = freshLbl(e);
                sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)hLbl); sbNl(e.bodyBuf);
                emitLbl(e, hLbl);
                int ci = freshReg(e); sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, ci); sbStr(e.bodyBuf, " = load.i64 "); sbReg(e.bodyBuf, idxSlot); sbStr(e.bodyBuf, ", align 8\n");
                int cmp = freshReg(e); sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, cmp); sbStr(e.bodyBuf, " = cmp_lt_s.i64 "); sbReg(e.bodyBuf, ci); sbStr(e.bodyBuf, ", "); sbInt(e.bodyBuf, arrLen); sbNl(e.bodyBuf);
                sbStr(e.bodyBuf, "    br "); sbReg(e.bodyBuf, cmp); sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)bLbl); sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)eLbl); sbNl(e.bodyBuf);
                emitLbl(e, bLbl);
                int ep = emitPtrOffsetReg(e, dstAddr, ci, esz);
                emitStoreToAddr(e, ep, v, elemTy);
                int ni = freshReg(e); sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, ni); sbStr(e.bodyBuf, " = add.i64 "); sbReg(e.bodyBuf, ci); sbStr(e.bodyBuf, ", 1 [wrap]\n");
                sbStr(e.bodyBuf, "    store.i64 "); sbReg(e.bodyBuf, ni); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, idxSlot); sbStr(e.bodyBuf, ", align 8\n");
                sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)hLbl); sbNl(e.bodyBuf);
                emitLbl(e, eLbl);
            }
            return;
        }
        emitStoreToAddr(e, dstAddr, v, dstTy);
        return;
    }

    // Struct literal `{ field: val, ... }` or `{ v0, v1, ... }`
    if (ik == NodeKind.NK_STRUCT_LIT && g_types[dstTy].kind == TypeKind.TY_STRUCT && g_types[dstTy].sym > 0) {
        int stSym = g_types[dstTy].sym;
        layoutStructOrUnion(stSym);
        emitZeroMem(e, dstAddr, g_types[dstTy].size, g_types[dstTy].alignBytes);
        emitInitStructDefaults(e, dstAddr, stSym, scopeId, 0);
        int ks = g_nodes[initNode].kidsStart;
        int kl = g_nodes[initNode].kidsLen;
        int curField = g_scopes[g_syms[stSym].ownScope].firstSym;
        for (int i = 0; i < kl; i++) {
            int item = g_kids[ks + i];
            if (g_nodes[item].kind == NodeKind.NK_KEY_VAL) {
                int fname = g_nodes[g_nodes[item].a].name;
                int fsym = scopeLookupLocal(g_syms[stSym].ownScope, fname);
                if (fsym > 0 && g_syms[fsym].kind == SymKind.SK_FIELD) {
                    int fp = emitPtrOffset(e, dstAddr, g_syms[fsym].offset);
                    emitInitToAddr(e, fp, g_nodes[item].b, g_syms[fsym].typeId, scopeId);
                }
            } else {
                while (curField > 0 && g_syms[curField].kind != SymKind.SK_FIELD) curField = g_syms[curField].nextInScope;
                if (curField > 0) {
                    int fp = emitPtrOffset(e, dstAddr, g_syms[curField].offset);
                    emitInitToAddr(e, fp, item, g_syms[curField].typeId, scopeId);
                    curField = g_syms[curField].nextInScope;
                }
            }
        }
        return;
    }

    PirVal v = emitExpr(e, initNode, scopeId);
    emitStoreToAddr(e, dstAddr, v, dstTy);
}

int emitPtrOffset(ref EmitCtx e, int baseReg, long byteOff) {
    if (baseReg <= 0) baseReg = emitConstNull(e);
    if (byteOff == 0) return baseReg;
    int r = freshReg(e);
    sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
    sbStr(e.bodyBuf, " = ptr_add.i64 "); sbReg(e.bodyBuf, baseReg);
    sbStr(e.bodyBuf, ", "); sbInt(e.bodyBuf, byteOff); sbNl(e.bodyBuf);
    return r;
}

int emitPtrOffsetReg(ref EmitCtx e, int baseReg, int idxReg, long elemSz) {
    if (baseReg <= 0) baseReg = emitConstNull(e);
    if (idxReg <= 0) idxReg = emitConstInt(e, g_ty_i64, 0);
    int offReg = idxReg;
    if (elemSz != 1) {
        offReg = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, offReg);
        sbStr(e.bodyBuf, " = mul.i64 "); sbReg(e.bodyBuf, idxReg);
        sbStr(e.bodyBuf, ", "); sbInt(e.bodyBuf, elemSz); sbStr(e.bodyBuf, " [wrap]\n");
    }
    int r = freshReg(e);
    sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
    sbStr(e.bodyBuf, " = ptr_add.i64 "); sbReg(e.bodyBuf, baseReg);
    sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, offReg); sbNl(e.bodyBuf);
    return r;
}

PirVal emitLoadFromAddr(ref EmitCtx e, int addrReg, int tid) {
    PirVal v;
    v.typeId = tid;
    if (addrReg <= 0) addrReg = emitConstNull(e);
    if (isAggValueType(tid)) {
        v.reg = addrReg;
        v.isAddr = true;
        return v;
    }
    if (tid == g_ty_void) {
        v.reg = -1; v.isAddr = false; return v;
    }
    int r = freshReg(e);
    int al = (tid > 0 && g_types[tid].alignBytes > 0) ? g_types[tid].alignBytes : 8;
    sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
    sbStr(e.bodyBuf, " = load."); sbStr(e.bodyBuf, pirScalarTy(tid));
    sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, addrReg);
    sbStr(e.bodyBuf, ", align "); sbInt(e.bodyBuf, cast(long)al); sbNl(e.bodyBuf);
    v.reg = r;
    v.isAddr = false;
    return v;
}

void emitStoreToAddr(ref EmitCtx e, int dstAddr, PirVal val, int dstTy) {
    if (dstTy <= 0 || dstTy == g_ty_void) return;
    if (dstAddr <= 0) return;
    if (isAggValueType(dstTy)) {
        long sz = g_types[dstTy].size;
        int al = g_types[dstTy].alignBytes;
        if (g_types[dstTy].kind == TypeKind.TY_SLICE &&
            val.typeId > 0 && g_types[val.typeId].kind == TypeKind.TY_SARRAY && val.reg > 0) {
            // Static array `T[N]` implicitly decays to slice `T[]` = `{ N, &arr[0] }`!
            int lr = emitConstInt(e, g_ty_u64, g_types[val.typeId].arrLen);
            sbStr(e.bodyBuf, "    store.i64 "); sbReg(e.bodyBuf, lr);
            sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, dstAddr); sbStr(e.bodyBuf, ", align 8\n");
            int ps = emitPtrOffset(e, dstAddr, 8);
            sbStr(e.bodyBuf, "    store.ptr "); sbReg(e.bodyBuf, val.reg);
            sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, ps); sbStr(e.bodyBuf, ", align 8\n");
            return;
        }
        if (val.isAddr && val.reg > 0) {
            emitCopyMem(e, dstAddr, val.reg, sz, al);
        } else if (g_types[dstTy].kind == TypeKind.TY_DELEGATE && val.reg > 0) {
            // Storing raw function pointer (`&nestedFn`) into delegate `{ ctx=null, funcptr }`
            int np = emitConstNull(e);
            sbStr(e.bodyBuf, "    store.ptr "); sbReg(e.bodyBuf, np);
            sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, dstAddr); sbStr(e.bodyBuf, ", align 8\n");
            int fps = emitPtrOffset(e, dstAddr, 8);
            sbStr(e.bodyBuf, "    store.ptr "); sbReg(e.bodyBuf, val.reg);
            sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, fps); sbStr(e.bodyBuf, ", align 8\n");
        } else {
            emitZeroMem(e, dstAddr, sz, al);
        }
        return;
    }
    int cr = emitCoerce(e, val, dstTy);
    int al = (g_types[dstTy].alignBytes > 0) ? g_types[dstTy].alignBytes : 8;
    sbStr(e.bodyBuf, "    store."); sbStr(e.bodyBuf, pirScalarTy(dstTy));
    sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, cr);
    sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, dstAddr);
    sbStr(e.bodyBuf, ", align "); sbInt(e.bodyBuf, cast(long)al); sbNl(e.bodyBuf);
}

int emitMakeSliceSlot(ref EmitCtx e, int lenReg, int ptrReg) {
    if (lenReg <= 0) lenReg = emitConstInt(e, g_ty_u64, 0);
    if (ptrReg <= 0) ptrReg = emitConstNull(e);
    int slot = emitAllocaBytes(e, 16, 8);
    sbStr(e.bodyBuf, "    store.i64 "); sbReg(e.bodyBuf, lenReg);
    sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, slot); sbStr(e.bodyBuf, ", align 8\n");
    int pslot = emitPtrOffset(e, slot, 8);
    sbStr(e.bodyBuf, "    store.ptr "); sbReg(e.bodyBuf, ptrReg);
    sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, pslot); sbStr(e.bodyBuf, ", align 8\n");
    return slot;
}

int emitLoadCurrentThis(ref EmitCtx e, int scopeId) {
    if (e.curThisReg > 0) return e.curThisReg;
    int tsym = scopeLookup(scopeId, spIntern("this"));
    if (tsym > 0 && g_syms[tsym].localSlot > 0) {
        ensureCapGlobal(e, tsym);
        int capAddr = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, capAddr);
        sbStr(e.bodyBuf, " = addr @__d_cap_"); sbInt(e.bodyBuf, cast(long)tsym); sbNl(e.bodyBuf);
        int slotPtr = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, slotPtr);
        sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, capAddr); sbStr(e.bodyBuf, ", align 8\n");
        int thisPtr = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, thisPtr);
        sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, slotPtr); sbStr(e.bodyBuf, ", align 8\n");
        return thisPtr;
    }
    return 0;
}

void emitAAKeyOps(ref EmitCtx e, int keyTy, int scopeId, ref int outHReg, ref int outEReg) {
    outHReg = emitConstNull(e);
    outEReg = emitConstNull(e);
    if (keyTy <= 0 || g_types[keyTy].kind != TypeKind.TY_STRUCT || g_types[keyTy].sym <= 0) return;
    int stSym = g_types[keyTy].sym;
    int hSym = unwrapAliasSym(lookupMemberSym(keyTy, spIntern("toHash"), scopeId));
    int eqSym = unwrapAliasSym(lookupMemberSym(keyTy, spIntern("opEquals"), scopeId));
    if (hSym <= 0 || g_syms[hSym].kind != SymKind.SK_FUNC || g_syms[hSym].mangled == 0) return;
    if (eqSym <= 0 || g_syms[eqSym].kind != SymKind.SK_FUNC || g_syms[eqSym].mangled == 0) return;
    StrBuf hnb; sbInit(hnb); sbStr(hnb, "__d_aahash_"); sbInt(hnb, cast(long)stSym);
    int hNameOff = spInternN(hnb.data, hnb.len);
    StrBuf enb; sbInit(enb); sbStr(enb, "__d_aaeq_"); sbInt(enb, cast(long)stSym);
    int eNameOff = spInternN(enb.data, enb.len);
    if (!hasEmittedFuncName(hNameOff)) {
        markEmittedFuncName(hNameOff);
        sbStr(e.initBuf, "\nfunc @"); sbStr(e.initBuf, spAt(hNameOff));
        sbStr(e.initBuf, "(%p: ptr) -> i64 cc \"c\" {\n.entry:\n");
        sbStr(e.initBuf, "    %r = call @"); sbStr(e.initBuf, spAt(g_syms[hSym].mangled));
        sbStr(e.initBuf, "(%p)\n    ret %r\n}\n");
    }
    if (!hasEmittedFuncName(eNameOff)) {
        markEmittedFuncName(eNameOff);
        sbStr(e.initBuf, "\nfunc @"); sbStr(e.initBuf, spAt(eNameOff));
        sbStr(e.initBuf, "(%a: ptr, %b: ptr) -> i32 cc \"c\" {\n.entry:\n");
        sbStr(e.initBuf, "    %r = call @"); sbStr(e.initBuf, spAt(g_syms[eqSym].mangled));
        sbStr(e.initBuf, "(%a, %b)\n    %z = zext.i32 %r\n    ret %z\n}\n");
    }
    outHReg = freshReg(e);
    sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, outHReg);
    sbStr(e.bodyBuf, " = addr @"); sbStr(e.bodyBuf, spAt(hNameOff)); sbNl(e.bodyBuf);
    outEReg = freshReg(e);
    sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, outEReg);
    sbStr(e.bodyBuf, " = addr @"); sbStr(e.bodyBuf, spAt(eNameOff)); sbNl(e.bodyBuf);
}

int emitLValue(ref EmitCtx e, int nodeId, int scopeId, ref int outType) {
    if (nodeId <= 0) { outType = g_ty_i64; return emitConstNull(e); }
    int k = g_nodes[nodeId].kind;

    if (k == NodeKind.NK_CAST && g_nodes[nodeId].a == 0) {
        return emitLValue(e, g_nodes[nodeId].b, scopeId, outType);
    }

    if (k == NodeKind.NK_THIS_EXPR) {
        int ow = (e.curFuncSym > 0) ? g_syms[e.curFuncSym].ownerSym : 0;
        if (ow > 0 && (g_syms[ow].kind == SymKind.SK_STRUCT || g_syms[ow].kind == SymKind.SK_UNION)) {
            outType = g_syms[ow].typeId;
            return (e.curThisReg > 0) ? e.curThisReg : emitConstNull(e);
        }
        int et = emitLoadCurrentThis(e, scopeId);
        if (et > 0) {
            int tsym = scopeLookup(scopeId, spIntern("this"));
            int tt = (tsym > 0) ? g_syms[tsym].typeId : g_ty_voidptr;
            if (tt > 0 && g_types[tt].kind == TypeKind.TY_PTR) {
                outType = g_types[tt].elem;
                return et;
            }
        }
    }

    if (k == NodeKind.NK_IDENT_EXPR) {
        int name = g_nodes[nodeId].name;
        // Check `with(...)` stack first!
        for (int wi = e.nWiths - 1; wi >= 0; wi--) {
            int m = lookupMemberSym(e.withExprTypes[wi], name, scopeId);
            m = unwrapAliasSym(m);
            if (m > 0 && g_syms[m].kind == SymKind.SK_FIELD) {
                outType = g_syms[m].typeId;
                return emitPtrOffset(e, e.withExprRegs[wi], g_syms[m].offset);
            }
        }
        int sym = (g_nodes[nodeId].flags == 1) ? scopeLookupModule(scopeId, name) : scopeLookup(scopeId, name);
        sym = unwrapAliasSym(sym);
        if (sym > 0) {
            outType = g_syms[sym].typeId;
            if (g_syms[sym].kind == SymKind.SK_FIELD) {
                int treg = emitLoadCurrentThis(e, scopeId);
                if (treg > 0) return emitPtrOffset(e, treg, g_syms[sym].offset);
            }
            if (g_syms[sym].kind == SymKind.SK_PARAM || (g_syms[sym].kind == SymKind.SK_VAR && g_syms[sym].localSlot > 0)) {
                int slot = g_syms[sym].localSlot;
                // If accessing an outer function's local from a nested function, load via @__d_cap_<sym>!
                int ownerFn = symFuncOwner(sym);
                if (ownerFn > 0 && ownerFn != e.curFuncSym) {
                    ensureCapGlobal(e, sym);
                    int capAddr = freshReg(e);
                    sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, capAddr);
                    sbStr(e.bodyBuf, " = addr @__d_cap_"); sbInt(e.bodyBuf, cast(long)sym); sbNl(e.bodyBuf);
                    slot = freshReg(e);
                    sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, slot);
                    sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, capAddr); sbStr(e.bodyBuf, ", align 8\n");
                }
                if ((g_syms[sym].flags & (AttrFlags.AF_REF | AttrFlags.AF_OUT)) != 0) {
                    int pr = freshReg(e);
                    sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, pr);
                    sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, slot); sbStr(e.bodyBuf, ", align 8\n");
                    return pr;
                }
                return slot;
            }
            if (g_syms[sym].kind == SymKind.SK_FUNC) {
                int synthCall = newNode(NodeKind.NK_CALL, g_nodes[nodeId].line);
                g_nodes[synthCall].a = nodeId;
                g_nodes[synthCall].flags = funcReturnsByRef(sym) ? 77 : 99;
                PirVal cv = emitCallExpr(e, synthCall, scopeId);
                outType = cv.typeId;
                if (cv.isAddr && cv.reg > 0) return cv.reg;
                int slot = emitAllocaScalar(e, cv.typeId);
                emitStoreToAddr(e, slot, cv, cv.typeId);
                return slot;
            }
            if (g_syms[sym].kind == SymKind.SK_VAR && g_syms[sym].mangled != 0) {
                ensureFuncExternDecl(e, sym);
                int r = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
                sbStr(e.bodyBuf, " = addr @"); sbStr(e.bodyBuf, spAt(g_syms[sym].mangled)); sbNl(e.bodyBuf);
                return r;
            }
        }
        outType = g_ty_i64;
        return emitAllocaScalar(e, g_ty_i64);
    }

    if (k == NodeKind.NK_UNARY && g_nodes[nodeId].op == TokKind.TK_STAR) {
        PirVal pv = emitExpr(e, g_nodes[nodeId].a, scopeId);
        outType = (pv.typeId > 0 && g_types[pv.typeId].kind == TypeKind.TY_PTR) ? g_types[pv.typeId].elem : g_ty_i64;
        return emitCoerce(e, pv, g_ty_voidptr);
    }

    if (k == NodeKind.NK_INDEX) {
        int baseTy = resolveExprType(g_nodes[nodeId].a, scopeId);
        if (baseTy > 0 && g_types[baseTy].kind == TypeKind.TY_FUNC) baseTy = g_types[baseTy].elem;
        int basePtr = 0;
        int elemTy = g_ty_i64;
        int savedDollar = e.curDollarReg;
        if (baseTy > 0 && g_types[baseTy].kind == TypeKind.TY_SARRAY) {
            int tmpTy = 0;
            basePtr = emitLValue(e, g_nodes[nodeId].a, scopeId, tmpTy);
            elemTy = g_types[baseTy].elem;
            e.curDollarReg = emitConstInt(e, g_ty_u64, g_types[baseTy].arrLen);
        } else if (baseTy > 0 && g_types[baseTy].kind == TypeKind.TY_SLICE) {
            PirVal sv = emitExpr(e, g_nodes[nodeId].a, scopeId);
            int saddr = ensureSliceAddr(e, sv);
            elemTy = g_types[baseTy].elem;
            int lreg = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, lreg);
            sbStr(e.bodyBuf, " = load.i64 "); sbReg(e.bodyBuf, saddr); sbStr(e.bodyBuf, ", align 8\n");
            e.curDollarReg = lreg;
            int pslot = emitPtrOffset(e, saddr, 8);
            basePtr = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, basePtr);
            sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, pslot); sbStr(e.bodyBuf, ", align 8\n");
        } else if (baseTy > 0 && g_types[baseTy].kind == TypeKind.TY_AARRAY) {
            // Associative array indexing via `_d_aa_get`
            int aaAddrTy = 0;
            int aaSlot = emitLValue(e, g_nodes[nodeId].a, scopeId, aaAddrTy);
            PirVal kv = emitExpr(e, g_nodes[nodeId].b, scopeId);
            int keyTy = g_types[baseTy].keyType;
            elemTy = g_types[baseTy].elem;
            int kslot = 0;
            if (isAggValueType(keyTy)) {
                kslot = kv.reg;
            } else {
                kslot = emitAllocaScalar(e, keyTy);
                emitStoreToAddr(e, kslot, kv, keyTy);
            }
            int kkind = (keyTy > 0 && g_types[keyTy].kind == TypeKind.TY_SLICE) ? 1 : 0;
            int hReg = 0; int eqReg = 0;
            emitAAKeyOps(e, keyTy, scopeId, hReg, eqReg);
            ensureRtExtern(e, "_d_aa_get_ex",
                "extern func @_d_aa_get_ex(%aa: ptr, %key: ptr, %ksz: i64, %vsz: i64, %kk: i32, %hfn: ptr, %efn: ptr) -> ptr cc \"c\"");
            int ksz = emitConstInt(e, g_ty_u64, g_types[keyTy].size);
            int vsz = emitConstInt(e, g_ty_u64, g_types[elemTy].size);
            int kkr = emitConstInt(e, g_ty_i32, cast(long)kkind);
            int vp = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, vp);
            sbStr(e.bodyBuf, " = call @_d_aa_get_ex(");
            sbReg(e.bodyBuf, aaSlot); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, kslot); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, ksz); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, vsz); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, kkr); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, hReg); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, eqReg); sbStr(e.bodyBuf, ")\n");
            e.curDollarReg = savedDollar;
            outType = elemTy;
            return vp;
        } else if (baseTy > 0 && (g_types[baseTy].kind == TypeKind.TY_STRUCT || g_types[baseTy].kind == TypeKind.TY_CLASS) && g_types[baseTy].sym > 0) {
            int oi = unwrapAliasSym(lookupMemberSym(baseTy, spIntern("opIndex"), scopeId));
            if (oi > 0 && g_syms[oi].kind == SymKind.SK_FUNC) {
                int od = unwrapAliasSym(lookupMemberSym(baseTy, spIntern("opDollar"), scopeId));
                int dolName = (od > 0) ? spIntern("opDollar") : 0;
                if (dolName == 0) {
                    int ln = unwrapAliasSym(lookupMemberSym(baseTy, spIntern("length"), scopeId));
                    if (ln > 0) dolName = spIntern("length");
                }
                if (dolName != 0) {
                    int dolDot = newNode(NodeKind.NK_DOT, g_nodes[nodeId].line);
                    g_nodes[dolDot].a = g_nodes[nodeId].a;
                    g_nodes[dolDot].name = dolName;
                    PirVal dv = emitExpr(e, dolDot, scopeId);
                    e.curDollarReg = emitCoerce(e, dv, g_ty_u64);
                }
                int dotN = newNode(NodeKind.NK_DOT, g_nodes[nodeId].line);
                g_nodes[dotN].a = g_nodes[nodeId].a;
                g_nodes[dotN].name = spIntern("opIndex");
                int callN = newNode(NodeKind.NK_CALL, g_nodes[nodeId].line);
                g_nodes[callN].a = dotN;
                KidBuf akb; kbInit(akb);
                kbPush(akb, g_nodes[nodeId].b);
                kbCommit(akb, callN);
                int lv = emitLValue(e, callN, scopeId, outType);
                e.curDollarReg = savedDollar;
                return lv;
            }
            int stSym = g_types[baseTy].sym;
            if (g_syms[stSym].aliasThis != 0) {
                int dotN = newNode(NodeKind.NK_DOT, g_nodes[nodeId].line);
                g_nodes[dotN].a = g_nodes[nodeId].a;
                g_nodes[dotN].name = g_syms[stSym].aliasThis;
                int idxN = newNode(NodeKind.NK_INDEX, g_nodes[nodeId].line);
                g_nodes[idxN].a = dotN;
                g_nodes[idxN].b = g_nodes[nodeId].b;
                e.curDollarReg = savedDollar;
                return emitLValue(e, idxN, scopeId, outType);
            }
            PirVal pv = emitExpr(e, g_nodes[nodeId].a, scopeId);
            basePtr = emitCoerce(e, pv, g_ty_voidptr);
            elemTy = g_ty_u8;
        } else {
            PirVal pv = emitExpr(e, g_nodes[nodeId].a, scopeId);
            basePtr = emitCoerce(e, pv, g_ty_voidptr);
            elemTy = (baseTy > 0 && g_types[baseTy].kind == TypeKind.TY_PTR) ? g_types[baseTy].elem : g_ty_u8;
        }
        PirVal iv = emitExpr(e, g_nodes[nodeId].b, scopeId);
        e.curDollarReg = savedDollar;
        int idx64 = emitCoerce(e, iv, g_ty_i64);
        long esz = (elemTy > 0 && g_types[elemTy].size > 0) ? g_types[elemTy].size : 1;
        outType = elemTy;
        return emitPtrOffsetReg(e, basePtr, idx64, esz);
    }

    if (k == NodeKind.NK_DOT) {
        int mem = g_nodes[nodeId].name;
        int baseTy = resolveExprType(g_nodes[nodeId].a, scopeId);
        // Slice .length / .ptr as lvalue
        if (baseTy > 0 && g_types[baseTy].kind == TypeKind.TY_SLICE) {
            int tmpTy = 0;
            int slAddr = emitLValue(e, g_nodes[nodeId].a, scopeId, tmpTy);
            if (spEqStr(mem, "length")) { outType = g_ty_u64; return slAddr; }
            if (spEqStr(mem, "ptr"))    { outType = makePtrType(g_types[baseTy].elem); return emitPtrOffset(e, slAddr, 8); }
        }
        // Static var or scoped global: `Mod.var` or `Struct.staticVar`
        int sym = resolveSymInExpr(nodeId, scopeId);
        sym = unwrapAliasSym(sym);
        if (sym > 0 && g_syms[sym].kind == SymKind.SK_VAR && g_syms[sym].mangled != 0) {
            outType = g_syms[sym].typeId;
            int r = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
            sbStr(e.bodyBuf, " = addr @"); sbStr(e.bodyBuf, spAt(g_syms[sym].mangled)); sbNl(e.bodyBuf);
            return r;
        }
        // Field access on struct/union/class/ptr-to-struct
        int basePtr = 0;
        int structTy = baseTy;
        if (baseTy > 0 && g_types[baseTy].kind == TypeKind.TY_PTR) {
            PirVal pv = emitExpr(e, g_nodes[nodeId].a, scopeId);
            basePtr = emitCoerce(e, pv, g_ty_voidptr);
            structTy = g_types[baseTy].elem;
            if (structTy > 0 && g_types[structTy].kind == TypeKind.TY_CLASS) {
                int dp = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, dp);
                sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, basePtr); sbStr(e.bodyBuf, ", align 8\n");
                basePtr = dp;
            }
        } else if (baseTy > 0 && g_types[baseTy].kind == TypeKind.TY_CLASS) {
            PirVal pv = emitExpr(e, g_nodes[nodeId].a, scopeId);
            basePtr = emitCoerce(e, pv, g_ty_voidptr);
        } else {
            int tmpTy = 0;
            basePtr = emitLValue(e, g_nodes[nodeId].a, scopeId, tmpTy);
        }
        int fsym = lookupMemberSym(structTy, mem, scopeId);
        fsym = unwrapAliasSym(fsym);
        if (fsym > 0 && g_syms[fsym].kind == SymKind.SK_FIELD) {
            // Check if field belongs to an `alias this` sub-struct (not directly in structTy)
            if (structTy > 0 && g_types[structTy].kind == TypeKind.TY_STRUCT && g_types[structTy].sym > 0) {
                int stSym = g_types[structTy].sym;
                int direct = scopeLookupLocal(g_syms[stSym].ownScope, mem);
                if (direct == 0 && g_syms[stSym].aliasThis != 0) {
                    int atSym = unwrapAliasSym(scopeLookupLocal(g_syms[stSym].ownScope, g_syms[stSym].aliasThis));
                    if (atSym > 0 && g_syms[atSym].kind == SymKind.SK_FIELD) {
                        basePtr = emitPtrOffset(e, basePtr, g_syms[atSym].offset);
                    }
                }
            }
            outType = g_syms[fsym].typeId;
            return emitPtrOffset(e, basePtr, g_syms[fsym].offset);
        }
        if (fsym > 0 && (g_syms[fsym].kind == SymKind.SK_FUNC || g_syms[fsym].kind == SymKind.SK_TEMPLATE)) {
            int synthCall = newNode(NodeKind.NK_CALL, g_nodes[nodeId].line);
            g_nodes[synthCall].a = nodeId;
            g_nodes[synthCall].flags = (g_syms[fsym].kind == SymKind.SK_FUNC && funcReturnsByRef(fsym)) ? 77 : 99;
            PirVal cv = emitCallExpr(e, synthCall, scopeId);
            outType = cv.typeId;
            if (cv.isAddr && cv.reg > 0) return cv.reg;
            int slot = emitAllocaScalar(e, cv.typeId);
            emitStoreToAddr(e, slot, cv, cv.typeId);
            return slot;
        }
        if (fsym <= 0) {
            int ufsym = unwrapAliasSym(selectOverloadInScope(mem, true, g_nodes[nodeId].a, 0, 0, scopeId));
            if (ufsym > 0 && (g_syms[ufsym].kind == SymKind.SK_FUNC || g_syms[ufsym].kind == SymKind.SK_TEMPLATE)) {
                int synthCall = newNode(NodeKind.NK_CALL, g_nodes[nodeId].line);
                g_nodes[synthCall].a = nodeId;
                g_nodes[synthCall].flags = (g_syms[ufsym].kind == SymKind.SK_FUNC && funcReturnsByRef(ufsym)) ? 77 : 99;
                PirVal cv = emitCallExpr(e, synthCall, scopeId);
                outType = cv.typeId;
                if (cv.isAddr && cv.reg > 0) return cv.reg;
                int slot = emitAllocaScalar(e, cv.typeId);
                emitStoreToAddr(e, slot, cv, cv.typeId);
                return slot;
            }
        }
        outType = g_ty_i64;
        return emitAllocaScalar(e, g_ty_i64);
    }

    // Ternary lvalue (`return cond ? a : b;` in ref-returning functions like Array.opIndex!)
    if (k == NodeKind.NK_TERNARY) {
        int resPtrSlot = emitAllocaScalar(e, g_ty_voidptr);
        PirVal cv = emitExpr(e, g_nodes[nodeId].a, scopeId);
        int cb = emitCoerce(e, cv, g_ty_bool);
        int tLbl = freshLbl(e);
        int fLbl = freshLbl(e);
        int eLbl = freshLbl(e);
        sbStr(e.bodyBuf, "    br "); sbReg(e.bodyBuf, cb);
        sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)tLbl);
        sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)fLbl); sbNl(e.bodyBuf);
        emitLbl(e, tLbl);
        int lt1 = 0;
        int p1 = emitLValue(e, g_nodes[nodeId].b, scopeId, lt1);
        sbStr(e.bodyBuf, "    store.ptr "); sbReg(e.bodyBuf, p1);
        sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, resPtrSlot); sbStr(e.bodyBuf, ", align 8\n");
        sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)eLbl); sbNl(e.bodyBuf);
        emitLbl(e, fLbl);
        int lt2 = 0;
        int p2 = emitLValue(e, g_nodes[nodeId].c, scopeId, lt2);
        sbStr(e.bodyBuf, "    store.ptr "); sbReg(e.bodyBuf, p2);
        sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, resPtrSlot); sbStr(e.bodyBuf, ", align 8\n");
        sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)eLbl); sbNl(e.bodyBuf);
        emitLbl(e, eLbl);
        outType = (lt1 > 0) ? lt1 : lt2;
        int res = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, res);
        sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, resPtrSlot); sbStr(e.bodyBuf, ", align 8\n");
        return res;
    }

    // Call returning by `ref` (`ref T foo(...)`) yields a genuine lvalue address!
    if (k == NodeKind.NK_CALL) {
        int savedFlag = g_nodes[nodeId].flags;
        g_nodes[nodeId].flags = 77; // sentinel: want raw ref ptr!
        PirVal cv = emitCallExpr(e, nodeId, scopeId);
        g_nodes[nodeId].flags = savedFlag;
        outType = cv.typeId;
        if (cv.isAddr && cv.reg > 0) return cv.reg;
        int slot = emitAllocaScalar(e, cv.typeId);
        emitStoreToAddr(e, slot, cv, cv.typeId);
        return slot;
    }

    // Fallback: materialize rvalue to stack slot (never recurse on NK_INDEX/NK_DOT)
    if (k == NodeKind.NK_INDEX) {
        outType = g_ty_i64;
        return emitAllocaScalar(e, g_ty_i64);
    }
    PirVal rv = emitExpr(e, nodeId, scopeId);
    outType = rv.typeId;
    if (rv.isAddr) return rv.reg;
    int slot = emitAllocaScalar(e, rv.typeId);
    emitStoreToAddr(e, slot, rv, rv.typeId);
    return slot;
}

bool funcHasThisParam(int fnSym) {
    if (fnSym <= 0) return false;
    int ow = g_syms[fnSym].ownerSym;
    if (ow <= 0) return false;
    int ok = g_syms[ow].kind;
    if (ok != SymKind.SK_STRUCT && ok != SymKind.SK_UNION && ok != SymKind.SK_CLASS && ok != SymKind.SK_INTERFACE) return false;
    if ((g_syms[fnSym].flags & AttrFlags.AF_STATIC) != 0) return false;
    return true;
}

bool hasEmittedFuncName(int nameOff) {
    if (nameOff <= 0) return false;
    nameOff = spIntern(spAt(nameOff));
    for (int i = 0; i < g_n_emitted_funcs; i++) {
        if (g_emitted_funcs[i] == nameOff) return true;
    }
    return false;
}

void markEmittedFuncName(int nameOff) {
    if (nameOff <= 0) return;
    nameOff = spIntern(spAt(nameOff));
    if (hasEmittedFuncName(nameOff)) return;
    if (g_n_emitted_funcs >= g_cap_emitted_funcs) {
        int ncap = g_cap_emitted_funcs * 2;
        g_emitted_funcs = cast(int*)realloc(g_emitted_funcs, cast(size_t)(ncap * int.sizeof));
        g_cap_emitted_funcs = ncap;
    }
    g_emitted_funcs[g_n_emitted_funcs] = nameOff;
    g_n_emitted_funcs += 1;
}

int findEnclosingModSym(int scopeId) {
    int sc = scopeId;
    int guard = 0;
    while (sc > 0 && guard < 128) {
        guard += 1;
        if (g_scopes[sc].isModuleScope && g_scopes[sc].ownerSym > 0) return g_scopes[sc].ownerSym;
        sc = g_scopes[sc].parent;
    }
    return g_cur_mod_sym;
}

int inferLambdaRetType(int bodyNode, int scopeId, int depth) {
    if (bodyNode <= 0 || depth > 24) return g_ty_void;
    int k = g_nodes[bodyNode].kind;
    if (k == NodeKind.NK_RETURN) {
        return (g_nodes[bodyNode].a > 0) ? resolveExprType(g_nodes[bodyNode].a, scopeId) : g_ty_void;
    }
    if (k == NodeKind.NK_BLOCK) {
        int ks = g_nodes[bodyNode].kidsStart;
        int kl = g_nodes[bodyNode].kidsLen;
        for (int i = 0; i < kl; i++) {
            int rt = inferLambdaRetType(g_kids[ks + i], scopeId, depth + 1);
            if (rt > 0 && rt != g_ty_void && rt != g_ty_err) return rt;
        }
        return g_ty_void;
    }
    if (k == NodeKind.NK_IF) {
        int rt = inferLambdaRetType(g_nodes[bodyNode].b, scopeId, depth + 1);
        if (rt > 0 && rt != g_ty_void && rt != g_ty_err) return rt;
        return inferLambdaRetType(g_nodes[bodyNode].c, scopeId, depth + 1);
    }
    if (k == NodeKind.NK_WITH || k == NodeKind.NK_WHILE || k == NodeKind.NK_FOR || k == NodeKind.NK_FOREACH) {
        return inferLambdaRetType(g_nodes[bodyNode].b, scopeId, depth + 1);
    }
    return g_ty_void;
}

int hoistLambdaSym(int lamNode, int scopeId, int expectedRetTy, int expectedFnTy) {
    if (g_nodes[lamNode].semaSym > 0) return g_nodes[lamNode].semaSym;
    int fnNode = newNode(NodeKind.NK_FUNC, g_nodes[lamNode].line);
    g_nodes[fnNode].name = spIntern("__lambda");
    g_nodes[fnNode].a = g_nodes[lamNode].a;
    g_nodes[fnNode].kidsStart = g_nodes[lamNode].kidsStart;
    g_nodes[fnNode].kidsLen = g_nodes[lamNode].kidsLen;
    int b = g_nodes[lamNode].b;
    if (b > 0 && g_nodes[b].kind != NodeKind.NK_BLOCK) {
        int retN = newNode(NodeKind.NK_RETURN, g_nodes[lamNode].line);
        g_nodes[retN].a = b;
        int blk = newNode(NodeKind.NK_BLOCK, g_nodes[lamNode].line);
        KidBuf kb; kbInit(kb); kbPush(kb, retN); kbCommit(kb, blk);
        g_nodes[fnNode].b = blk;
    } else {
        g_nodes[fnNode].b = b;
    }
    int modSym = findEnclosingModSym(scopeId);
    int modNm = (modSym > 0) ? g_syms[modSym].name : 0;
    int fnSym = newSym(SymKind.SK_FUNC, spIntern("__lambda"), scopeId, fnNode);
    g_syms[fnSym].mangled = makeMangledName(modNm, 0, spIntern("__lambda"), 0, 0);
    // Build function SemType
    int retTy = (g_nodes[fnNode].a > 0) ? resolveTypeNode(g_nodes[fnNode].a, scopeId) : g_ty_void;
    if (retTy <= 0 || retTy == g_ty_void || retTy == g_ty_err) {
        if (expectedRetTy > 0 && expectedRetTy != g_ty_void && expectedRetTy != g_ty_err) {
            retTy = expectedRetTy;
        } else {
            retTy = inferLambdaRetTypeSema(g_nodes[fnNode].b, scopeId, 0);
        }
    }
    int plen = g_nodes[fnNode].kidsLen;
    if (plen > 64) plen = 64;
    int[64] ptys; int[64] pfls;
    bool hasExpParams = (expectedFnTy > 0 &&
        (g_types[expectedFnTy].kind == TypeKind.TY_DELEGATE || g_types[expectedFnTy].kind == TypeKind.TY_FUNC));
    for (int i = 0; i < plen; i++) {
        int prm = g_kids[g_nodes[fnNode].kidsStart + i];
        int pty = 0;
        if (g_nodes[prm].a > 0 && g_nodes[prm].op != 1) {
            pty = resolveTypeNode(g_nodes[prm].a, scopeId);
        }
        if ((pty <= 0 || pty == g_ty_err) && hasExpParams && i < g_types[expectedFnTy].pLen) {
            pty = g_type_params[g_types[expectedFnTy].pStart + i].typeId;
            g_nodes[prm].semaType = pty;
        }
        if (pty <= 0 || pty == g_ty_err) pty = g_ty_i64;
        ptys[i] = pty;
        int pf = g_nodes[prm].flags;
        if (hasExpParams && i < g_types[expectedFnTy].pLen) {
            pf |= (g_type_params[g_types[expectedFnTy].pStart + i].flags & (AttrFlags.AF_REF | AttrFlags.AF_OUT));
        }
        pfls[i] = pf;
        g_nodes[prm].flags = pf;
    }
    int ft = newType(TypeKind.TY_FUNC, cast(long)g_ptr_size, g_ptr_size);
    g_types[ft].elem = retTy > 0 ? retTy : g_ty_void;
    g_types[ft].pStart = g_n_type_params;
    g_types[ft].pLen = plen;
    for (int i = 0; i < plen; i++) addTypeParam(ptys[i], pfls[i]);
    g_syms[fnSym].typeId = ft;
    g_syms[fnSym].state = 2;
    g_nodes[lamNode].semaSym = fnSym;
    enqueueEmitFunc(fnSym);
    return fnSym;
}

void ensureFuncExternDecl(ref EmitCtx e, int fnSym) {
    if (fnSym <= 0 || g_syms[fnSym].kind != SymKind.SK_FUNC) return;
    if (g_syms[fnSym].state < 2) resolveSymbolDecl(fnSym);
    int fnNode = g_syms[fnSym].nodeId;
    if (fnNode > 0 && g_nodes[fnNode].b > 0) return; // defined function, not extern
    int linkName = g_syms[fnSym].mangled;
    if (hasEmittedExtern(linkName) || hasEmittedFuncName(linkName)) return;
    markEmittedExtern(linkName);
    int ft = g_syms[fnSym].typeId;
    int retTy = (ft > 0) ? g_types[ft].elem : g_ty_void;
    int plen = (ft > 0) ? g_types[ft].pLen : 0;
    bool isExternC = (g_syms[fnSym].flags & AttrFlags.AF_EXTERN_C) != 0;
    bool isVariadic = (g_syms[fnSym].flags & AttrFlags.AF_VARIADIC) != 0;
    bool fnNeedsThis = funcHasThisParam(fnSym);
    bool retByRef = funcReturnsByRef(fnSym);
    bool retByPtr = (!isExternC && !retByRef && isAggValueType(retTy));
    sbStr(e.externsBuf, "extern func @");
    sbStr(e.externsBuf, spAt(linkName));
    sbChar(e.externsBuf, '(');
    int ei = 0;
    if (retByPtr) { sbStr(e.externsBuf, "%__ret: ptr"); ei += 1; }
    if (fnNeedsThis) { if (ei > 0) sbStr(e.externsBuf, ", "); sbStr(e.externsBuf, "%this: ptr"); ei += 1; }
    for (int pi = 0; pi < plen; pi++) {
        if (ei > 0) sbStr(e.externsBuf, ", ");
        sbStr(e.externsBuf, "%p"); sbInt(e.externsBuf, cast(long)pi); sbStr(e.externsBuf, ": ");
        int pt = g_type_params[g_types[ft].pStart + pi].typeId;
        int pf = g_type_params[g_types[ft].pStart + pi].flags;
        if (isExternC && pt > 0 && g_types[pt].kind == TypeKind.TY_SLICE) sbStr(e.externsBuf, "byval(@__d_slice)");
        else if ((pf & (AttrFlags.AF_REF | AttrFlags.AF_OUT)) != 0 || (!isExternC && isAggValueType(pt))) sbStr(e.externsBuf, "ptr");
        else sbStr(e.externsBuf, pirScalarTy(pt));
        ei += 1;
    }
    if (isVariadic) {
        if (ei > 0) sbStr(e.externsBuf, ", ");
        sbStr(e.externsBuf, "...");
    }
    sbStr(e.externsBuf, ") -> ");
    sbStr(e.externsBuf, retByRef ? "ptr" : (retByPtr ? "void" : pirScalarTy(retTy)));
    sbStr(e.externsBuf, (isExternC || isVariadic) ? " cc \"c\"\n" : " cc \"internal\"\n");
}

void emitCtorCall(ref EmitCtx e, int ctorSym, int thisReg, int aks, int akl, int scopeId) {
    if (ctorSym <= 0 || g_syms[ctorSym].kind != SymKind.SK_FUNC) return;
    if (g_syms[ctorSym].state < 2) resolveSymbolDecl(ctorSym);
    int fnNode = g_syms[ctorSym].nodeId;
    ensureFuncExternDecl(e, ctorSym);
    int ft = g_syms[ctorSym].typeId;
    int plen = (ft > 0) ? g_types[ft].pLen : 0;
    bool isVariadic = (g_syms[ctorSym].flags & AttrFlags.AF_VARIADIC) != 0;
    int totalParams = (isVariadic && akl > plen) ? akl : plen;
    int[64] argRegs;
    int nArgRegs = 0;
    argRegs[nArgRegs] = thisReg; nArgRegs += 1;
    for (int i = 0; i < totalParams && nArgRegs < 64; i++) {
        int argNode = (i < akl) ? g_kids[aks + i] : 0;
        if (argNode == 0 && fnNode > 0 && i < g_nodes[fnNode].kidsLen) {
            int prm = g_kids[g_nodes[fnNode].kidsStart + i];
            argNode = g_nodes[prm].b;
        }
        int pty = (i < plen) ? g_type_params[g_types[ft].pStart + i].typeId : (argNode > 0 ? resolveExprType(argNode, scopeId) : g_ty_i64);
        int pfl = (i < plen) ? g_type_params[g_types[ft].pStart + i].flags : 0;
        if ((pfl & AttrFlags.AF_VARIADIC) != 0 && pty > 0 && g_types[pty].kind == TypeKind.TY_SLICE) {
            int rem = akl - i;
            if (rem < 0) rem = 0;
            bool passSingleSlice = false;
            if (rem == 1) {
                int singleTy = resolveExprType(g_kids[aks + i], scopeId);
                if (singleTy > 0 && g_types[singleTy].kind == TypeKind.TY_SLICE &&
                    g_types[singleTy].elem == g_types[pty].elem) {
                    passSingleSlice = true;
                }
            }
            if (passSingleSlice) {
                PirVal av = emitExpr(e, g_kids[aks + i], scopeId);
                int tmp = emitAllocaBytes(e, 16, 8);
                emitStoreToAddr(e, tmp, av, pty);
                argRegs[nArgRegs] = tmp;
            } else {
                int elemTy = g_types[pty].elem;
                long esz = (elemTy > 0 && g_types[elemTy].size > 0) ? g_types[elemTy].size : 8;
                int eal = (elemTy > 0 && g_types[elemTy].alignBytes > 0) ? g_types[elemTy].alignBytes : 8;
                int arrPtr = 0;
                if (rem > 0) {
                    arrPtr = emitAllocaBytes(e, esz * cast(long)rem, eal);
                    for (int vi = 0; vi < rem; vi++) {
                        PirVal av = emitExpr(e, g_kids[aks + i + vi], scopeId);
                        int ep = emitPtrOffset(e, arrPtr, esz * cast(long)vi);
                        emitStoreToAddr(e, ep, av, elemTy);
                    }
                } else {
                    arrPtr = emitConstNull(e);
                }
                int lr = emitConstInt(e, g_ty_u64, cast(long)rem);
                argRegs[nArgRegs] = emitMakeSliceSlot(e, lr, arrPtr);
            }
            nArgRegs += 1;
            break;
        }
        if (argNode == 0) {
            if ((pfl & (AttrFlags.AF_REF | AttrFlags.AF_OUT)) != 0 || isAggValueType(pty)) {
                int tmp = emitAllocaBytes(e, g_types[pty].size > 0 ? g_types[pty].size : 8, 8);
                emitZeroMem(e, tmp, g_types[pty].size > 0 ? g_types[pty].size : 8, 8);
                argRegs[nArgRegs] = tmp;
            } else if (isPointerLikeType(pty)) {
                argRegs[nArgRegs] = emitConstNull(e);
            } else if (isFloatType(pty)) {
                argRegs[nArgRegs] = emitConstFloat(e, pty, 0.0);
            } else {
                argRegs[nArgRegs] = emitConstInt(e, pty, 0);
            }
        } else if ((pfl & (AttrFlags.AF_REF | AttrFlags.AF_OUT)) != 0) {
            int lt = 0;
            argRegs[nArgRegs] = emitLValue(e, argNode, scopeId, lt);
        } else {
            PirVal av = emitExpr(e, argNode, scopeId);
            if (isAggValueType(pty)) {
                int tmp = emitAllocaBytes(e, g_types[pty].size, g_types[pty].alignBytes);
                emitStoreToAddr(e, tmp, av, pty);
                argRegs[nArgRegs] = tmp;
            } else {
                argRegs[nArgRegs] = emitCoerce(e, av, pty);
            }
        }
        nArgRegs += 1;
    }
    sbStr(e.bodyBuf, "    call @"); sbStr(e.bodyBuf, spAt(g_syms[ctorSym].mangled)); sbChar(e.bodyBuf, '(');
    for (int i = 0; i < nArgRegs; i++) {
        if (i > 0) sbStr(e.bodyBuf, ", ");
        sbReg(e.bodyBuf, argRegs[i]);
    }
    sbStr(e.bodyBuf, ")\n");
}

// =========================================================================
// Function Call Emission (Direct, Virtual, Indirect, Delegate, Struct Ctor)
// =========================================================================

PirVal emitCallExpr(ref EmitCtx e, int nodeId, int scopeId) {
    int callee = g_nodes[nodeId].a;
    int aks = g_nodes[nodeId].kidsStart;
    int akl = g_nodes[nodeId].kidsLen;
    bool wantRefPtr = (g_nodes[nodeId].flags == 77);

    // Built-in AA `.remove(k)` method call
    if (g_nodes[callee].kind == NodeKind.NK_DOT && spEqStr(g_nodes[callee].name, "remove") && akl == 1) {
        int rbt = resolveExprType(g_nodes[callee].a, scopeId);
        if (rbt > 0 && g_types[rbt].kind == TypeKind.TY_AARRAY) {
            PirVal av = emitExpr(e, g_nodes[callee].a, scopeId);
            PirVal kv = emitExpr(e, g_kids[aks], scopeId);
            int keyTy = g_types[rbt].keyType;
            int kslot = isAggValueType(keyTy) ? kv.reg : emitAllocaScalar(e, keyTy);
            if (!isAggValueType(keyTy)) emitStoreToAddr(e, kslot, kv, keyTy);
            int kkind = (keyTy > 0 && g_types[keyTy].kind == TypeKind.TY_SLICE) ? 1 : 0;
            int hReg = 0; int eqReg = 0;
            emitAAKeyOps(e, keyTy, scopeId, hReg, eqReg);
            ensureRtExtern(e, "_d_aa_del_ex",
                "extern func @_d_aa_del_ex(%aa: ptr, %key: ptr, %ksz: i64, %kk: i32, %hfn: ptr, %efn: ptr) -> i32 cc \"c\"");
            int ksz = emitConstInt(e, g_ty_u64, g_types[keyTy].size);
            int kkr = emitConstInt(e, g_ty_i32, cast(long)kkind);
            int r = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
            sbStr(e.bodyBuf, " = call @_d_aa_del_ex(");
            sbReg(e.bodyBuf, av.reg); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, kslot); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, ksz); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, kkr); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, hReg); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, eqReg); sbStr(e.bodyBuf, ")\n");
            int b = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, b);
            sbStr(e.bodyBuf, " = cmp_ne.i32 "); sbReg(e.bodyBuf, r); sbStr(e.bodyBuf, ", 0\n");
            PirVal vr; vr.reg = b; vr.typeId = g_ty_bool; vr.isAddr = false;
            return vr;
        }
    }

    // Built-in varargs intrinsics: va_start(ap, last), va_end(ap), va_copy(dst, src)
    if (g_nodes[callee].kind == NodeKind.NK_IDENT_EXPR) {
        int cn = g_nodes[callee].name;
        if (spEqStr(cn, "va_start") && akl >= 1) {
            int lt = 0;
            int ap = emitLValue(e, g_kids[aks], scopeId, lt);
            sbStr(e.bodyBuf, "    va_start "); sbReg(e.bodyBuf, ap); sbNl(e.bodyBuf);
            PirVal vr; vr.reg = -1; vr.typeId = g_ty_void; vr.isAddr = false;
            return vr;
        }
        if (spEqStr(cn, "va_end") && akl >= 1) {
            int lt = 0;
            int ap = emitLValue(e, g_kids[aks], scopeId, lt);
            sbStr(e.bodyBuf, "    va_end "); sbReg(e.bodyBuf, ap); sbNl(e.bodyBuf);
            PirVal vr; vr.reg = -1; vr.typeId = g_ty_void; vr.isAddr = false;
            return vr;
        }
        if (spEqStr(cn, "va_copy") && akl >= 2) {
            int lt1 = 0; int lt2 = 0;
            int dst = emitLValue(e, g_kids[aks], scopeId, lt1);
            int src = emitLValue(e, g_kids[aks + 1], scopeId, lt2);
            sbStr(e.bodyBuf, "    va_copy "); sbReg(e.bodyBuf, dst); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, src); sbNl(e.bodyBuf);
            PirVal vr; vr.reg = -1; vr.typeId = g_ty_void; vr.isAddr = false;
            return vr;
        }
    }

    // `super(...)` / `this(...)` constructor chaining!
    if (g_nodes[callee].kind == NodeKind.NK_SUPER_EXPR || g_nodes[callee].kind == NodeKind.NK_THIS_EXPR) {
        int ow = (e.curFuncSym > 0) ? g_syms[e.curFuncSym].ownerSym : 0;
        int targetCls = ow;
        if (g_nodes[callee].kind == NodeKind.NK_SUPER_EXPR && targetCls > 0) {
            targetCls = g_syms[targetCls].baseSym;
        }
        int ctor = 0;
        int guard = 0;
        while (targetCls > 0 && ctor == 0 && guard < 32) {
            guard += 1;
            ctor = scopeLookupLocal(g_syms[targetCls].ownScope, spIntern("__ctor"));
            if (ctor == 0 && g_syms[targetCls].kind == SymKind.SK_CLASS) {
                targetCls = g_syms[targetCls].baseSym;
            } else {
                break;
            }
        }
        if (ctor > 0 && g_syms[ctor].kind == SymKind.SK_FUNC) {
            ctor = selectOverload(ctor, aks, akl, scopeId);
            int treg = (e.curThisReg > 0) ? e.curThisReg : emitConstNull(e);
            emitCtorCall(e, ctor, treg, aks, akl, scopeId);
        }
        PirVal vr; vr.reg = e.curThisReg; vr.typeId = g_ty_void; vr.isAddr = false;
        return vr;
    }

    int fnSym = 0;
    int recvNode = 0;
    bool isMethod = false;
    bool isUfcs = false;
    bool isQualBaseCall = false;

    if (g_nodes[callee].kind == NodeKind.NK_DOT) {
        int mem = g_nodes[callee].name;
        int lhsTypeSym = unwrapAliasSym(resolveSymInExpr(g_nodes[callee].a, scopeId));
        bool lhsIsType = (lhsTypeSym > 0 && (g_syms[lhsTypeSym].kind == SymKind.SK_CLASS ||
                                             g_syms[lhsTypeSym].kind == SymKind.SK_STRUCT ||
                                             g_syms[lhsTypeSym].kind == SymKind.SK_UNION ||
                                             g_syms[lhsTypeSym].kind == SymKind.SK_INTERFACE));
        int bt = resolveExprType(g_nodes[callee].a, scopeId);
        int msym = lookupMemberSym(bt, mem, scopeId);
        if (msym > 0) {
            msym = selectOverload(msym, aks, akl, scopeId);
            fnSym = unwrapAliasSym(msym);
            if (fnSym > 0 && g_syms[fnSym].kind == SymKind.SK_FUNC && (g_syms[fnSym].flags & AttrFlags.AF_STATIC) == 0) {
                isMethod = true;
                if (lhsIsType) {
                    isQualBaseCall = true; // `BaseClass.method(...)` -> non-virtual call with current `this`
                } else {
                    recvNode = g_nodes[callee].a;
                }
            }
        } else {
            int qsym = resolveSymInExpr(callee, scopeId);
            if (qsym > 0) {
                qsym = selectOverload(qsym, aks, akl, scopeId);
                fnSym = unwrapAliasSym(qsym);
                if (lhsIsType && fnSym > 0 && g_syms[fnSym].kind == SymKind.SK_FUNC &&
                    (g_syms[fnSym].flags & AttrFlags.AF_STATIC) == 0) {
                    isMethod = true;
                    isQualBaseCall = true;
                }
            } else {
                // UFCS: `a.foo(b)` -> `foo(a, b)` (searches across imported overload sets!)
                int ufsym = selectOverloadInScope(mem, true, g_nodes[callee].a, aks, akl, scopeId);
                if (ufsym > 0) {
                    fnSym = unwrapAliasSym(ufsym);
                    isUfcs = true;
                    recvNode = g_nodes[callee].a;
                }
            }
        }
    } else if (g_nodes[callee].kind == NodeKind.NK_IDENT_EXPR) {
        int rawS = (g_nodes[callee].flags == 1)
                   ? scopeLookupModule(scopeId, g_nodes[callee].name)
                   : selectOverloadInScope(g_nodes[callee].name, false, 0, aks, akl, scopeId);
        int s = unwrapAliasSym(rawS);
        if (s > 0 && g_syms[s].kind == SymKind.SK_FUNC) {
            if (g_nodes[callee].flags == 1) s = selectOverload(s, aks, akl, scopeId);
            fnSym = unwrapAliasSym(s);
            if (fnSym > 0 && g_syms[fnSym].ownerSym > 0 &&
                (g_syms[g_syms[fnSym].ownerSym].kind == SymKind.SK_STRUCT ||
                 g_syms[g_syms[fnSym].ownerSym].kind == SymKind.SK_CLASS) &&
                (g_syms[fnSym].flags & AttrFlags.AF_STATIC) == 0 && e.curThisReg > 0) {
                isMethod = true; // implicit `this.foo(...)`
            }
        } else if (s > 0) {
            fnSym = s;
        }
        if (fnSym > 0 && g_syms[fnSym].kind == SymKind.SK_ALIAS) {
            int cty = g_syms[fnSym].typeId;
            if (cty > 0 && (isIntType(cty) || isFloatType(cty) || isPointerLikeType(cty))) {
                PirVal sv;
                if (akl > 0) {
                    PirVal a0 = emitExpr(e, g_kids[aks], scopeId);
                    sv.reg = emitCoerce(e, a0, cty);
                } else {
                    sv.reg = isFloatType(cty) ? emitConstFloat(e, cty, 0.0) : emitConstInt(e, cty, 0);
                }
                sv.typeId = cty;
                sv.isAddr = false;
                return sv;
            }
        }
    } else if (g_nodes[callee].kind == NodeKind.NK_TMPL_INST) {
        int tmplBase = g_nodes[callee].a;
        fnSym = unwrapAliasSym(instantiateTemplateWithCallArgs(callee, aks, akl, scopeId));
        if (tmplBase > 0 && g_nodes[tmplBase].kind == NodeKind.NK_DOT && fnSym > 0 && g_syms[fnSym].kind == SymKind.SK_FUNC) {
            int lhsTypeSym = unwrapAliasSym(resolveSymInExpr(g_nodes[tmplBase].a, scopeId));
            bool lhsIsType = (lhsTypeSym > 0 && (g_syms[lhsTypeSym].kind == SymKind.SK_CLASS ||
                                                 g_syms[lhsTypeSym].kind == SymKind.SK_STRUCT ||
                                                 g_syms[lhsTypeSym].kind == SymKind.SK_UNION ||
                                                 g_syms[lhsTypeSym].kind == SymKind.SK_INTERFACE ||
                                                 g_syms[lhsTypeSym].kind == SymKind.SK_MODULE ||
                                                 g_syms[lhsTypeSym].kind == SymKind.SK_IMPORT_MOD));
            if (!lhsIsType) {
                if (g_syms[fnSym].ownerSym > 0 &&
                    (g_syms[g_syms[fnSym].ownerSym].kind == SymKind.SK_STRUCT ||
                     g_syms[g_syms[fnSym].ownerSym].kind == SymKind.SK_CLASS)) {
                    if ((g_syms[fnSym].flags & AttrFlags.AF_STATIC) == 0) {
                        isMethod = true;
                        recvNode = g_nodes[tmplBase].a;
                    }
                } else {
                    isUfcs = true;
                    recvNode = g_nodes[tmplBase].a;
                }
            }
        }
    } else if (g_nodes[callee].kind == NodeKind.NK_TYPE_EXPR || g_nodes[callee].kind == NodeKind.NK_TY_TYPEOF) {
        int cty = resolveTypeNode(callee, scopeId);
        if (cty > 0 && (g_types[cty].kind == TypeKind.TY_STRUCT || g_types[cty].kind == TypeKind.TY_CLASS) &&
            g_types[cty].sym > 0) {
            fnSym = g_types[cty].sym;
        } else if (cty > 0 && cty != g_ty_err && cty != g_ty_void) {
            PirVal sv;
            if (akl > 0) {
                PirVal a0 = emitExpr(e, g_kids[aks], scopeId);
                sv.reg = emitCoerce(e, a0, cty);
            } else {
                sv.reg = emitConstInt(e, cty, 0);
            }
            sv.typeId = cty;
            sv.isAddr = false;
            return sv;
        }
    } else if (g_nodes[callee].kind == NodeKind.NK_LAMBDA) {
        fnSym = hoistLambdaSym(callee, scopeId, g_ty_void, 0);
    }

    // IFTI: calling a template function without explicit `!(...)` (e.g. `resolveBase(expr)`)
    if (fnSym > 0 && g_syms[fnSym].kind == SymKind.SK_TEMPLATE) {
        fnSym = instantiateTemplateIfti(fnSym, isUfcs ? recvNode : 0, aks, akl, scopeId);
        fnSym = unwrapAliasSym(fnSym);
    }

    // Struct literal construction: `Point(1, 2)`
    if (fnSym > 0 && (g_syms[fnSym].kind == SymKind.SK_STRUCT || g_syms[fnSym].kind == SymKind.SK_UNION)) {
        layoutStructOrUnion(fnSym);
        int stTy = g_syms[fnSym].typeId;
        int slot = emitAllocaBytes(e, g_types[stTy].size, g_types[stTy].alignBytes);
        emitZeroMem(e, slot, g_types[stTy].size, g_types[stTy].alignBytes);
        emitInitStructDefaults(e, slot, fnSym, scopeId, 0);
        // Check if struct has __ctor (0-arg `S()` always yields `S.init` in D!)
        int ctor = scopeLookupLocal(g_syms[fnSym].ownScope, spIntern("__ctor"));
        if (akl > 0 && ctor > 0 && g_syms[ctor].kind == SymKind.SK_FUNC) {
            ctor = selectOverload(ctor, aks, akl, scopeId);
            emitCtorCall(e, ctor, slot, aks, akl, scopeId);
        } else {
            // Positional field assignment
            int cur = g_scopes[g_syms[fnSym].ownScope].firstSym;
            int ai = 0;
            while (cur > 0 && ai < akl) {
                if (g_syms[cur].kind == SymKind.SK_FIELD && g_syms[cur].name != 0 &&
                    (g_syms[cur].flags & 0x20000000) == 0) {
                    PirVal fv = emitExpr(e, g_kids[aks + ai], scopeId);
                    int fptr = emitPtrOffset(e, slot, g_syms[cur].offset);
                    emitStoreToAddr(e, fptr, fv, g_syms[cur].typeId);
                    ai += 1;
                }
                cur = g_syms[cur].nextInScope;
            }
        }
        PirVal res; res.reg = slot; res.typeId = stTy; res.isAddr = true;
        return res;
    }

    // Direct or Virtual Function Call
    if (fnSym > 0 && g_syms[fnSym].kind == SymKind.SK_FUNC) {
        if (g_syms[fnSym].state < 2) resolveSymbolDecl(fnSym);
        int ft = g_syms[fnSym].typeId;
        int retTy = (ft > 0) ? g_types[ft].elem : g_ty_void;
        bool isExternC = (g_syms[fnSym].flags & AttrFlags.AF_EXTERN_C) != 0;
        bool retByRef = funcReturnsByRef(fnSym);
        bool retByPtr = (!isExternC && !retByRef && isAggValueType(retTy));
        int retSlot = 0;
        if (retByPtr) {
            retSlot = emitAllocaBytes(e, g_types[retTy].size, g_types[retTy].alignBytes);
        }

        int[64] argRegs;
        int nArgRegs = 0;
        if (retByPtr) {
            argRegs[nArgRegs] = retSlot;
            nArgRegs += 1;
        }

        bool fnNeedsThis = funcHasThisParam(fnSym);
        int thisReg = 0;
        if (fnNeedsThis) {
            if (isMethod && recvNode > 0) {
                int rty = resolveExprType(recvNode, scopeId);
                if (rty > 0 && (g_types[rty].kind == TypeKind.TY_CLASS || g_types[rty].kind == TypeKind.TY_PTR)) {
                    PirVal rv = emitExpr(e, recvNode, scopeId);
                    thisReg = emitCoerce(e, rv, g_ty_voidptr);
                    if (g_types[rty].kind == TypeKind.TY_PTR && g_types[rty].elem > 0 &&
                        g_types[g_types[rty].elem].kind == TypeKind.TY_CLASS) {
                        int dr = freshReg(e);
                        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, dr);
                        sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, thisReg); sbStr(e.bodyBuf, ", align 8\n");
                        thisReg = dr;
                    }
                } else {
                    int lt = 0;
                    thisReg = emitLValue(e, recvNode, scopeId, lt);
                }
            } else {
                int treg = emitLoadCurrentThis(e, scopeId);
                thisReg = (treg > 0) ? treg : emitConstNull(e);
            }
            argRegs[nArgRegs] = thisReg;
            nArgRegs += 1;
        }

        int plen = (ft > 0) ? g_types[ft].pLen : 0;
        int fnNode = g_syms[fnSym].nodeId;
        int pOff = 0;
        if (isUfcs && !fnNeedsThis && recvNode > 0 && plen > 0) {
            int pty = (plen > 0) ? g_type_params[g_types[ft].pStart].typeId : g_ty_i64;
            int pfl = (plen > 0) ? g_type_params[g_types[ft].pStart].flags : 0;
            if ((pfl & (AttrFlags.AF_REF | AttrFlags.AF_OUT)) != 0) {
                int lt = 0;
                argRegs[nArgRegs] = emitLValue(e, recvNode, scopeId, lt);
            } else {
                PirVal rv = emitExpr(e, recvNode, scopeId);
                if (isAggValueType(pty)) {
                    int tmp = emitAllocaBytes(e, g_types[pty].size, g_types[pty].alignBytes);
                    emitStoreToAddr(e, tmp, rv, pty);
                    argRegs[nArgRegs] = tmp;
                } else {
                    argRegs[nArgRegs] = emitCoerce(e, rv, pty);
                }
            }
            nArgRegs += 1;
            pOff = 1;
        }

        int totalParams = ((g_syms[fnSym].flags & AttrFlags.AF_VARIADIC) != 0 && akl + pOff > plen)
                          ? (akl + pOff) : plen;
        for (int i = pOff; i < totalParams && nArgRegs < 64; i++) {
            int ai = i - pOff;
            int argNode = (ai < akl) ? g_kids[aks + ai] : 0;
            if (argNode == 0 && fnNode > 0 && i < g_nodes[fnNode].kidsLen) {
                int prm = g_kids[g_nodes[fnNode].kidsStart + i];
                argNode = g_nodes[prm].b; // default parameter expression!
            }
            int pty = (i < plen) ? g_type_params[g_types[ft].pStart + i].typeId : (argNode > 0 ? resolveExprType(argNode, scopeId) : g_ty_i64);
            int pfl = (i < plen) ? g_type_params[g_types[ft].pStart + i].flags : 0;
            // D typesafe variadic slice parameter: `T[] args...` (e.g. FileName.buildPath(const(char)[][] paths...))
            if ((pfl & AttrFlags.AF_VARIADIC) != 0 && pty > 0 && g_types[pty].kind == TypeKind.TY_SLICE) {
                int rem = akl - ai;
                if (rem < 0) rem = 0;
                bool passSingleSlice = false;
                if (rem == 1) {
                    int singleTy = resolveExprType(g_kids[aks + ai], scopeId);
                    if (singleTy > 0 && g_types[singleTy].kind == TypeKind.TY_SLICE &&
                        g_types[singleTy].elem == g_types[pty].elem) {
                        passSingleSlice = true;
                    }
                }
                if (passSingleSlice) {
                    PirVal av = emitExpr(e, g_kids[aks + ai], scopeId);
                    int tmp = emitAllocaBytes(e, 16, 8);
                    emitStoreToAddr(e, tmp, av, pty);
                    argRegs[nArgRegs] = tmp;
                } else {
                    int elemTy = g_types[pty].elem;
                    long esz = (elemTy > 0 && g_types[elemTy].size > 0) ? g_types[elemTy].size : 8;
                    int eal = (elemTy > 0 && g_types[elemTy].alignBytes > 0) ? g_types[elemTy].alignBytes : 8;
                    int arrPtr = 0;
                    if (rem > 0) {
                        arrPtr = emitAllocaBytes(e, esz * cast(long)rem, eal);
                        for (int vi = 0; vi < rem; vi++) {
                            PirVal av = emitExpr(e, g_kids[aks + ai + vi], scopeId);
                            int ep = emitPtrOffset(e, arrPtr, esz * cast(long)vi);
                            emitStoreToAddr(e, ep, av, elemTy);
                        }
                    } else {
                        arrPtr = emitConstNull(e);
                    }
                    int lr = emitConstInt(e, g_ty_u64, cast(long)rem);
                    int sl = emitMakeSliceSlot(e, lr, arrPtr);
                    argRegs[nArgRegs] = sl;
                }
                nArgRegs += 1;
                break;
            }
            if (argNode == 0) {
                // Missing defaulted argument: synthesize zero/null of expected PIR type
                if ((pfl & (AttrFlags.AF_REF | AttrFlags.AF_OUT)) != 0 || (!isExternC && isAggValueType(pty))) {
                    int tmp = emitAllocaBytes(e, g_types[pty].size > 0 ? g_types[pty].size : 8, 8);
                    emitZeroMem(e, tmp, g_types[pty].size > 0 ? g_types[pty].size : 8, 8);
                    argRegs[nArgRegs] = tmp;
                } else if (isPointerLikeType(pty)) {
                    argRegs[nArgRegs] = emitConstNull(e);
                } else if (isFloatType(pty)) {
                    argRegs[nArgRegs] = emitConstFloat(e, pty, 0.0);
                } else {
                    argRegs[nArgRegs] = emitConstInt(e, pty, 0);
                }
                nArgRegs += 1;
                continue;
            }
            if ((pfl & AttrFlags.AF_LAZY) != 0 && pty > 0 && g_types[pty].kind == TypeKind.TY_DELEGATE) {
                // Lazy parameter `lazy T exp`: synthesize 0-arg delegate `() { return argNode; }`
                int lamN = newNode(NodeKind.NK_LAMBDA, g_nodes[argNode].line);
                int lret = g_types[pty].elem;
                if (lret == g_ty_void) {
                    int es = newNode(NodeKind.NK_EXPR_STMT, g_nodes[argNode].line);
                    g_nodes[es].a = argNode;
                    int blk = newNode(NodeKind.NK_BLOCK, g_nodes[argNode].line);
                    KidBuf lkb; kbInit(lkb); kbPush(lkb, es); kbCommit(lkb, blk);
                    g_nodes[lamN].b = blk;
                } else {
                    g_nodes[lamN].b = argNode;
                }
                int lsym = hoistLambdaSym(lamN, scopeId, lret, pty);
                int fp = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, fp);
                sbStr(e.bodyBuf, " = addr @"); sbStr(e.bodyBuf, spAt(g_syms[lsym].mangled)); sbNl(e.bodyBuf);
                int tmp = emitAllocaBytes(e, 16, 8);
                int np = emitConstNull(e);
                sbStr(e.bodyBuf, "    store.ptr "); sbReg(e.bodyBuf, np); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, tmp); sbStr(e.bodyBuf, ", align 8\n");
                int fps = emitPtrOffset(e, tmp, 8);
                sbStr(e.bodyBuf, "    store.ptr "); sbReg(e.bodyBuf, fp); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, fps); sbStr(e.bodyBuf, ", align 8\n");
                argRegs[nArgRegs] = tmp;
            } else if ((pfl & (AttrFlags.AF_REF | AttrFlags.AF_OUT)) != 0) {
                int lt = 0;
                argRegs[nArgRegs] = emitLValue(e, argNode, scopeId, lt);
            } else if (isExternC && pty > 0 && g_types[pty].kind == TypeKind.TY_SLICE) {
                PirVal av = emitExpr(e, argNode, scopeId);
                int tmp = emitAllocaBytes(e, 16, 8);
                emitStoreToAddr(e, tmp, av, pty);
                argRegs[nArgRegs] = tmp;
            } else if (!isExternC && isAggValueType(pty)) {
                if (g_nodes[argNode].kind == NodeKind.NK_LAMBDA && g_types[pty].kind == TypeKind.TY_DELEGATE) {
                    hoistLambdaSym(argNode, scopeId, g_types[pty].elem, pty);
                }
                PirVal av = emitExpr(e, argNode, scopeId);
                int tmp = emitAllocaBytes(e, g_types[pty].size, g_types[pty].alignBytes);
                emitStoreToAddr(e, tmp, av, pty);
                argRegs[nArgRegs] = tmp;
            } else {
                PirVal av = emitExpr(e, argNode, scopeId);
                int r = (isExternC && i >= plen && av.typeId == g_ty_f32)
                        ? emitCoerce(e, av, g_ty_f64)
                        : emitCoerce(e, av, pty);
                if (r <= 0) r = isPointerLikeType(pty) ? emitConstNull(e) : emitConstInt(e, pty != g_ty_void ? pty : g_ty_i64, 0);
                argRegs[nArgRegs] = r;
            }
            nArgRegs += 1;
        }

        // Emit extern declaration if function has no body (extern(C) or forward-declared stub)
        ensureFuncExternDecl(e, fnSym);

        // Virtual dispatch if calling non-final virtual method on class instance (and not `super.foo()` / `Base.foo()`)
        bool isVariadic = (g_syms[fnSym].flags & AttrFlags.AF_VARIADIC) != 0;
        bool isSuper = isQualBaseCall || (recvNode > 0 && g_nodes[recvNode].kind == NodeKind.NK_SUPER_EXPR);
        bool useVtbl = (fnNeedsThis && !isSuper && g_syms[fnSym].vtblIdx > 0 && thisReg > 0 &&
                        g_syms[fnSym].ownerSym > 0 &&
                        (g_syms[g_syms[fnSym].ownerSym].kind == SymKind.SK_CLASS ||
                         g_syms[g_syms[fnSym].ownerSym].kind == SymKind.SK_INTERFACE));

        int resReg = -1;
        if (useVtbl) {
            int vptr = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, vptr);
            sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, thisReg); sbStr(e.bodyBuf, ", align 8\n");
            int slotPtr = emitPtrOffset(e, vptr, cast(long)(g_syms[fnSym].vtblIdx * g_ptr_size));
            int fnPtr = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, fnPtr);
            sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, slotPtr); sbStr(e.bodyBuf, ", align 8\n");

            StrBuf sig; sbInit(sig);
            sbChar(sig, '(');
            int si = 0;
            if (retByPtr) { sbStr(sig, "ptr"); si += 1; }
            if (si > 0) sbStr(sig, ", ");
            sbStr(sig, "ptr"); si += 1; // this
            for (int pi = 0; pi < plen; pi++) {
                sbStr(sig, ", ");
                int pt = g_type_params[g_types[ft].pStart + pi].typeId;
                int pf = g_type_params[g_types[ft].pStart + pi].flags;
                if ((pf & (AttrFlags.AF_REF | AttrFlags.AF_OUT)) != 0 || isAggValueType(pt)) sbStr(sig, "ptr");
                else sbStr(sig, pirScalarTy(pt));
            }
            if (isVariadic) sbStr(sig, ", ...");
            sbStr(sig, ") -> ");
            sbStr(sig, retByRef ? "ptr" : (retByPtr ? "void" : pirScalarTy(retTy)));
            sbStr(sig, (isExternC || isVariadic) ? " cc \"c\"" : " cc \"internal\"");
            int sigId = internSig(e, sig.data);
            free(sig.data);

            sbStr(e.bodyBuf, "    ");
            if (retByRef || (!retByPtr && retTy != g_ty_void)) {
                resReg = freshReg(e);
                sbReg(e.bodyBuf, resReg); sbStr(e.bodyBuf, " = ");
            }
            sbStr(e.bodyBuf, "call_indirect @__sig_"); sbInt(e.bodyBuf, cast(long)sigId);
            sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, fnPtr); sbChar(e.bodyBuf, '(');
            for (int i = 0; i < nArgRegs; i++) {
                if (i > 0) sbStr(e.bodyBuf, ", ");
                sbReg(e.bodyBuf, argRegs[i]);
            }
            sbStr(e.bodyBuf, ")\n");
        } else {
            sbStr(e.bodyBuf, "    ");
            if (retByRef || (!retByPtr && retTy != g_ty_void)) {
                resReg = freshReg(e);
                sbReg(e.bodyBuf, resReg); sbStr(e.bodyBuf, " = ");
            }
            sbStr(e.bodyBuf, "call @"); sbStr(e.bodyBuf, spAt(g_syms[fnSym].mangled)); sbChar(e.bodyBuf, '(');
            for (int i = 0; i < nArgRegs; i++) {
                if (i > 0) sbStr(e.bodyBuf, ", ");
                sbReg(e.bodyBuf, argRegs[i]);
            }
            sbStr(e.bodyBuf, ")\n");
        }

        if (retByRef) {
            if (wantRefPtr || isAggValueType(retTy)) {
                PirVal rr; rr.reg = resReg; rr.typeId = retTy; rr.isAddr = true;
                return rr;
            }
            return emitLoadFromAddr(e, resReg, retTy);
        }
        PirVal res;
        res.typeId = retTy;
        if (retByPtr) { res.reg = retSlot; res.isAddr = true; }
        else { res.reg = resReg; res.isAddr = false; }
        return res;
    }

    // Indirect call through function pointer or delegate (never recurse on synthetic zero-arg property calls!)
    if (g_nodes[nodeId].flags == 99) {
        PirVal emptyR; emptyR.reg = -1; emptyR.typeId = g_ty_void; emptyR.isAddr = false;
        return emptyR;
    }
    PirVal cv = emitExpr(e, callee, scopeId);
    int cty = cv.typeId;
    if (cv.reg <= 0 || (!isPointerLikeType(cty) && !(cty > 0 && g_types[cty].kind == TypeKind.TY_DELEGATE))) {
        PirVal emptyR; emptyR.reg = -1; emptyR.typeId = g_ty_void; emptyR.isAddr = false;
        return emptyR;
    }
    bool isDlg = (cty > 0 && g_types[cty].kind == TypeKind.TY_DELEGATE);
    int retTy = (cty > 0 && (g_types[cty].kind == TypeKind.TY_FUNC || isDlg)) ? g_types[cty].elem : g_ty_void;
    int fnPtrReg = cv.reg;
    int ctxReg = 0;
    if (isDlg && cv.isAddr) {
        ctxReg = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, ctxReg);
        sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, cv.reg); sbStr(e.bodyBuf, ", align 8\n");
        int fpSlot = emitPtrOffset(e, cv.reg, 8);
        fnPtrReg = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, fnPtrReg);
        sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, fpSlot); sbStr(e.bodyBuf, ", align 8\n");
    }
    int[64] argRegs;
    int[64] argTys;
    int nArgRegs = 0;
    int expPLen = (cty > 0 && (g_types[cty].kind == TypeKind.TY_FUNC || isDlg)) ? g_types[cty].pLen : 0;
    for (int i = 0; i < akl && nArgRegs < 64; i++) {
        PirVal av = emitExpr(e, g_kids[aks + i], scopeId);
        int expTy = (i < expPLen) ? g_type_params[g_types[cty].pStart + i].typeId : av.typeId;
        int expFl = (i < expPLen) ? g_type_params[g_types[cty].pStart + i].flags : 0;
        if ((expFl & (AttrFlags.AF_REF | AttrFlags.AF_OUT)) != 0) {
            int lt = 0;
            argRegs[nArgRegs] = emitLValue(e, g_kids[aks + i], scopeId, lt);
            argTys[nArgRegs] = g_ty_voidptr;
        } else if (isAggValueType(expTy)) {
            int tmp = emitAllocaBytes(e, g_types[expTy].size, g_types[expTy].alignBytes);
            emitStoreToAddr(e, tmp, av, expTy);
            argRegs[nArgRegs] = tmp;
            argTys[nArgRegs] = g_ty_voidptr;
        } else if (av.reg <= 0) {
            argRegs[nArgRegs] = emitConstInt(e, g_ty_i64, 0);
            argTys[nArgRegs] = g_ty_i64;
        } else if (expTy > 0 && expTy != g_ty_void) {
            argRegs[nArgRegs] = emitCoerce(e, av, expTy);
            argTys[nArgRegs] = expTy;
        } else {
            argRegs[nArgRegs] = av.reg;
            argTys[nArgRegs] = av.typeId;
        }
        nArgRegs += 1;
    }
    int resReg = -1;
    bool indRetByPtr = isAggValueType(retTy);
    if (isDlg && ctxReg > 0) {
        // Dispatch based on whether delegate has a bound object context (`&obj.method`, ctx != null)
        // or is a nested function/lambda (`&nestedFn`, ctx == null, captures via @__d_cap_*).
        int resSlot = indRetByPtr
            ? emitAllocaBytes(e, g_types[retTy].size > 0 ? g_types[retTy].size : 8,
                                 g_types[retTy].alignBytes > 0 ? g_types[retTy].alignBytes : 8)
            : ((retTy != g_ty_void) ? emitAllocaScalar(e, retTy) : 0);
        int hasCtx = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, hasCtx);
        sbStr(e.bodyBuf, " = cmp_ne.ptr "); sbReg(e.bodyBuf, ctxReg); sbStr(e.bodyBuf, ", null\n");
        int ctxLbl = freshLbl(e);
        int noCtxLbl = freshLbl(e);
        int mergeLbl = freshLbl(e);
        sbStr(e.bodyBuf, "    br "); sbReg(e.bodyBuf, hasCtx);
        sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)ctxLbl);
        sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)noCtxLbl); sbNl(e.bodyBuf);

        // Branch 1: bound method delegate (pass %__ret if indRetByPtr, then ctxReg as %this)
        emitLbl(e, ctxLbl);
        StrBuf sig1; sbInit(sig1);
        sbStr(sig1, indRetByPtr ? "(ptr, ptr" : "(ptr");
        for (int i = 0; i < nArgRegs; i++) {
            sbStr(sig1, ", ");
            sbStr(sig1, isAggValueType(argTys[i]) ? "ptr" : pirScalarTy(argTys[i]));
        }
        sbStr(sig1, ") -> "); sbStr(sig1, indRetByPtr ? "void" : pirScalarTy(retTy)); sbStr(sig1, " cc \"internal\"");
        int sigId1 = internSig(e, sig1.data);
        free(sig1.data);
        int r1 = -1;
        sbStr(e.bodyBuf, "    ");
        if (!indRetByPtr && retTy != g_ty_void) { r1 = freshReg(e); sbReg(e.bodyBuf, r1); sbStr(e.bodyBuf, " = "); }
        sbStr(e.bodyBuf, "call_indirect @__sig_"); sbInt(e.bodyBuf, cast(long)sigId1);
        sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, fnPtrReg); sbChar(e.bodyBuf, '(');
        if (indRetByPtr) { sbReg(e.bodyBuf, resSlot); sbStr(e.bodyBuf, ", "); }
        sbReg(e.bodyBuf, ctxReg);
        for (int i = 0; i < nArgRegs; i++) {
            sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, argRegs[i]);
        }
        sbStr(e.bodyBuf, ")\n");
        if (!indRetByPtr && retTy != g_ty_void) {
            PirVal v1; v1.reg = r1; v1.typeId = retTy; v1.isAddr = false;
            emitStoreToAddr(e, resSlot, v1, retTy);
        }
        sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)mergeLbl); sbNl(e.bodyBuf);

        // Branch 2: nested func / lambda delegate (no extra ctx param)
        emitLbl(e, noCtxLbl);
        StrBuf sig2; sbInit(sig2);
        sbChar(sig2, '(');
        int pcnt2 = 0;
        if (indRetByPtr) { sbStr(sig2, "ptr"); pcnt2 = 1; }
        for (int i = 0; i < nArgRegs; i++) {
            if (pcnt2 > 0) sbStr(sig2, ", ");
            sbStr(sig2, isAggValueType(argTys[i]) ? "ptr" : pirScalarTy(argTys[i]));
            pcnt2 += 1;
        }
        sbStr(sig2, ") -> "); sbStr(sig2, indRetByPtr ? "void" : pirScalarTy(retTy)); sbStr(sig2, " cc \"internal\"");
        int sigId2 = internSig(e, sig2.data);
        free(sig2.data);
        int r2 = -1;
        sbStr(e.bodyBuf, "    ");
        if (!indRetByPtr && retTy != g_ty_void) { r2 = freshReg(e); sbReg(e.bodyBuf, r2); sbStr(e.bodyBuf, " = "); }
        sbStr(e.bodyBuf, "call_indirect @__sig_"); sbInt(e.bodyBuf, cast(long)sigId2);
        sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, fnPtrReg); sbChar(e.bodyBuf, '(');
        int acnt2 = 0;
        if (indRetByPtr) { sbReg(e.bodyBuf, resSlot); acnt2 = 1; }
        for (int i = 0; i < nArgRegs; i++) {
            if (acnt2 > 0) sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, argRegs[i]);
            acnt2 += 1;
        }
        sbStr(e.bodyBuf, ")\n");
        if (!indRetByPtr && retTy != g_ty_void) {
            PirVal v2; v2.reg = r2; v2.typeId = retTy; v2.isAddr = false;
            emitStoreToAddr(e, resSlot, v2, retTy);
        }
        sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)mergeLbl); sbNl(e.bodyBuf);

        emitLbl(e, mergeLbl);
        if (indRetByPtr) {
            PirVal ar; ar.reg = resSlot; ar.typeId = retTy; ar.isAddr = true;
            return ar;
        }
        if (retTy != g_ty_void) {
            return emitLoadFromAddr(e, resSlot, retTy);
        }
        PirVal vr; vr.reg = -1; vr.typeId = g_ty_void; vr.isAddr = false;
        return vr;
    }
    int fpRetSlot = indRetByPtr
        ? emitAllocaBytes(e, g_types[retTy].size > 0 ? g_types[retTy].size : 8,
                             g_types[retTy].alignBytes > 0 ? g_types[retTy].alignBytes : 8)
        : 0;
    StrBuf sig; sbInit(sig);
    sbChar(sig, '(');
    int pcnt = 0;
    if (indRetByPtr) { sbStr(sig, "ptr"); pcnt = 1; }
    for (int i = 0; i < nArgRegs; i++) {
        if (pcnt > 0) sbStr(sig, ", ");
        sbStr(sig, isAggValueType(argTys[i]) ? "ptr" : pirScalarTy(argTys[i]));
        pcnt += 1;
    }
    sbStr(sig, ") -> "); sbStr(sig, indRetByPtr ? "void" : pirScalarTy(retTy)); sbStr(sig, " cc \"internal\"");
    int sigId = internSig(e, sig.data);
    free(sig.data);
    sbStr(e.bodyBuf, "    ");
    if (!indRetByPtr && retTy != g_ty_void) { resReg = freshReg(e); sbReg(e.bodyBuf, resReg); sbStr(e.bodyBuf, " = "); }
    sbStr(e.bodyBuf, "call_indirect @__sig_"); sbInt(e.bodyBuf, cast(long)sigId);
    sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, fnPtrReg); sbChar(e.bodyBuf, '(');
    int acnt = 0;
    if (indRetByPtr) { sbReg(e.bodyBuf, fpRetSlot); acnt = 1; }
    for (int i = 0; i < nArgRegs; i++) {
        if (acnt > 0) sbStr(e.bodyBuf, ", ");
        sbReg(e.bodyBuf, argRegs[i]);
        acnt += 1;
    }
    sbStr(e.bodyBuf, ")\n");
    PirVal r;
    r.typeId = retTy;
    if (indRetByPtr) { r.reg = fpRetSlot; r.isAddr = true; }
    else { r.reg = resReg; r.isAddr = false; }
    return r;
}

// =========================================================================
// Main Expression Emitter
// =========================================================================

PirVal emitToCStringThen(ref EmitCtx e, int srcNode, int dgNode, int scopeId) {
    PirVal res; res.reg = -1; res.typeId = g_ty_void; res.isAddr = false;
    PirVal sv = emitExpr(e, srcNode, scopeId);
    int saddr = ensureSliceAddr(e, sv);
    int slen = freshReg(e);
    sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, slen);
    sbStr(e.bodyBuf, " = load.i64 "); sbReg(e.bodyBuf, saddr); sbStr(e.bodyBuf, ", align 8\n");
    int sps = emitPtrOffset(e, saddr, 8);
    int sptr = freshReg(e);
    sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, sptr);
    sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, sps); sbStr(e.bodyBuf, ", align 8\n");
    int len1 = freshReg(e);
    sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, len1);
    sbStr(e.bodyBuf, " = add.i64 "); sbReg(e.bodyBuf, slen); sbStr(e.bodyBuf, ", 1 [wrap]\n");
    ensureRtExtern(e, "malloc", "extern func @malloc(%n: i64) -> ptr cc \"c\"");
    ensureRtExtern(e, "free", "extern func @free(%p: ptr) -> void cc \"c\"");
    ensureRtExtern(e, "memcpy", "extern func @memcpy(%dst: ptr, %src: ptr, %n: i64) -> ptr cc \"c\"");
    int buf = freshReg(e);
    sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, buf);
    sbStr(e.bodyBuf, " = call @malloc("); sbReg(e.bodyBuf, len1); sbStr(e.bodyBuf, ")\n");
    int hasBytes = freshReg(e);
    sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, hasBytes);
    sbStr(e.bodyBuf, " = cmp_gt_u.i64 "); sbReg(e.bodyBuf, slen); sbStr(e.bodyBuf, ", 0\n");
    int cpLbl = freshLbl(e);
    int dnLbl = freshLbl(e);
    sbStr(e.bodyBuf, "    br "); sbReg(e.bodyBuf, hasBytes);
    sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)cpLbl);
    sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)dnLbl); sbNl(e.bodyBuf);
    emitLbl(e, cpLbl);
    int ign = freshReg(e);
    sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, ign);
    sbStr(e.bodyBuf, " = call @memcpy("); sbReg(e.bodyBuf, buf); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, sptr); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, slen); sbStr(e.bodyBuf, ")\n");
    sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)dnLbl); sbNl(e.bodyBuf);
    emitLbl(e, dnLbl);
    int nulPtr = emitPtrOffsetReg(e, buf, slen, 1);
    int z8 = emitConstInt(e, g_ty_u8, 0);
    sbStr(e.bodyBuf, "    store.i8 "); sbReg(e.bodyBuf, z8); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, nulPtr); sbStr(e.bodyBuf, ", align 1\n");
    int vSlice = emitMakeSliceSlot(e, len1, buf);

    if (dgNode > 0 && g_nodes[dgNode].kind == NodeKind.NK_LAMBDA && g_nodes[dgNode].b > 0) {
        int subSc = newScope(scopeId, g_scopes[scopeId].ownerSym);
        if (g_nodes[dgNode].kidsLen >= 1) {
            int pNode = g_kids[g_nodes[dgNode].kidsStart];
            int ps = newSym(SymKind.SK_PARAM, g_nodes[pNode].name, subSc, pNode);
            g_syms[ps].typeId = g_ty_string;
            g_syms[ps].state = 2;
            g_syms[ps].localSlot = vSlice;
        }
        int b = g_nodes[dgNode].b;
        if (g_nodes[b].kind == NodeKind.NK_BLOCK && g_nodes[b].kidsLen == 1 &&
            g_nodes[g_kids[g_nodes[b].kidsStart]].kind == NodeKind.NK_RETURN) {
            int retExpr = g_nodes[g_kids[g_nodes[b].kidsStart]].a;
            if (retExpr > 0) res = emitExpr(e, retExpr, subSc);
        } else if (g_nodes[b].kind == NodeKind.NK_BLOCK) {
            emitStmt(e, b, subSc);
        } else {
            res = emitExpr(e, b, subSc);
        }
    }
    if (!e.terminated) {
        sbStr(e.bodyBuf, "    call @free("); sbReg(e.bodyBuf, buf); sbStr(e.bodyBuf, ")\n");
    }
    return res;
}

PirVal emitExpr(ref EmitCtx e, int nodeId, int scopeId) {
    PirVal res;
    res.reg = -1;
    res.typeId = g_ty_void;
    res.isAddr = false;
    if (nodeId <= 0) return res;
    ensureLive(e);

    int k = g_nodes[nodeId].kind;
    int ty = resolveExprType(nodeId, scopeId);
    res.typeId = ty;

    if (k == NodeKind.NK_INT_LIT || k == NodeKind.NK_CHAR_LIT) {
        res.reg = emitConstInt(e, ty, cast(long)g_nodes[nodeId].ival);
        return res;
    }
    if (k == NodeKind.NK_BOOL_LIT) {
        res.reg = emitConstInt(e, g_ty_bool, g_nodes[nodeId].ival != 0 ? 1 : 0);
        return res;
    }
    if (k == NodeKind.NK_FLOAT_LIT) {
        res.reg = emitConstFloat(e, ty, g_nodes[nodeId].fval);
        return res;
    }
    if (k == NodeKind.NK_NULL_LIT) {
        res.reg = emitConstNull(e);
        return res;
    }
    if (k == NodeKind.NK_DOLLAR_EXPR) {
        res.reg = (e.curDollarReg > 0) ? e.curDollarReg : emitConstInt(e, g_ty_u64, 0);
        res.typeId = g_ty_u64;
        return res;
    }
    if (k == NodeKind.NK_STR_LIT) {
        long slen = cast(long)g_nodes[nodeId].ival;
        int sid = emitStrDataGlobal(e, spAt(g_nodes[nodeId].name), slen);
        int ptrReg = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, ptrReg);
        sbStr(e.bodyBuf, " = addr @__d_str_"); sbInt(e.bodyBuf, cast(long)sid); sbNl(e.bodyBuf);
        int lenReg = emitConstInt(e, g_ty_u64, slen);
        res.reg = emitMakeSliceSlot(e, lenReg, ptrReg);
        res.typeId = g_ty_string;
        res.isAddr = true;
        return res;
    }
    if (k == NodeKind.NK_TRAITS_EXPR && spEqStr(g_nodes[nodeId].name, "initSymbol") && g_nodes[nodeId].kidsLen >= 1) {
        int tid = resolveTypeNode(g_kids[g_nodes[nodeId].kidsStart], scopeId);
        if (tid > 0 && g_types[tid].kind == TypeKind.TY_CLASS && g_types[tid].sym > 0) {
            int cs = g_types[tid].sym;
            layoutClassAndVtable(cs);
            long sz = g_syms[cs].offset;
            if (sz < 16) sz = 16;
            int pr = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, pr);
            sbStr(e.bodyBuf, " = addr @__d_init_"); sbInt(e.bodyBuf, cast(long)cs); sbNl(e.bodyBuf);
            int lr = emitConstInt(e, g_ty_u64, sz);
            res.reg = emitMakeSliceSlot(e, lr, pr);
            res.typeId = makeSliceType(g_ty_u8);
            res.isAddr = true;
            return res;
        }
    }
    if (k == NodeKind.NK_SPECIAL_TOK || k == NodeKind.NK_IMPORT_EXPR ||
        k == NodeKind.NK_IS_EXPR || k == NodeKind.NK_TRAITS_EXPR) {
        CtEnv env; env.nVars = 0; env.returned = false; env.depth = 0;
        CtVal cv = evalCtfeExpr(nodeId, scopeId, env);
        if (cv.kind == CtValKind.CV_STR) {
            int sid = emitStrDataGlobal(e, spAt(cv.strOff), cast(long)cv.strLen);
            int ptrReg = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, ptrReg);
            sbStr(e.bodyBuf, " = addr @__d_str_"); sbInt(e.bodyBuf, cast(long)sid); sbNl(e.bodyBuf);
            int lenReg = emitConstInt(e, g_ty_u64, cast(long)cv.strLen);
            res.reg = emitMakeSliceSlot(e, lenReg, ptrReg);
            res.typeId = g_ty_string;
            res.isAddr = true;
            return res;
        }
        res.reg = emitConstInt(e, ty, cv.ival);
        return res;
    }
    if (k == NodeKind.NK_THIS_EXPR || k == NodeKind.NK_SUPER_EXPR) {
        int treg = emitLoadCurrentThis(e, scopeId);
        res.reg = (treg > 0) ? treg : emitConstNull(e);
        if (k == NodeKind.NK_THIS_EXPR && res.typeId > 0) {
            if (g_types[res.typeId].kind == TypeKind.TY_PTR && g_types[res.typeId].elem > 0 &&
                g_types[g_types[res.typeId].elem].kind == TypeKind.TY_STRUCT) {
                res.typeId = g_types[res.typeId].elem;
                res.isAddr = true;
            } else if (g_types[res.typeId].kind == TypeKind.TY_STRUCT) {
                res.isAddr = true;
            }
        }
        return res;
    }
    if (k == NodeKind.NK_IDENT_EXPR) {
        if (spEqStr(g_nodes[nodeId].name, "__ctfe")) {
            res.reg = emitConstInt(e, g_ty_bool, 0);
            res.typeId = g_ty_bool;
            return res;
        }
        int sym = (g_nodes[nodeId].flags == 1) ? scopeLookupModule(scopeId, g_nodes[nodeId].name)
                                               : scopeLookup(scopeId, g_nodes[nodeId].name);
        sym = unwrapAliasSym(sym);
        if (sym > 0) {
            if (g_syms[sym].kind == SymKind.SK_ENUM_MEM) {
                if ((g_syms[sym].flags & 0x40000000) != 0 && g_syms[sym].nodeId > 0 && g_nodes[g_syms[sym].nodeId].b > 0) {
                    return emitExpr(e, g_nodes[g_syms[sym].nodeId].b, g_syms[sym].scopeId);
                }
                if (g_syms[sym].cstrOff > 0) {
                    int sid = emitStrDataGlobal(e, spAt(g_syms[sym].cstrOff), cast(long)g_syms[sym].cstrLen);
                    int pr = freshReg(e);
                    sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, pr);
                    sbStr(e.bodyBuf, " = addr @__d_str_"); sbInt(e.bodyBuf, cast(long)sid); sbNl(e.bodyBuf);
                    int lr = emitConstInt(e, g_ty_u64, cast(long)g_syms[sym].cstrLen);
                    res.reg = emitMakeSliceSlot(e, lr, pr);
                    res.typeId = g_ty_string;
                    res.isAddr = true;
                    return res;
                }
                res.reg = emitConstInt(e, g_syms[sym].typeId, cast(long)g_syms[sym].cval);
                res.typeId = g_syms[sym].typeId;
                return res;
            }
            if (g_syms[sym].kind == SymKind.SK_FUNC) {
                // Auto-invoke zero-required-arg property function (including functions where all params have defaults,
                // e.g. `toPrettyChars(bool qualifyTypes = false, bool keepOneMember = false)`);
                // otherwise return its address.
                int fty = g_syms[sym].typeId;
                int plen = (fty > 0) ? g_types[fty].pLen : 0;
                int fnN = g_syms[sym].nodeId;
                bool zeroReq = (fnN > 0);
                for (int pi = 0; pi < plen && zeroReq; pi++) {
                    if (pi >= g_nodes[fnN].kidsLen || g_nodes[g_kids[g_nodes[fnN].kidsStart + pi]].b == 0) {
                        zeroReq = false;
                    }
                }
                if (zeroReq) {
                    int synthCall = newNode(NodeKind.NK_CALL, g_nodes[nodeId].line);
                    g_nodes[synthCall].a = nodeId;
                    g_nodes[synthCall].flags = 99;
                    return emitCallExpr(e, synthCall, scopeId);
                }
                ensureFuncExternDecl(e, sym);
                int r = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
                sbStr(e.bodyBuf, " = addr @"); sbStr(e.bodyBuf, spAt(g_syms[sym].mangled)); sbNl(e.bodyBuf);
                res.reg = r;
                res.typeId = g_syms[sym].typeId;
                return res;
            }
        }
        int lt = 0;
        int addr = emitLValue(e, nodeId, scopeId, lt);
        return emitLoadFromAddr(e, addr, lt);
    }

    if (k == NodeKind.NK_DOT) {
        int mem = g_nodes[nodeId].name;
        // Compile-time properties (do NOT shadow real struct/class/module members like `Id.max`, `Id.min`, `IntRange.max`!)
        bool isFloatPropName = spEqStr(mem, "min_normal") || spEqStr(mem, "nan") ||
                               spEqStr(mem, "infinity") || spEqStr(mem, "epsilon") ||
                               spEqStr(mem, "dig") || spEqStr(mem, "mant_dig") ||
                               spEqStr(mem, "max_exp") || spEqStr(mem, "min_exp") ||
                               spEqStr(mem, "max_10_exp") || spEqStr(mem, "min_10_exp");
        bool isPropName = spEqStr(mem, "sizeof") || spEqStr(mem, "alignof") ||
                          spEqStr(mem, "min") || spEqStr(mem, "max") || spEqStr(mem, "init") ||
                          isFloatPropName;
        bool hasRealMember = false;
        int lhsTypeForProp = 0;
        if (isPropName && !spEqStr(mem, "sizeof") && !spEqStr(mem, "alignof")) {
            int psym = unwrapAliasSym(resolveSymInExpr(nodeId, scopeId));
            if (psym > 0 && (g_syms[psym].kind == SymKind.SK_VAR || g_syms[psym].kind == SymKind.SK_FIELD || g_syms[psym].kind == SymKind.SK_FUNC)) {
                hasRealMember = true;
            }
            if (!hasRealMember) {
                lhsTypeForProp = resolveTypeNode(g_nodes[nodeId].a, scopeId);
                int btTmp = resolveExprType(g_nodes[nodeId].a, scopeId);
                if (lhsTypeForProp <= 0 || lhsTypeForProp == g_ty_err) lhsTypeForProp = btTmp;
                int rm = unwrapAliasSym(lookupMemberSym(btTmp, mem, scopeId));
                if (rm > 0 && (g_syms[rm].kind == SymKind.SK_VAR || g_syms[rm].kind == SymKind.SK_FIELD || g_syms[rm].kind == SymKind.SK_FUNC)) {
                    hasRealMember = true;
                }
            }
        }
        if (!hasRealMember && (isFloatPropName || spEqStr(mem, "max")) && lhsTypeForProp > 0 && isFloatType(lhsTypeForProp)) {
            bool isF32 = (g_types[lhsTypeForProp].kind == TypeKind.TY_F32);
            if (spEqStr(mem, "dig")) { res.reg = emitConstInt(e, g_ty_i32, isF32 ? 6 : 15); res.typeId = g_ty_i32; return res; }
            if (spEqStr(mem, "mant_dig")) { res.reg = emitConstInt(e, g_ty_i32, isF32 ? 24 : 53); res.typeId = g_ty_i32; return res; }
            if (spEqStr(mem, "max_exp")) { res.reg = emitConstInt(e, g_ty_i32, isF32 ? 128 : 1024); res.typeId = g_ty_i32; return res; }
            if (spEqStr(mem, "min_exp")) { res.reg = emitConstInt(e, g_ty_i32, isF32 ? -125 : -1021); res.typeId = g_ty_i32; return res; }
            if (spEqStr(mem, "max_10_exp")) { res.reg = emitConstInt(e, g_ty_i32, isF32 ? 38 : 308); res.typeId = g_ty_i32; return res; }
            if (spEqStr(mem, "min_10_exp")) { res.reg = emitConstInt(e, g_ty_i32, isF32 ? -37 : -307); res.typeId = g_ty_i32; return res; }
            long bits = 0;
            if (isF32) {
                if (spEqStr(mem, "max")) bits = 2139095039;
                else if (spEqStr(mem, "min_normal")) bits = 8388608;
                else if (spEqStr(mem, "nan")) bits = 2143289344;
                else if (spEqStr(mem, "infinity")) bits = 2139095040;
                else if (spEqStr(mem, "epsilon")) bits = 872415232;
                int ir = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, ir); sbStr(e.bodyBuf, " = const.i32 "); sbInt(e.bodyBuf, bits); sbNl(e.bodyBuf);
                int fr = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, fr); sbStr(e.bodyBuf, " = bitcast.f32 "); sbReg(e.bodyBuf, ir); sbNl(e.bodyBuf);
                res.reg = fr; res.typeId = g_ty_f32; return res;
            } else {
                if (spEqStr(mem, "max")) bits = 9218868437227405311L;
                else if (spEqStr(mem, "min_normal")) bits = 4503599627370496L;
                else if (spEqStr(mem, "nan")) bits = 9221120237041090560L;
                else if (spEqStr(mem, "infinity")) bits = 9218868437227405312L;
                else if (spEqStr(mem, "epsilon")) bits = 4372995238176751616L;
                int ir = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, ir); sbStr(e.bodyBuf, " = const.i64 "); sbInt(e.bodyBuf, bits); sbNl(e.bodyBuf);
                int fr = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, fr); sbStr(e.bodyBuf, " = bitcast.f64 "); sbReg(e.bodyBuf, ir); sbNl(e.bodyBuf);
                res.reg = fr; res.typeId = g_ty_f64; return res;
            }
        }
        if (!hasRealMember && (spEqStr(mem, "sizeof") || spEqStr(mem, "alignof") || spEqStr(mem, "min") || spEqStr(mem, "max"))) {
            CtEnv env; env.nVars = 0; env.returned = false; env.depth = 0;
            CtVal cv = evalCtfeExpr(nodeId, scopeId, env);
            res.reg = emitConstInt(e, ty, cv.ival);
            return res;
        }
        if (!hasRealMember && spEqStr(mem, "init")) {
            if (isAggValueType(ty)) {
                int slot = emitAllocaBytes(e, g_types[ty].size, g_types[ty].alignBytes);
                emitZeroMem(e, slot, g_types[ty].size, g_types[ty].alignBytes);
                if (g_types[ty].kind == TypeKind.TY_STRUCT && g_types[ty].sym > 0) {
                    emitInitStructDefaults(e, slot, g_types[ty].sym, scopeId, 0);
                }
                res.reg = slot; res.isAddr = true; return res;
            }
            if (isPointerLikeType(ty)) { res.reg = emitConstNull(e); return res; }
            if (isFloatType(ty)) { res.reg = emitConstFloat(e, ty, 0.0); return res; }
            res.reg = emitConstInt(e, ty, 0);
            return res;
        }
        // Enum member / scoped constant
        if (spEqStr(mem, "initializer") && g_nodes[g_nodes[nodeId].a].kind == NodeKind.NK_TYPEID_EXPR) {
            int tid = resolveTypeNode(g_nodes[g_nodes[nodeId].a].a, scopeId);
            if (tid > 0 && g_types[tid].kind == TypeKind.TY_CLASS && g_types[tid].sym > 0) {
                int cs = g_types[tid].sym;
                layoutClassAndVtable(cs);
                long sz = g_syms[cs].offset;
                if (sz < 16) sz = 16;
                int pr = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, pr);
                sbStr(e.bodyBuf, " = addr @__d_init_"); sbInt(e.bodyBuf, cast(long)cs); sbNl(e.bodyBuf);
                int lr = emitConstInt(e, g_ty_u64, sz);
                res.reg = emitMakeSliceSlot(e, lr, pr);
                res.typeId = makeSliceType(g_ty_u8);
                res.isAddr = true;
                return res;
            }
        }
        int qsym = unwrapAliasSym(resolveSymInExpr(nodeId, scopeId));
        if (qsym > 0 && g_syms[qsym].kind == SymKind.SK_ENUM_MEM) {
            if ((g_syms[qsym].flags & 0x40000000) != 0 && g_syms[qsym].nodeId > 0 && g_nodes[g_syms[qsym].nodeId].b > 0) {
                return emitExpr(e, g_nodes[g_syms[qsym].nodeId].b, g_syms[qsym].scopeId);
            }
            if (g_syms[qsym].cstrOff > 0) {
                int sid = emitStrDataGlobal(e, spAt(g_syms[qsym].cstrOff), cast(long)g_syms[qsym].cstrLen);
                int pr = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, pr);
                sbStr(e.bodyBuf, " = addr @__d_str_"); sbInt(e.bodyBuf, cast(long)sid); sbNl(e.bodyBuf);
                int lr = emitConstInt(e, g_ty_u64, cast(long)g_syms[qsym].cstrLen);
                res.reg = emitMakeSliceSlot(e, lr, pr);
                res.typeId = g_ty_string; res.isAddr = true; return res;
            }
            res.reg = emitConstInt(e, g_syms[qsym].typeId, cast(long)g_syms[qsym].cval);
            res.typeId = g_syms[qsym].typeId;
            return res;
        }
        int bt = resolveExprType(g_nodes[nodeId].a, scopeId);
        // Slice / StaticArray / AA properties: .length, .ptr, .dup, .idup
        if (bt > 0 && g_types[bt].kind == TypeKind.TY_SARRAY) {
            if (spEqStr(mem, "length")) {
                res.reg = emitConstInt(e, g_ty_u64, g_types[bt].arrLen);
                res.typeId = g_ty_u64; return res;
            }
            if (spEqStr(mem, "ptr")) {
                int lt = 0;
                res.reg = emitLValue(e, g_nodes[nodeId].a, scopeId, lt);
                res.typeId = makePtrType(g_types[bt].elem); return res;
            }
        }
        if (bt > 0 && g_types[bt].kind == TypeKind.TY_SLICE) {
            PirVal sv = emitExpr(e, g_nodes[nodeId].a, scopeId);
            int saddr = ensureSliceAddr(e, sv);
            if (spEqStr(mem, "length")) {
                int r = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
                sbStr(e.bodyBuf, " = load.i64 "); sbReg(e.bodyBuf, saddr); sbStr(e.bodyBuf, ", align 8\n");
                res.reg = r; res.typeId = g_ty_u64; return res;
            }
            if (spEqStr(mem, "ptr")) {
                int ps = emitPtrOffset(e, saddr, 8);
                int r = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
                sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, ps); sbStr(e.bodyBuf, ", align 8\n");
                res.reg = r; res.typeId = makePtrType(g_types[bt].elem); return res;
            }
            if (spEqStr(mem, "dup") || spEqStr(mem, "idup")) {
                ensureRtExtern(e, "_d_arraydup",
                    "extern func @_d_arraydup(%esz: i64, %src: ptr, %len: i64) -> ptr cc \"c\"");
                int lr = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, lr);
                sbStr(e.bodyBuf, " = load.i64 "); sbReg(e.bodyBuf, saddr); sbStr(e.bodyBuf, ", align 8\n");
                int ps = emitPtrOffset(e, saddr, 8);
                int pr = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, pr);
                sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, ps); sbStr(e.bodyBuf, ", align 8\n");
                long esz = g_types[g_types[bt].elem].size;
                int er = emitConstInt(e, g_ty_u64, esz > 0 ? esz : 1);
                int np = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, np);
                sbStr(e.bodyBuf, " = call @_d_arraydup(");
                sbReg(e.bodyBuf, er); sbStr(e.bodyBuf, ", ");
                sbReg(e.bodyBuf, pr); sbStr(e.bodyBuf, ", ");
                sbReg(e.bodyBuf, lr); sbStr(e.bodyBuf, ")\n");
                res.reg = emitMakeSliceSlot(e, lr, np);
                res.typeId = bt; res.isAddr = true; return res;
            }
        }
        if (bt > 0 && g_types[bt].kind == TypeKind.TY_AARRAY && spEqStr(mem, "length")) {
            PirVal av = emitExpr(e, g_nodes[nodeId].a, scopeId);
            ensureRtExtern(e, "_d_aa_len", "extern func @_d_aa_len(%aa: ptr) -> i64 cc \"c\"");
            int r = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
            sbStr(e.bodyBuf, " = call @_d_aa_len("); sbReg(e.bodyBuf, av.reg); sbStr(e.bodyBuf, ")\n");
            res.reg = r; res.typeId = g_ty_u64; return res;
        }
        // Zero-arg property method call (`obj.prop` where `prop` is SK_FUNC or SK_TEMPLATE)
        int msym = unwrapAliasSym(lookupMemberSym(bt, mem, scopeId));
        if (msym > 0 && (g_syms[msym].kind == SymKind.SK_FUNC || g_syms[msym].kind == SymKind.SK_TEMPLATE)) {
            int synthCall = newNode(NodeKind.NK_CALL, g_nodes[nodeId].line);
            g_nodes[synthCall].a = nodeId;
            g_nodes[synthCall].flags = 99;
            return emitCallExpr(e, synthCall, scopeId);
        }
        // Parenthesis-less UFCS call (`x.toDString`, `x.xarraydup`, `x.arraydup`, `loc.SourceLoc`!)
        if (msym == 0) {
            int ufsym = unwrapAliasSym(scopeLookupUfcs(scopeId, mem));
            if (ufsym > 0 && (g_syms[ufsym].kind == SymKind.SK_FUNC || g_syms[ufsym].kind == SymKind.SK_TEMPLATE)) {
                int synthCall = newNode(NodeKind.NK_CALL, g_nodes[nodeId].line);
                g_nodes[synthCall].a = nodeId;
                g_nodes[synthCall].flags = 99;
                return emitCallExpr(e, synthCall, scopeId);
            }
            if (ufsym > 0 && g_syms[ufsym].kind == SymKind.SK_STRUCT) {
                int idN = newNode(NodeKind.NK_IDENT_EXPR, g_nodes[nodeId].line);
                g_nodes[idN].name = mem;
                int synthCall = newNode(NodeKind.NK_CALL, g_nodes[nodeId].line);
                g_nodes[synthCall].a = idN;
                KidBuf akb; kbInit(akb);
                kbPush(akb, g_nodes[nodeId].a);
                kbCommit(akb, synthCall);
                return emitCallExpr(e, synthCall, scopeId);
            }
        }
        // `alias this` member/property forwarding (e.g. `SmallBuffer.length` -> `this.extent.length`)
        if (msym == 0 && bt > 0) {
            int sbt = (g_types[bt].kind == TypeKind.TY_PTR) ? g_types[bt].elem : bt;
            if (sbt > 0 && (g_types[sbt].kind == TypeKind.TY_STRUCT || g_types[sbt].kind == TypeKind.TY_CLASS) && g_types[sbt].sym > 0) {
                int stSym = g_types[sbt].sym;
                if (g_syms[stSym].aliasThis != 0 && g_syms[stSym].aliasThis != mem) {
                    int dot1 = newNode(NodeKind.NK_DOT, g_nodes[nodeId].line);
                    g_nodes[dot1].a = g_nodes[nodeId].a;
                    g_nodes[dot1].name = g_syms[stSym].aliasThis;
                    int dot2 = newNode(NodeKind.NK_DOT, g_nodes[nodeId].line);
                    g_nodes[dot2].a = dot1;
                    g_nodes[dot2].name = mem;
                    return emitExpr(e, dot2, scopeId);
                }
            }
        }
        // Base-class qualification (`mt.Type.getProperty(...)` -> `mt` typed as `Type`)
        if (msym == 0 && bt > 0 && g_types[bt].kind == TypeKind.TY_CLASS) {
            int clsSym = unwrapAliasSym(scopeLookup(scopeId, mem));
            if (clsSym > 0 && g_syms[clsSym].kind == SymKind.SK_CLASS && g_syms[clsSym].typeId > 0) {
                PirVal av = emitExpr(e, g_nodes[nodeId].a, scopeId);
                av.typeId = g_syms[clsSym].typeId;
                return av;
            }
        }
        // Regular field load (guard against recursion)
        int lt = 0;
        int addr = emitLValue(e, nodeId, scopeId, lt);
        return emitLoadFromAddr(e, addr, lt);
    }

    if (k == NodeKind.NK_INDEX) {
        int lt = 0;
        int addr = emitLValue(e, nodeId, scopeId, lt);
        return emitLoadFromAddr(e, addr, lt);
    }

    if (k == NodeKind.NK_SLICE) {
        int bt = resolveExprType(g_nodes[nodeId].a, scopeId);
        if (bt > 0 && g_types[bt].kind == TypeKind.TY_FUNC) bt = g_types[bt].elem;
        // Struct `opSlice()` / `opSlice(lo, hi)` or `alias this` forwarding
        if (bt > 0 && (g_types[bt].kind == TypeKind.TY_STRUCT || g_types[bt].kind == TypeKind.TY_CLASS) && g_types[bt].sym > 0) {
            int os = unwrapAliasSym(lookupMemberSym(bt, spIntern("opSlice"), scopeId));
            if (os > 0 && g_syms[os].kind == SymKind.SK_FUNC) {
                int savedDol = e.curDollarReg;
                if (g_nodes[nodeId].b > 0 && g_nodes[nodeId].c > 0) {
                    int od = unwrapAliasSym(lookupMemberSym(bt, spIntern("opDollar"), scopeId));
                    int dolName = (od > 0) ? spIntern("opDollar") : 0;
                    if (dolName == 0) {
                        int ln = unwrapAliasSym(lookupMemberSym(bt, spIntern("length"), scopeId));
                        if (ln > 0) dolName = spIntern("length");
                    }
                    if (dolName != 0) {
                        int dolDot = newNode(NodeKind.NK_DOT, g_nodes[nodeId].line);
                        g_nodes[dolDot].a = g_nodes[nodeId].a;
                        g_nodes[dolDot].name = dolName;
                        PirVal dv = emitExpr(e, dolDot, scopeId);
                        e.curDollarReg = emitCoerce(e, dv, g_ty_u64);
                    }
                }
                int dotN = newNode(NodeKind.NK_DOT, g_nodes[nodeId].line);
                g_nodes[dotN].a = g_nodes[nodeId].a;
                g_nodes[dotN].name = spIntern("opSlice");
                int callN = newNode(NodeKind.NK_CALL, g_nodes[nodeId].line);
                g_nodes[callN].a = dotN;
                if (g_nodes[nodeId].b > 0 && g_nodes[nodeId].c > 0) {
                    KidBuf akb; kbInit(akb);
                    kbPush(akb, g_nodes[nodeId].b);
                    kbPush(akb, g_nodes[nodeId].c);
                    kbCommit(akb, callN);
                }
                PirVal rv = emitCallExpr(e, callN, scopeId);
                e.curDollarReg = savedDol;
                return rv;
            }
            int stSym = g_types[bt].sym;
            if (g_syms[stSym].aliasThis != 0) {
                int dotN = newNode(NodeKind.NK_DOT, g_nodes[nodeId].line);
                g_nodes[dotN].a = g_nodes[nodeId].a;
                g_nodes[dotN].name = g_syms[stSym].aliasThis;
                int slN = newNode(NodeKind.NK_SLICE, g_nodes[nodeId].line);
                g_nodes[slN].a = dotN;
                g_nodes[slN].b = g_nodes[nodeId].b;
                g_nodes[slN].c = g_nodes[nodeId].c;
                return emitExpr(e, slN, scopeId);
            }
        }
        int basePtr = 0;
        int baseLen = 0;
        int elemTy = g_ty_u8;
        if (bt > 0 && g_types[bt].kind == TypeKind.TY_SARRAY) {
            int lt = 0;
            basePtr = emitLValue(e, g_nodes[nodeId].a, scopeId, lt);
            baseLen = emitConstInt(e, g_ty_u64, g_types[bt].arrLen);
            elemTy = g_types[bt].elem;
        } else if (bt > 0 && g_types[bt].kind == TypeKind.TY_SLICE) {
            PirVal sv = emitExpr(e, g_nodes[nodeId].a, scopeId);
            int saddr = ensureSliceAddr(e, sv);
            baseLen = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, baseLen);
            sbStr(e.bodyBuf, " = load.i64 "); sbReg(e.bodyBuf, saddr); sbStr(e.bodyBuf, ", align 8\n");
            int ps = emitPtrOffset(e, saddr, 8);
            basePtr = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, basePtr);
            sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, ps); sbStr(e.bodyBuf, ", align 8\n");
            elemTy = g_types[bt].elem;
        } else {
            PirVal pv = emitExpr(e, g_nodes[nodeId].a, scopeId);
            basePtr = emitCoerce(e, pv, g_ty_voidptr);
            baseLen = emitConstInt(e, g_ty_u64, 0);
            elemTy = (bt > 0 && g_types[bt].kind == TypeKind.TY_PTR) ? g_types[bt].elem : g_ty_u8;
        }
        int savedDollar = e.curDollarReg;
        e.curDollarReg = baseLen;
        int loReg = (g_nodes[nodeId].b > 0) ? emitCoerce(e, emitExpr(e, g_nodes[nodeId].b, scopeId), g_ty_u64)
                                            : emitConstInt(e, g_ty_u64, 0);
        int hiReg = (g_nodes[nodeId].c > 0) ? emitCoerce(e, emitExpr(e, g_nodes[nodeId].c, scopeId), g_ty_u64)
                                            : baseLen;
        e.curDollarReg = savedDollar;
        int newLen = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, newLen);
        sbStr(e.bodyBuf, " = sub.i64 "); sbReg(e.bodyBuf, hiReg); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, loReg); sbStr(e.bodyBuf, " [wrap]\n");
        long esz = (elemTy > 0 && g_types[elemTy].size > 0) ? g_types[elemTy].size : 1;
        int newPtr = emitPtrOffsetReg(e, basePtr, loReg, esz);
        res.reg = emitMakeSliceSlot(e, newLen, newPtr);
        res.typeId = makeSliceType(elemTy);
        res.isAddr = true;
        return res;
    }

    if (k == NodeKind.NK_CAST) {
        PirVal sv = emitExpr(e, g_nodes[nodeId].b, scopeId);
        if (g_nodes[nodeId].a == 0 || ty <= 0 || ty == g_ty_void || ty == g_ty_err) {
            return sv;
        }
        // Dynamic class cast: cast(Derived)baseObj (only for extern(D) classes; extern(C++) classes have no RTTI)
        if (ty > 0 && g_types[ty].kind == TypeKind.TY_CLASS &&
            sv.typeId > 0 && g_types[sv.typeId].kind == TypeKind.TY_CLASS &&
            g_types[ty].sym != g_types[sv.typeId].sym) {
            bool isCpp = false;
            int cc = g_types[ty].sym;
            int cguard = 0;
            while (cc > 0 && cguard < 32) {
                if ((g_syms[cc].flags & AttrFlags.AF_EXTERN_CPP) != 0) { isCpp = true; break; }
                cc = g_syms[cc].baseSym; cguard += 1;
            }
            cc = g_types[sv.typeId].sym; cguard = 0;
            while (!isCpp && cc > 0 && cguard < 32) {
                if ((g_syms[cc].flags & AttrFlags.AF_EXTERN_CPP) != 0) { isCpp = true; break; }
                cc = g_syms[cc].baseSym; cguard += 1;
            }
            if (!isCpp && !typesConvertible(sv.typeId, ty)) {
                ensureRtExtern(e, "_d_dynamic_cast",
                    "extern func @_d_dynamic_cast(%obj: ptr, %ci: ptr) -> ptr cc \"c\"");
                int ciReg = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, ciReg);
                sbStr(e.bodyBuf, " = addr @__d_ci_"); sbInt(e.bodyBuf, cast(long)g_types[ty].sym); sbNl(e.bodyBuf);
                int r = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
                sbStr(e.bodyBuf, " = call @_d_dynamic_cast("); sbReg(e.bodyBuf, sv.reg); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, ciReg); sbStr(e.bodyBuf, ")\n");
                res.reg = r; res.typeId = ty; return res;
            }
        }
        // Slice cast: cast(U[])s
        if (ty > 0 && g_types[ty].kind == TypeKind.TY_SLICE && sv.isAddr &&
            sv.typeId > 0 && g_types[sv.typeId].kind == TypeKind.TY_SLICE) {
            res.reg = sv.reg; res.typeId = ty; res.isAddr = true; return res;
        }
        res.reg = emitCoerce(e, sv, ty);
        res.typeId = ty;
        return res;
    }

    if (k == NodeKind.NK_NEW) {
        int baseTy = resolveTypeNode(g_nodes[nodeId].a, scopeId);
        if (g_nodes[nodeId].flags == 1) {
            // `new T[len]`
            PirVal lv = emitExpr(e, g_nodes[nodeId].b, scopeId);
            int l64 = emitCoerce(e, lv, g_ty_u64);
            long esz = (baseTy > 0 && g_types[baseTy].size > 0) ? g_types[baseTy].size : 1;
            int bytes = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, bytes);
            sbStr(e.bodyBuf, " = mul.i64 "); sbReg(e.bodyBuf, l64); sbStr(e.bodyBuf, ", "); sbInt(e.bodyBuf, esz); sbStr(e.bodyBuf, " [wrap]\n");
            ensureRtExtern(e, "__dmd_pir_alloc", "extern func @__dmd_pir_alloc(%sz: i64) -> ptr cc \"c\"");
            int pr = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, pr);
            sbStr(e.bodyBuf, " = call @__dmd_pir_alloc("); sbReg(e.bodyBuf, bytes); sbStr(e.bodyBuf, ")\n");
            res.reg = emitMakeSliceSlot(e, l64, pr);
            res.typeId = makeSliceType(baseTy);
            res.isAddr = true;
            return res;
        }
        if (baseTy > 0 && g_types[baseTy].kind == TypeKind.TY_CLASS && g_types[baseTy].sym > 0) {
            int cs = g_types[baseTy].sym;
            layoutClassAndVtable(cs);
            ensureRtExtern(e, "_d_newclass", "extern func @_d_newclass(%ci: ptr) -> ptr cc \"c\"");
            int ciReg = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, ciReg);
            sbStr(e.bodyBuf, " = addr @__d_ci_"); sbInt(e.bodyBuf, cast(long)cs); sbNl(e.bodyBuf);
            int objReg = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, objReg);
            sbStr(e.bodyBuf, " = call @_d_newclass("); sbReg(e.bodyBuf, ciReg); sbStr(e.bodyBuf, ")\n");
            emitInitStructDefaults(e, objReg, cs, scopeId, 0);
            // Call constructor if present
            int ctor = scopeLookupLocal(g_syms[cs].ownScope, spIntern("__ctor"));
            if (ctor > 0 && g_syms[ctor].kind == SymKind.SK_FUNC) {
                ctor = selectOverload(ctor, g_nodes[nodeId].kidsStart, g_nodes[nodeId].kidsLen, scopeId);
                emitCtorCall(e, ctor, objReg, g_nodes[nodeId].kidsStart, g_nodes[nodeId].kidsLen, scopeId);
            }
            res.reg = objReg; res.typeId = baseTy; return res;
        }
        // `new Struct(...)` or `new int`
        if (baseTy > 0 && g_types[baseTy].kind == TypeKind.TY_STRUCT && g_types[baseTy].sym > 0) {
            layoutStructOrUnion(g_types[baseTy].sym);
        }
        long sz = (baseTy > 0 && g_types[baseTy].size > 0) ? g_types[baseTy].size : 8;
        ensureRtExtern(e, "__dmd_pir_alloc", "extern func @__dmd_pir_alloc(%sz: i64) -> ptr cc \"c\"");
        int szr = emitConstInt(e, g_ty_u64, sz);
        int pr = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, pr);
        sbStr(e.bodyBuf, " = call @__dmd_pir_alloc("); sbReg(e.bodyBuf, szr); sbStr(e.bodyBuf, ")\n");
        if (baseTy > 0 && g_types[baseTy].kind == TypeKind.TY_STRUCT && g_types[baseTy].sym > 0) {
            int stSym = g_types[baseTy].sym;
            emitInitStructDefaults(e, pr, stSym, scopeId, 0);
            int ctor = scopeLookupLocal(g_syms[stSym].ownScope, spIntern("__ctor"));
            if (ctor > 0 && g_syms[ctor].kind == SymKind.SK_FUNC && g_nodes[nodeId].kidsLen > 0) {
                ctor = selectOverload(ctor, g_nodes[nodeId].kidsStart, g_nodes[nodeId].kidsLen, scopeId);
                emitCtorCall(e, ctor, pr, g_nodes[nodeId].kidsStart, g_nodes[nodeId].kidsLen, scopeId);
            } else if (g_nodes[nodeId].kidsLen > 0) {
                int curF = g_scopes[g_syms[stSym].ownScope].firstSym;
                for (int ai = 0; ai < g_nodes[nodeId].kidsLen; ai++) {
                    while (curF > 0 && (g_syms[curF].kind != SymKind.SK_FIELD || g_syms[curF].name == 0 ||
                                        (g_syms[curF].flags & 0x20000000) != 0)) {
                        curF = g_syms[curF].nextInScope;
                    }
                    if (curF <= 0) break;
                    PirVal av = emitExpr(e, g_kids[g_nodes[nodeId].kidsStart + ai], scopeId);
                    int fp = emitPtrOffset(e, pr, g_syms[curF].offset);
                    emitStoreToAddr(e, fp, av, g_syms[curF].typeId);
                    curF = g_syms[curF].nextInScope;
                }
            }
        } else if (g_nodes[nodeId].kidsLen == 1) {
            PirVal av = emitExpr(e, g_kids[g_nodes[nodeId].kidsStart], scopeId);
            emitStoreToAddr(e, pr, av, baseTy);
        }
        res.reg = pr; res.typeId = makePtrType(baseTy); return res;
    }

    if (k == NodeKind.NK_UNARY) {
        int op = g_nodes[nodeId].op;
        if (op == TokKind.TK_AMP) {
            int sub = g_nodes[nodeId].a;
            int fSym = unwrapAliasSym(resolveSymInExpr(sub, scopeId));
            if (fSym > 0 && g_syms[fSym].kind == SymKind.SK_FUNC) {
                ensureFuncExternDecl(e, fSym);
                int r = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
                sbStr(e.bodyBuf, " = addr @"); sbStr(e.bodyBuf, spAt(g_syms[fSym].mangled)); sbNl(e.bodyBuf);
                // Method delegate: `&obj.method` or `&method` on current `this`
                bool isMeth = (g_syms[fSym].ownerSym > 0 &&
                               (g_syms[g_syms[fSym].ownerSym].kind == SymKind.SK_STRUCT ||
                                g_syms[g_syms[fSym].ownerSym].kind == SymKind.SK_CLASS) &&
                               (g_syms[fSym].flags & AttrFlags.AF_STATIC) == 0);
                if (isMeth) {
                    int ctxReg = 0;
                    if (g_nodes[sub].kind == NodeKind.NK_DOT) {
                        int recvN = g_nodes[sub].a;
                        int lhsSym = unwrapAliasSym(resolveSymInExpr(recvN, scopeId));
                        bool lhsIsType = (lhsSym > 0 && (g_syms[lhsSym].kind == SymKind.SK_STRUCT ||
                                                         g_syms[lhsSym].kind == SymKind.SK_CLASS ||
                                                         g_syms[lhsSym].kind == SymKind.SK_UNION ||
                                                         g_syms[lhsSym].kind == SymKind.SK_MODULE ||
                                                         g_syms[lhsSym].kind == SymKind.SK_IMPORT_MOD));
                        if (!lhsIsType) {
                            int rty = resolveExprType(recvN, scopeId);
                            if (rty > 0 && (g_types[rty].kind == TypeKind.TY_CLASS || g_types[rty].kind == TypeKind.TY_PTR)) {
                                PirVal rv = emitExpr(e, recvN, scopeId);
                                ctxReg = emitCoerce(e, rv, g_ty_voidptr);
                            } else {
                                int ltTmp = 0;
                                ctxReg = emitLValue(e, recvN, scopeId, ltTmp);
                            }
                        }
                    } else if (g_nodes[sub].kind == NodeKind.NK_IDENT_EXPR && e.curThisReg > 0) {
                        ctxReg = e.curThisReg;
                    }
                    if (ctxReg > 0) {
                        int slot = emitAllocaBytes(e, 16, 8);
                        sbStr(e.bodyBuf, "    store.ptr "); sbReg(e.bodyBuf, ctxReg);
                        sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, slot); sbStr(e.bodyBuf, ", align 8\n");
                        int foff = emitPtrOffset(e, slot, 8);
                        sbStr(e.bodyBuf, "    store.ptr "); sbReg(e.bodyBuf, r);
                        sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, foff); sbStr(e.bodyBuf, ", align 8\n");
                        int dt = newType(TypeKind.TY_DELEGATE, 16, 8);
                        g_types[dt].elem = (g_syms[fSym].typeId > 0) ? g_types[g_syms[fSym].typeId].elem : g_ty_void;
                        res.reg = slot;
                        res.typeId = dt;
                        res.isAddr = true;
                        return res;
                    }
                }
                res.reg = r;
                res.typeId = g_syms[fSym].typeId;
                return res;
            }
            int lt = 0;
            res.reg = emitLValue(e, sub, scopeId, lt);
            res.typeId = makePtrType(lt);
            return res;
        }
        if (op == TokKind.TK_STAR) {
            PirVal pv = emitExpr(e, g_nodes[nodeId].a, scopeId);
            if (pv.typeId > 0 && g_types[pv.typeId].kind == TypeKind.TY_FUNC) {
                return pv;
            }
            int et = (pv.typeId > 0 && g_types[pv.typeId].kind == TypeKind.TY_PTR) ? g_types[pv.typeId].elem : g_ty_i64;
            return emitLoadFromAddr(e, emitCoerce(e, pv, g_ty_voidptr), et);
        }
        if (op == TokKind.TK_PLUSPLUS || op == TokKind.TK_MINUSMINUS) {
            int lt = 0;
            int addr = emitLValue(e, g_nodes[nodeId].a, scopeId, lt);
            PirVal oldv = emitLoadFromAddr(e, addr, lt);
            int nr = oldv.reg;
            if (lt > 0 && g_types[lt].kind == TypeKind.TY_PTR) {
                long esz = g_types[g_types[lt].elem].size;
                if (esz <= 0) esz = 1;
                long delta = (op == TokKind.TK_PLUSPLUS) ? esz : -esz;
                nr = emitPtrOffset(e, oldv.reg, delta);
            } else if (isFloatType(lt)) {
                int oneF = emitConstFloat(e, lt, 1.0);
                nr = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, nr);
                sbStr(e.bodyBuf, (op == TokKind.TK_PLUSPLUS) ? " = fadd." : " = fsub.");
                sbStr(e.bodyBuf, pirScalarTy(lt)); sbChar(e.bodyBuf, ' ');
                sbReg(e.bodyBuf, oldv.reg); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, oneF); sbNl(e.bodyBuf);
            } else if (isIntType(lt)) {
                nr = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, nr);
                sbStr(e.bodyBuf, (op == TokKind.TK_PLUSPLUS) ? " = add." : " = sub.");
                sbStr(e.bodyBuf, pirScalarTy(lt)); sbChar(e.bodyBuf, ' ');
                sbReg(e.bodyBuf, oldv.reg); sbStr(e.bodyBuf, ", 1 [wrap]\n");
            }
            PirVal nv; nv.reg = nr; nv.typeId = lt; nv.isAddr = false;
            emitStoreToAddr(e, addr, nv, lt);
            res.reg = (g_nodes[nodeId].flags == 1) ? oldv.reg : nr;
            res.typeId = lt;
            return res;
        }
        PirVal sv = emitExpr(e, g_nodes[nodeId].a, scopeId);
        if (op == TokKind.TK_PLUS) return sv;
        if (op == TokKind.TK_MINUS) {
            int nt = isFloatType(sv.typeId) ? sv.typeId : (isIntType(sv.typeId) ? sv.typeId : g_ty_i64);
            int sr = emitCoerce(e, sv, nt);
            int r = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
            if (isFloatType(nt)) sbStr(e.bodyBuf, " = fneg.");
            else sbStr(e.bodyBuf, " = neg.");
            sbStr(e.bodyBuf, pirScalarTy(nt)); sbChar(e.bodyBuf, ' ');
            sbReg(e.bodyBuf, sr);
            sbNl(e.bodyBuf);
            res.reg = r; res.typeId = nt; return res;
        }
        if (op == TokKind.TK_TILDE) {
            int nt = isIntType(sv.typeId) ? sv.typeId : g_ty_i64;
            int sr = emitCoerce(e, sv, nt);
            int r = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
            sbStr(e.bodyBuf, " = not."); sbStr(e.bodyBuf, pirScalarTy(nt));
            sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, sr); sbNl(e.bodyBuf);
            res.reg = r; res.typeId = nt; return res;
        }
        if (op == TokKind.TK_BANG) {
            int b = emitCoerce(e, sv, g_ty_bool);
            int r = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
            sbStr(e.bodyBuf, " = cmp_eq.i8 "); sbReg(e.bodyBuf, b); sbStr(e.bodyBuf, ", 0\n");
            res.reg = r; res.typeId = g_ty_bool; return res;
        }
        return sv;
    }

    if (k == NodeKind.NK_BINARY) {
        int op = g_nodes[nodeId].op;
        // Short-circuit && and ||
        if (op == TokKind.TK_ANDAND || op == TokKind.TK_OROR) {
            int slot = emitAllocaScalar(e, g_ty_bool);
            PirVal lv = emitExpr(e, g_nodes[nodeId].a, scopeId);
            int lb = emitCoerce(e, lv, g_ty_bool);
            sbStr(e.bodyBuf, "    store.i8 "); sbReg(e.bodyBuf, lb);
            sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, slot); sbStr(e.bodyBuf, ", align 1\n");
            int rhsLbl = freshLbl(e);
            int endLbl = freshLbl(e);
            sbStr(e.bodyBuf, "    br "); sbReg(e.bodyBuf, lb);
            if (op == TokKind.TK_ANDAND) {
                sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)rhsLbl);
                sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)endLbl); sbNl(e.bodyBuf);
            } else {
                sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)endLbl);
                sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)rhsLbl); sbNl(e.bodyBuf);
            }
            emitLbl(e, rhsLbl);
            PirVal rv = emitExpr(e, g_nodes[nodeId].b, scopeId);
            int rb = emitCoerce(e, rv, g_ty_bool);
            sbStr(e.bodyBuf, "    store.i8 "); sbReg(e.bodyBuf, rb);
            sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, slot); sbStr(e.bodyBuf, ", align 1\n");
            sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)endLbl); sbNl(e.bodyBuf);
            emitLbl(e, endLbl);
            return emitLoadFromAddr(e, slot, g_ty_bool);
        }

        // Struct operator overloads for comparison (`opCmp`) and equality (`opEquals`)
        if (op == TokKind.TK_LT || op == TokKind.TK_LE || op == TokKind.TK_GT || op == TokKind.TK_GE ||
            op == TokKind.TK_EQEQ || op == TokKind.TK_NEQ) {
            int lt0 = resolveExprType(g_nodes[nodeId].a, scopeId);
            if (lt0 > 0 && g_types[lt0].kind == TypeKind.TY_STRUCT && g_types[lt0].sym > 0) {
                if (op == TokKind.TK_LT || op == TokKind.TK_LE || op == TokKind.TK_GT || op == TokKind.TK_GE) {
                    int cmpFn = lookupMemberSym(lt0, spIntern("opCmp"), scopeId);
                    if (cmpFn > 0) {
                        int dotN = newNode(NodeKind.NK_DOT, g_nodes[nodeId].line);
                        g_nodes[dotN].a = g_nodes[nodeId].a;
                        g_nodes[dotN].name = spIntern("opCmp");
                        int callN = newNode(NodeKind.NK_CALL, g_nodes[nodeId].line);
                        g_nodes[callN].a = dotN;
                        KidBuf kb; kbInit(kb); kbPush(kb, g_nodes[nodeId].b); kbCommit(kb, callN);
                        PirVal cr = emitCallExpr(e, callN, scopeId);
                        int ci = emitCoerce(e, cr, g_ty_i32);
                        int r = freshReg(e);
                        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
                        if (op == TokKind.TK_LT) sbStr(e.bodyBuf, " = cmp_lt_s.i32 ");
                        else if (op == TokKind.TK_LE) sbStr(e.bodyBuf, " = cmp_le_s.i32 ");
                        else if (op == TokKind.TK_GT) sbStr(e.bodyBuf, " = cmp_gt_s.i32 ");
                        else sbStr(e.bodyBuf, " = cmp_ge_s.i32 ");
                        sbReg(e.bodyBuf, ci); sbStr(e.bodyBuf, ", 0\n");
                        res.reg = r; res.typeId = g_ty_bool; return res;
                    }
                } else {
                    int eqFn = lookupMemberSym(lt0, spIntern("opEquals"), scopeId);
                    if (eqFn > 0) {
                        int dotN = newNode(NodeKind.NK_DOT, g_nodes[nodeId].line);
                        g_nodes[dotN].a = g_nodes[nodeId].a;
                        g_nodes[dotN].name = spIntern("opEquals");
                        int callN = newNode(NodeKind.NK_CALL, g_nodes[nodeId].line);
                        g_nodes[callN].a = dotN;
                        KidBuf kb; kbInit(kb); kbPush(kb, g_nodes[nodeId].b); kbCommit(kb, callN);
                        PirVal er = emitCallExpr(e, callN, scopeId);
                        int eb = emitCoerce(e, er, g_ty_bool);
                        if (op == TokKind.TK_NEQ) {
                            int nr = freshReg(e);
                            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, nr);
                            sbStr(e.bodyBuf, " = cmp_eq.i8 "); sbReg(e.bodyBuf, eb); sbStr(e.bodyBuf, ", 0\n");
                            eb = nr;
                        }
                        res.reg = eb; res.typeId = g_ty_bool; return res;
                    }
                }
            }
        }

        PirVal lv = emitExpr(e, g_nodes[nodeId].a, scopeId);
        PirVal rv = emitExpr(e, g_nodes[nodeId].b, scopeId);

        // Slice concatenation: `a ~ b`
        if (op == TokKind.TK_TILDE) {
            int slTy = (lv.typeId > 0 && g_types[lv.typeId].kind == TypeKind.TY_SLICE) ? lv.typeId :
                       (rv.typeId > 0 && g_types[rv.typeId].kind == TypeKind.TY_SLICE) ? rv.typeId : makeSliceType(lv.typeId);
            int elemTy = g_types[slTy].elem;
            long esz = (elemTy > 0 && g_types[elemTy].size > 0) ? g_types[elemTy].size : 1;
            int pair = emitAllocaBytes(e, 32, 8);
            if (lv.typeId > 0 && g_types[lv.typeId].kind == TypeKind.TY_SLICE) {
                int laddr = ensureSliceAddr(e, lv);
                emitCopyMem(e, pair, laddr, 16, 8);
            } else {
                int tmp = emitAllocaBytes(e, esz, 8);
                emitStoreToAddr(e, tmp, lv, elemTy);
                int one = emitConstInt(e, g_ty_u64, 1);
                sbStr(e.bodyBuf, "    store.i64 "); sbReg(e.bodyBuf, one); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, pair); sbStr(e.bodyBuf, ", align 8\n");
                int p1 = emitPtrOffset(e, pair, 8);
                sbStr(e.bodyBuf, "    store.ptr "); sbReg(e.bodyBuf, tmp); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, p1); sbStr(e.bodyBuf, ", align 8\n");
            }
            int pair1 = emitPtrOffset(e, pair, 16);
            if (rv.typeId > 0 && g_types[rv.typeId].kind == TypeKind.TY_SLICE) {
                int raddr = ensureSliceAddr(e, rv);
                emitCopyMem(e, pair1, raddr, 16, 8);
            } else {
                int tmp = emitAllocaBytes(e, esz, 8);
                emitStoreToAddr(e, tmp, rv, elemTy);
                int one = emitConstInt(e, g_ty_u64, 1);
                sbStr(e.bodyBuf, "    store.i64 "); sbReg(e.bodyBuf, one); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, pair1); sbStr(e.bodyBuf, ", align 8\n");
                int p2 = emitPtrOffset(e, pair1, 8);
                sbStr(e.bodyBuf, "    store.ptr "); sbReg(e.bodyBuf, tmp); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, p2); sbStr(e.bodyBuf, ", align 8\n");
            }
            int l0 = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, l0); sbStr(e.bodyBuf, " = load.i64 "); sbReg(e.bodyBuf, pair); sbStr(e.bodyBuf, ", align 8\n");
            int l1 = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, l1); sbStr(e.bodyBuf, " = load.i64 "); sbReg(e.bodyBuf, pair1); sbStr(e.bodyBuf, ", align 8\n");
            int totLen = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, totLen); sbStr(e.bodyBuf, " = add.i64 "); sbReg(e.bodyBuf, l0); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, l1); sbStr(e.bodyBuf, " [wrap]\n");
            ensureRtExtern(e, "_d_arraycatnTX",
                "extern func @_d_arraycatnTX(%esz: i64, %cnt: i64, %slices: ptr) -> ptr cc \"c\"");
            int er = emitConstInt(e, g_ty_u64, esz);
            int two = emitConstInt(e, g_ty_u64, 2);
            int np = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, np);
            sbStr(e.bodyBuf, " = call @_d_arraycatnTX(");
            sbReg(e.bodyBuf, er); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, two); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, pair); sbStr(e.bodyBuf, ")\n");
            res.reg = emitMakeSliceSlot(e, totLen, np);
            res.typeId = slTy; res.isAddr = true; return res;
        }

        // Slice equality: `a == b` or `a != b`
        if ((op == TokKind.TK_EQEQ || op == TokKind.TK_NEQ) &&
            lv.typeId > 0 && g_types[lv.typeId].kind == TypeKind.TY_SLICE &&
            rv.typeId > 0 && g_types[rv.typeId].kind == TypeKind.TY_SLICE) {
            ensureRtExtern(e, "_d_arrayeq",
                "extern func @_d_arrayeq(%esz: i64, %a: ptr, %al: i64, %b: ptr, %bl: i64) -> i32 cc \"c\"");
            long esz = g_types[g_types[lv.typeId].elem].size;
            int er = emitConstInt(e, g_ty_u64, esz > 0 ? esz : 1);
            int laddr = ensureSliceAddr(e, lv);
            int raddr = ensureSliceAddr(e, rv);
            int al = freshReg(e); sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, al); sbStr(e.bodyBuf, " = load.i64 "); sbReg(e.bodyBuf, laddr); sbStr(e.bodyBuf, ", align 8\n");
            int aps = emitPtrOffset(e, laddr, 8);
            int ap = freshReg(e); sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, ap); sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, aps); sbStr(e.bodyBuf, ", align 8\n");
            int bl = freshReg(e); sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, bl); sbStr(e.bodyBuf, " = load.i64 "); sbReg(e.bodyBuf, raddr); sbStr(e.bodyBuf, ", align 8\n");
            int bps = emitPtrOffset(e, raddr, 8);
            int bp = freshReg(e); sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, bp); sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, bps); sbStr(e.bodyBuf, ", align 8\n");
            int eq32 = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, eq32);
            sbStr(e.bodyBuf, " = call @_d_arrayeq(");
            sbReg(e.bodyBuf, er); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, ap); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, al); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, bp); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, bl); sbStr(e.bodyBuf, ")\n");
            int b = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, b);
            sbStr(e.bodyBuf, (op == TokKind.TK_EQEQ) ? " = cmp_ne.i32 " : " = cmp_eq.i32 ");
            sbReg(e.bodyBuf, eq32); sbStr(e.bodyBuf, ", 0\n");
            res.reg = b; res.typeId = g_ty_bool; return res;
        }

        // Delegate comparison against null (`dg is null`, `dg !is null`, `dg == null`, `dg != null`)
        if ((op == TokKind.TK_IS || op == TokKind.TK_NOTIS || op == TokKind.TK_EQEQ || op == TokKind.TK_NEQ) &&
            ((lv.typeId > 0 && g_types[lv.typeId].kind == TypeKind.TY_DELEGATE && rv.typeId == g_ty_null) ||
             (rv.typeId > 0 && g_types[rv.typeId].kind == TypeKind.TY_DELEGATE && lv.typeId == g_ty_null))) {
            PirVal dv = (lv.typeId > 0 && g_types[lv.typeId].kind == TypeKind.TY_DELEGATE) ? lv : rv;
            int fp = dv.reg;
            if (dv.isAddr) {
                int fps = emitPtrOffset(e, dv.reg, 8);
                fp = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, fp);
                sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, fps); sbStr(e.bodyBuf, ", align 8\n");
            }
            bool isEq = (op == TokKind.TK_IS || op == TokKind.TK_EQEQ);
            int b = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, b);
            sbStr(e.bodyBuf, isEq ? " = cmp_eq.ptr " : " = cmp_ne.ptr ");
            sbReg(e.bodyBuf, fp); sbStr(e.bodyBuf, ", null\n");
            res.reg = b; res.typeId = g_ty_bool; return res;
        }

        // Slice comparison against null (`s is null`, `s !is null`, `s == null`, `s != null`)
        if ((op == TokKind.TK_IS || op == TokKind.TK_NOTIS || op == TokKind.TK_EQEQ || op == TokKind.TK_NEQ) &&
            ((lv.typeId > 0 && g_types[lv.typeId].kind == TypeKind.TY_SLICE && rv.typeId == g_ty_null) ||
             (rv.typeId > 0 && g_types[rv.typeId].kind == TypeKind.TY_SLICE && lv.typeId == g_ty_null))) {
            PirVal sv = (lv.typeId > 0 && g_types[lv.typeId].kind == TypeKind.TY_SLICE) ? lv : rv;
            int saddr = ensureSliceAddr(e, sv);
            bool isEq = (op == TokKind.TK_IS || op == TokKind.TK_EQEQ);
            int b = freshReg(e);
            if (op == TokKind.TK_IS || op == TokKind.TK_NOTIS) {
                int ps = emitPtrOffset(e, saddr, 8);
                int pr = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, pr);
                sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, ps); sbStr(e.bodyBuf, ", align 8\n");
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, b);
                sbStr(e.bodyBuf, isEq ? " = cmp_eq.ptr " : " = cmp_ne.ptr ");
                sbReg(e.bodyBuf, pr); sbStr(e.bodyBuf, ", null\n");
            } else {
                int lr = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, lr);
                sbStr(e.bodyBuf, " = load.i64 "); sbReg(e.bodyBuf, saddr); sbStr(e.bodyBuf, ", align 8\n");
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, b);
                sbStr(e.bodyBuf, isEq ? " = cmp_eq.i64 " : " = cmp_ne.i64 ");
                sbReg(e.bodyBuf, lr); sbStr(e.bodyBuf, ", 0\n");
            }
            res.reg = b; res.typeId = g_ty_bool; return res;
        }

        // AA `key in aa`
        if (op == TokKind.TK_IN && rv.typeId > 0 && g_types[rv.typeId].kind == TypeKind.TY_AARRAY) {
            int keyTy = g_types[rv.typeId].keyType;
            int kslot = isAggValueType(keyTy) ? lv.reg : emitAllocaScalar(e, keyTy);
            if (!isAggValueType(keyTy)) emitStoreToAddr(e, kslot, lv, keyTy);
            int kkind = (keyTy > 0 && g_types[keyTy].kind == TypeKind.TY_SLICE) ? 1 : 0;
            int hReg = 0; int eqReg = 0;
            emitAAKeyOps(e, keyTy, scopeId, hReg, eqReg);
            ensureRtExtern(e, "_d_aa_in_ex",
                "extern func @_d_aa_in_ex(%aa: ptr, %key: ptr, %ksz: i64, %kk: i32, %hfn: ptr, %efn: ptr) -> ptr cc \"c\"");
            int ksz = emitConstInt(e, g_ty_u64, g_types[keyTy].size);
            int kkr = emitConstInt(e, g_ty_i32, cast(long)kkind);
            int r = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
            sbStr(e.bodyBuf, " = call @_d_aa_in_ex(");
            sbReg(e.bodyBuf, rv.reg); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, kslot); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, ksz); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, kkr); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, hReg); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, eqReg); sbStr(e.bodyBuf, ")\n");
            res.reg = r; res.typeId = makePtrType(g_types[rv.typeId].elem); return res;
        }

        // Pointer arithmetic: `p + n`, `p - n`, `p1 - p2`
        if (lv.typeId > 0 && g_types[lv.typeId].kind == TypeKind.TY_PTR &&
            (op == TokKind.TK_PLUS || op == TokKind.TK_MINUS)) {
            long esz = g_types[g_types[lv.typeId].elem].size;
            if (esz <= 0) esz = 1;
            if (op == TokKind.TK_MINUS && rv.typeId > 0 && g_types[rv.typeId].kind == TypeKind.TY_PTR) {
                int a64 = freshReg(e); sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, a64); sbStr(e.bodyBuf, " = ptrtoint.i64 "); sbReg(e.bodyBuf, lv.reg); sbNl(e.bodyBuf);
                int b64 = freshReg(e); sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, b64); sbStr(e.bodyBuf, " = ptrtoint.i64 "); sbReg(e.bodyBuf, rv.reg); sbNl(e.bodyBuf);
                int diff = freshReg(e); sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, diff); sbStr(e.bodyBuf, " = sub.i64 "); sbReg(e.bodyBuf, a64); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, b64); sbStr(e.bodyBuf, " [wrap]\n");
                if (esz > 1) {
                    int q = freshReg(e); sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, q); sbStr(e.bodyBuf, " = div_s.i64 "); sbReg(e.bodyBuf, diff); sbStr(e.bodyBuf, ", "); sbInt(e.bodyBuf, esz); sbStr(e.bodyBuf, " [trap]\n");
                    res.reg = q;
                } else {
                    res.reg = diff;
                }
                res.typeId = g_ty_i64; return res;
            }
            int idx64 = emitCoerce(e, rv, g_ty_i64);
            if (op == TokKind.TK_MINUS) {
                int neg = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, neg); sbStr(e.bodyBuf, " = neg.i64 "); sbReg(e.bodyBuf, idx64); sbNl(e.bodyBuf);
                idx64 = neg;
            }
            res.reg = emitPtrOffsetReg(e, lv.reg, idx64, esz);
            res.typeId = lv.typeId; return res;
        }

        // Pointer comparisons
        if ((isPointerLikeType(lv.typeId) || isPointerLikeType(rv.typeId)) &&
            (op == TokKind.TK_EQEQ || op == TokKind.TK_NEQ || op == TokKind.TK_IS || op == TokKind.TK_NOTIS ||
             op == TokKind.TK_LT || op == TokKind.TK_LE || op == TokKind.TK_GT || op == TokKind.TK_GE)) {
            int lp = emitCoerce(e, lv, g_ty_voidptr);
            int rp = emitCoerce(e, rv, g_ty_voidptr);
            int r = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r); sbStr(e.bodyBuf, " = ");
            if (op == TokKind.TK_EQEQ || op == TokKind.TK_IS) sbStr(e.bodyBuf, "cmp_eq.ptr ");
            else if (op == TokKind.TK_NEQ || op == TokKind.TK_NOTIS) sbStr(e.bodyBuf, "cmp_ne.ptr ");
            else if (op == TokKind.TK_LT) sbStr(e.bodyBuf, "cmp_lt_u.ptr ");
            else if (op == TokKind.TK_LE) sbStr(e.bodyBuf, "cmp_le_u.ptr ");
            else if (op == TokKind.TK_GT) sbStr(e.bodyBuf, "cmp_gt_u.ptr ");
            else sbStr(e.bodyBuf, "cmp_ge_u.ptr ");
            sbReg(e.bodyBuf, lp); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, rp); sbNl(e.bodyBuf);
            res.reg = r; res.typeId = g_ty_bool; return res;
        }

        // Standard numeric binary ops & comparisons
        int ct = commonArithType(lv.typeId, rv.typeId);
        int lr = emitCoerce(e, lv, ct);
        int rr = emitCoerce(e, rv, ct);
        bool isFlt = isFloatType(ct);
        bool isUns = isUnsignedType(ct);
        const(char)* st = pirScalarTy(ct);
        int r = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r); sbStr(e.bodyBuf, " = ");

        if (op == TokKind.TK_EQEQ || op == TokKind.TK_IS) {
            sbStr(e.bodyBuf, isFlt ? "fcmp_oeq." : "cmp_eq.");
            sbStr(e.bodyBuf, st); sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, lr); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, rr); sbNl(e.bodyBuf);
            res.reg = r; res.typeId = g_ty_bool; return res;
        }
        if (op == TokKind.TK_NEQ || op == TokKind.TK_NOTIS) {
            sbStr(e.bodyBuf, isFlt ? "fcmp_une." : "cmp_ne.");
            sbStr(e.bodyBuf, st); sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, lr); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, rr); sbNl(e.bodyBuf);
            res.reg = r; res.typeId = g_ty_bool; return res;
        }
        if (op == TokKind.TK_LT || op == TokKind.TK_LE || op == TokKind.TK_GT || op == TokKind.TK_GE) {
            if (isFlt) {
                if (op == TokKind.TK_LT) sbStr(e.bodyBuf, "fcmp_olt.");
                else if (op == TokKind.TK_LE) sbStr(e.bodyBuf, "fcmp_ole.");
                else if (op == TokKind.TK_GT) sbStr(e.bodyBuf, "fcmp_ogt.");
                else sbStr(e.bodyBuf, "fcmp_oge.");
            } else if (isUns) {
                if (op == TokKind.TK_LT) sbStr(e.bodyBuf, "cmp_lt_u.");
                else if (op == TokKind.TK_LE) sbStr(e.bodyBuf, "cmp_le_u.");
                else if (op == TokKind.TK_GT) sbStr(e.bodyBuf, "cmp_gt_u.");
                else sbStr(e.bodyBuf, "cmp_ge_u.");
            } else {
                if (op == TokKind.TK_LT) sbStr(e.bodyBuf, "cmp_lt_s.");
                else if (op == TokKind.TK_LE) sbStr(e.bodyBuf, "cmp_le_s.");
                else if (op == TokKind.TK_GT) sbStr(e.bodyBuf, "cmp_gt_s.");
                else sbStr(e.bodyBuf, "cmp_ge_s.");
            }
            sbStr(e.bodyBuf, st); sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, lr); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, rr); sbNl(e.bodyBuf);
            res.reg = r; res.typeId = g_ty_bool; return res;
        }

        if (isFlt) {
            if (op == TokKind.TK_PLUS) sbStr(e.bodyBuf, "fadd.");
            else if (op == TokKind.TK_MINUS) sbStr(e.bodyBuf, "fsub.");
            else if (op == TokKind.TK_STAR) sbStr(e.bodyBuf, "fmul.");
            else sbStr(e.bodyBuf, "fdiv.");
            sbStr(e.bodyBuf, st); sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, lr); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, rr); sbNl(e.bodyBuf);
            res.reg = r; res.typeId = ct; return res;
        }
        if (op == TokKind.TK_PLUS)       { sbStr(e.bodyBuf, "add."); sbStr(e.bodyBuf, st); sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, lr); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, rr); sbStr(e.bodyBuf, " [wrap]\n"); }
        else if (op == TokKind.TK_MINUS) { sbStr(e.bodyBuf, "sub."); sbStr(e.bodyBuf, st); sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, lr); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, rr); sbStr(e.bodyBuf, " [wrap]\n"); }
        else if (op == TokKind.TK_STAR)  { sbStr(e.bodyBuf, "mul."); sbStr(e.bodyBuf, st); sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, lr); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, rr); sbStr(e.bodyBuf, " [wrap]\n"); }
        else if (op == TokKind.TK_SLASH) { sbStr(e.bodyBuf, isUns ? "div_u." : "div_s."); sbStr(e.bodyBuf, st); sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, lr); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, rr); sbStr(e.bodyBuf, " [trap]\n"); }
        else if (op == TokKind.TK_PERCENT){ sbStr(e.bodyBuf, isUns ? "rem_u." : "rem_s."); sbStr(e.bodyBuf, st); sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, lr); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, rr); sbStr(e.bodyBuf, " [trap]\n"); }
        else if (op == TokKind.TK_AMP)   { sbStr(e.bodyBuf, "and."); sbStr(e.bodyBuf, st); sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, lr); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, rr); sbNl(e.bodyBuf); }
        else if (op == TokKind.TK_PIPE)  { sbStr(e.bodyBuf, "or.");  sbStr(e.bodyBuf, st); sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, lr); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, rr); sbNl(e.bodyBuf); }
        else if (op == TokKind.TK_CARET) { sbStr(e.bodyBuf, "xor."); sbStr(e.bodyBuf, st); sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, lr); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, rr); sbNl(e.bodyBuf); }
        else if (op == TokKind.TK_SHL)   { sbStr(e.bodyBuf, "shl."); sbStr(e.bodyBuf, st); sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, lr); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, rr); sbStr(e.bodyBuf, " [mask]\n"); }
        else if (op == TokKind.TK_SHR)   { sbStr(e.bodyBuf, isUns ? "shr." : "sar."); sbStr(e.bodyBuf, st); sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, lr); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, rr); sbStr(e.bodyBuf, " [mask]\n"); }
        else if (op == TokKind.TK_USHR)  { sbStr(e.bodyBuf, "shr."); sbStr(e.bodyBuf, st); sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, lr); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, rr); sbStr(e.bodyBuf, " [mask]\n"); }
        else                             { sbStr(e.bodyBuf, "add."); sbStr(e.bodyBuf, st); sbChar(e.bodyBuf, ' '); sbReg(e.bodyBuf, lr); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, rr); sbStr(e.bodyBuf, " [wrap]\n"); }
        res.reg = r; res.typeId = ct; return res;
    }

    if (k == NodeKind.NK_ASSIGN) {
        int op = g_nodes[nodeId].op;
        int lhsNode = g_nodes[nodeId].a;
        // Struct/class `opIndexAssign`: `a[idx] = rhs` -> `a.opIndexAssign(rhs, idx)` (e.g. `BitArray`, `ArrayLiteralExp`)
        if (op == TokKind.TK_ASSIGN && g_nodes[lhsNode].kind == NodeKind.NK_INDEX) {
            int bt = resolveExprType(g_nodes[lhsNode].a, scopeId);
            if (bt > 0 && g_types[bt].kind == TypeKind.TY_PTR) bt = g_types[bt].elem;
            if (bt > 0 && (g_types[bt].kind == TypeKind.TY_STRUCT || g_types[bt].kind == TypeKind.TY_CLASS) && g_types[bt].sym > 0) {
                int oia = unwrapAliasSym(lookupMemberSym(bt, spIntern("opIndexAssign"), scopeId));
                if (oia > 0 && g_syms[oia].kind == SymKind.SK_FUNC) {
                    int savedDol = e.curDollarReg;
                    int od = unwrapAliasSym(lookupMemberSym(bt, spIntern("opDollar"), scopeId));
                    int dolName = (od > 0) ? spIntern("opDollar") : 0;
                    if (dolName == 0) {
                        int ln = unwrapAliasSym(lookupMemberSym(bt, spIntern("length"), scopeId));
                        if (ln > 0) dolName = spIntern("length");
                    }
                    if (dolName != 0) {
                        int dolDot = newNode(NodeKind.NK_DOT, g_nodes[nodeId].line);
                        g_nodes[dolDot].a = g_nodes[lhsNode].a;
                        g_nodes[dolDot].name = dolName;
                        PirVal dv = emitExpr(e, dolDot, scopeId);
                        e.curDollarReg = emitCoerce(e, dv, g_ty_u64);
                    }
                    int dotN = newNode(NodeKind.NK_DOT, g_nodes[nodeId].line);
                    g_nodes[dotN].a = g_nodes[lhsNode].a;
                    g_nodes[dotN].name = spIntern("opIndexAssign");
                    int callN = newNode(NodeKind.NK_CALL, g_nodes[nodeId].line);
                    g_nodes[callN].a = dotN;
                    KidBuf akb; kbInit(akb);
                    kbPush(akb, g_nodes[nodeId].b);
                    kbPush(akb, g_nodes[lhsNode].b);
                    kbCommit(akb, callN);
                    PirVal rv = emitCallExpr(e, callN, scopeId);
                    e.curDollarReg = savedDol;
                    return rv;
                }
            }
        }
        // Property setter call: `obj.prop = rhs` -> `obj.prop(rhs)` (used by generateBitFields! & core.stdc.errno)
        // Only rewrite when an actual 1+ param setter overload exists; if only a 0-arg `ref` getter exists
        // (e.g. `EnumMember.value`), fall through to emitLValue + store!
        if (op == TokKind.TK_ASSIGN && g_nodes[lhsNode].kind == NodeKind.NK_DOT) {
            int bt = resolveExprType(g_nodes[lhsNode].a, scopeId);
            int msym = unwrapAliasSym(lookupMemberSym(bt, g_nodes[lhsNode].name, scopeId));
            if (msym > 0 && g_syms[msym].kind == SymKind.SK_FUNC) {
                int synthCall = newNode(NodeKind.NK_CALL, g_nodes[nodeId].line);
                g_nodes[synthCall].a = lhsNode;
                KidBuf akb; kbInit(akb);
                kbPush(akb, g_nodes[nodeId].b);
                kbCommit(akb, synthCall);
                int chosen = selectOverloadUfcs(msym, 0, g_nodes[synthCall].kidsStart, 1, scopeId);
                int cft = (chosen > 0) ? g_syms[chosen].typeId : 0;
                if (cft > 0 && g_types[cft].pLen >= 1) {
                    return emitCallExpr(e, synthCall, scopeId);
                }
            }
        }
        // Slice copy / broadcast assignment: `dst[] = src[]`, `dst[lo..hi] = src`, `dst[] = scalar`
        if (op == TokKind.TK_ASSIGN && g_nodes[lhsNode].kind == NodeKind.NK_SLICE) {
            PirVal lv = emitExpr(e, lhsNode, scopeId);
            int laddr = ensureSliceAddr(e, lv);
            int elemTy = (lv.typeId > 0 && g_types[lv.typeId].kind == TypeKind.TY_SLICE) ? g_types[lv.typeId].elem : g_ty_u8;
            if (elemTy <= 0) elemTy = g_ty_u8;
            long esz = (g_types[elemTy].size > 0) ? g_types[elemTy].size : 1;
            int dlen = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, dlen);
            sbStr(e.bodyBuf, " = load.i64 "); sbReg(e.bodyBuf, laddr); sbStr(e.bodyBuf, ", align 8\n");
            int dps = emitPtrOffset(e, laddr, 8);
            int dptr = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, dptr);
            sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, dps); sbStr(e.bodyBuf, ", align 8\n");
            PirVal rv = emitExpr(e, g_nodes[nodeId].b, scopeId);
            int rtk = (rv.typeId > 0) ? g_types[rv.typeId].kind : TypeKind.TY_ERR;
            if (rtk == TypeKind.TY_SLICE || rtk == TypeKind.TY_SARRAY) {
                int sptr = 0;
                if (rtk == TypeKind.TY_SLICE) {
                    int raddr = ensureSliceAddr(e, rv);
                    int rps = emitPtrOffset(e, raddr, 8);
                    sptr = freshReg(e);
                    sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, sptr);
                    sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, rps); sbStr(e.bodyBuf, ", align 8\n");
                } else {
                    sptr = rv.reg;
                }
                int hasBytes = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, hasBytes);
                sbStr(e.bodyBuf, " = cmp_gt_u.i64 "); sbReg(e.bodyBuf, dlen); sbStr(e.bodyBuf, ", 0\n");
                int cpLbl = freshLbl(e);
                int dnLbl = freshLbl(e);
                sbStr(e.bodyBuf, "    br "); sbReg(e.bodyBuf, hasBytes);
                sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)cpLbl);
                sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)dnLbl); sbNl(e.bodyBuf);
                emitLbl(e, cpLbl);
                int nb = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, nb);
                sbStr(e.bodyBuf, " = mul.i64 "); sbReg(e.bodyBuf, dlen); sbStr(e.bodyBuf, ", "); sbInt(e.bodyBuf, esz); sbStr(e.bodyBuf, " [wrap]\n");
                ensureRtExtern(e, "memcpy", "extern func @memcpy(%dst: ptr, %src: ptr, %n: i64) -> ptr cc \"c\"");
                int ign = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, ign);
                sbStr(e.bodyBuf, " = call @memcpy("); sbReg(e.bodyBuf, dptr); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, sptr); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, nb); sbStr(e.bodyBuf, ")\n");
                sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)dnLbl); sbNl(e.bodyBuf);
                emitLbl(e, dnLbl);
            } else {
                int idxSlot = emitAllocaScalar(e, g_ty_u64);
                int z = emitConstInt(e, g_ty_u64, 0);
                sbStr(e.bodyBuf, "    store.i64 "); sbReg(e.bodyBuf, z); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, idxSlot); sbStr(e.bodyBuf, ", align 8\n");
                int condLbl = freshLbl(e);
                int bodyLbl = freshLbl(e);
                int doneLbl = freshLbl(e);
                sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)condLbl); sbNl(e.bodyBuf);
                emitLbl(e, condLbl);
                int iv = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, iv); sbStr(e.bodyBuf, " = load.i64 "); sbReg(e.bodyBuf, idxSlot); sbStr(e.bodyBuf, ", align 8\n");
                int cmp = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, cmp); sbStr(e.bodyBuf, " = cmp_lt_u.i64 "); sbReg(e.bodyBuf, iv); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, dlen); sbNl(e.bodyBuf);
                sbStr(e.bodyBuf, "    br "); sbReg(e.bodyBuf, cmp); sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)bodyLbl); sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)doneLbl); sbNl(e.bodyBuf);
                emitLbl(e, bodyLbl);
                int ep = emitPtrOffsetReg(e, dptr, iv, esz);
                emitStoreToAddr(e, ep, rv, elemTy);
                int nxt = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, nxt); sbStr(e.bodyBuf, " = add.i64 "); sbReg(e.bodyBuf, iv); sbStr(e.bodyBuf, ", 1 [wrap]\n");
                sbStr(e.bodyBuf, "    store.i64 "); sbReg(e.bodyBuf, nxt); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, idxSlot); sbStr(e.bodyBuf, ", align 8\n");
                sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)condLbl); sbNl(e.bodyBuf);
                emitLbl(e, doneLbl);
            }
            return lv;
        }
        int lt = 0;
        int addr = emitLValue(e, lhsNode, scopeId, lt);
        // Slice append `arr ~= x`
        if (op == TokKind.TK_TILDEEQ && lt > 0 && g_types[lt].kind == TypeKind.TY_SLICE) {
            int elemTy = g_types[lt].elem;
            long esz = (elemTy > 0 && g_types[elemTy].size > 0) ? g_types[elemTy].size : 1;
            PirVal rv = emitExpr(e, g_nodes[nodeId].b, scopeId);
            ensureRtExtern(e, "_d_arrayappendcTX",
                "extern func @_d_arrayappendcTX(%esz: i64, %arr: ptr, %n: i64) -> ptr cc \"c\"");
            int oldLen = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, oldLen);
            sbStr(e.bodyBuf, " = load.i64 "); sbReg(e.bodyBuf, addr); sbStr(e.bodyBuf, ", align 8\n");
            if (rv.typeId > 0 && g_types[rv.typeId].kind == TypeKind.TY_SLICE) {
                int raddr = ensureSliceAddr(e, rv);
                int rlen = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, rlen);
                sbStr(e.bodyBuf, " = load.i64 "); sbReg(e.bodyBuf, raddr); sbStr(e.bodyBuf, ", align 8\n");
                int rps = emitPtrOffset(e, raddr, 8);
                int rptr = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, rptr);
                sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, rps); sbStr(e.bodyBuf, ", align 8\n");
                int er = emitConstInt(e, g_ty_u64, esz);
                int np = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, np);
                sbStr(e.bodyBuf, " = call @_d_arrayappendcTX("); sbReg(e.bodyBuf, er); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, addr); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, rlen); sbStr(e.bodyBuf, ")\n");
                int dst = emitPtrOffsetReg(e, np, oldLen, esz);
                int nb = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, nb); sbStr(e.bodyBuf, " = mul.i64 "); sbReg(e.bodyBuf, rlen); sbStr(e.bodyBuf, ", "); sbInt(e.bodyBuf, esz); sbStr(e.bodyBuf, " [wrap]\n");
                ensureRtExtern(e, "memcpy", "extern func @memcpy(%dst: ptr, %src: ptr, %n: i64) -> ptr cc \"c\"");
                int ign = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, ign); sbStr(e.bodyBuf, " = call @memcpy("); sbReg(e.bodyBuf, dst); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, rptr); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, nb); sbStr(e.bodyBuf, ")\n");
            } else {
                int er = emitConstInt(e, g_ty_u64, esz);
                int one = emitConstInt(e, g_ty_u64, 1);
                int np = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, np);
                sbStr(e.bodyBuf, " = call @_d_arrayappendcTX("); sbReg(e.bodyBuf, er); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, addr); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, one); sbStr(e.bodyBuf, ")\n");
                int dst = emitPtrOffsetReg(e, np, oldLen, esz);
                emitStoreToAddr(e, dst, rv, elemTy);
            }
            res.reg = addr; res.typeId = lt; res.isAddr = true; return res;
        }
        // Simple assignment
        if (op == TokKind.TK_ASSIGN) {
            if (lt > 0 && g_types[lt].kind == TypeKind.TY_STRUCT && g_types[lt].sym > 0) {
                int rty = resolveExprType(g_nodes[nodeId].b, scopeId);
                if (rty != lt) {
                    int stSym = g_types[lt].sym;
                    int oa = unwrapAliasSym(lookupMemberSym(lt, spIntern("opAssign"), scopeId));
                    if (oa > 0 && g_syms[oa].kind == SymKind.SK_FUNC) {
                        int dotN = newNode(NodeKind.NK_DOT, g_nodes[nodeId].line);
                        g_nodes[dotN].a = lhsNode;
                        g_nodes[dotN].name = spIntern("opAssign");
                        int callN = newNode(NodeKind.NK_CALL, g_nodes[nodeId].line);
                        g_nodes[callN].a = dotN;
                        KidBuf akb; kbInit(akb);
                        kbPush(akb, g_nodes[nodeId].b);
                        kbCommit(akb, callN);
                        return emitCallExpr(e, callN, scopeId);
                    }
                    int ctor = unwrapAliasSym(lookupMemberSym(lt, spIntern("__ctor"), scopeId));
                    if (ctor > 0 && g_syms[ctor].kind == SymKind.SK_FUNC) {
                        int tmpCall = newNode(NodeKind.NK_CALL, g_nodes[nodeId].line);
                        KidBuf akb; kbInit(akb);
                        kbPush(akb, g_nodes[nodeId].b);
                        kbCommit(akb, tmpCall);
                        int chosenCtor = selectOverloadUfcs(ctor, 0, g_nodes[tmpCall].kidsStart, 1, scopeId);
                        if (chosenCtor > 0 && g_syms[chosenCtor].kind == SymKind.SK_FUNC) {
                            emitZeroMem(e, addr, g_types[lt].size, g_types[lt].alignBytes);
                            emitInitStructDefaults(e, addr, stSym, scopeId, 0);
                            emitCtorCall(e, chosenCtor, addr, g_nodes[tmpCall].kidsStart, 1, scopeId);
                            res.reg = addr; res.typeId = lt; res.isAddr = true; return res;
                        }
                    }
                    if (g_syms[stSym].aliasThis != 0) {
                        int dotN = newNode(NodeKind.NK_DOT, g_nodes[nodeId].line);
                        g_nodes[dotN].a = lhsNode;
                        g_nodes[dotN].name = g_syms[stSym].aliasThis;
                        int asN = newNode(NodeKind.NK_ASSIGN, g_nodes[nodeId].line);
                        g_nodes[asN].op = TokKind.TK_ASSIGN;
                        g_nodes[asN].a = dotN;
                        g_nodes[asN].b = g_nodes[nodeId].b;
                        return emitExpr(e, asN, scopeId);
                    }
                }
            }
            PirVal rv = emitExpr(e, g_nodes[nodeId].b, scopeId);
            emitStoreToAddr(e, addr, rv, lt);
            return rv;
        }
        // Compound arithmetic/bitwise assignment: load, op, store
        int binOp = TokKind.TK_PLUS;
        if (op == TokKind.TK_MINUSEQ) binOp = TokKind.TK_MINUS;
        else if (op == TokKind.TK_STAREQ) binOp = TokKind.TK_STAR;
        else if (op == TokKind.TK_SLASHEQ) binOp = TokKind.TK_SLASH;
        else if (op == TokKind.TK_PERCENTEQ) binOp = TokKind.TK_PERCENT;
        else if (op == TokKind.TK_AMPEQ) binOp = TokKind.TK_AMP;
        else if (op == TokKind.TK_PIPEEQ) binOp = TokKind.TK_PIPE;
        else if (op == TokKind.TK_CARETEQ) binOp = TokKind.TK_CARET;
        else if (op == TokKind.TK_SHLEQ) binOp = TokKind.TK_SHL;
        else if (op == TokKind.TK_SHREQ) binOp = TokKind.TK_SHR;
        else if (op == TokKind.TK_USHREQ) binOp = TokKind.TK_USHR;
        int synth = newNode(NodeKind.NK_BINARY, g_nodes[nodeId].line);
        g_nodes[synth].op = binOp;
        g_nodes[synth].a = g_nodes[nodeId].a;
        g_nodes[synth].b = g_nodes[nodeId].b;
        PirVal nv = emitExpr(e, synth, scopeId);
        emitStoreToAddr(e, addr, nv, lt);
        return nv;
    }

    if (k == NodeKind.NK_TERNARY) {
        int slot = isAggValueType(ty) ? emitAllocaBytes(e, g_types[ty].size, g_types[ty].alignBytes)
                                      : emitAllocaScalar(e, ty);
        PirVal cv = emitExpr(e, g_nodes[nodeId].a, scopeId);
        int cb = emitCoerce(e, cv, g_ty_bool);
        int tLbl = freshLbl(e);
        int fLbl = freshLbl(e);
        int mLbl = freshLbl(e);
        sbStr(e.bodyBuf, "    br "); sbReg(e.bodyBuf, cb);
        sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)tLbl);
        sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)fLbl); sbNl(e.bodyBuf);
        emitLbl(e, tLbl);
        PirVal tv = emitExpr(e, g_nodes[nodeId].b, scopeId);
        if (ty != g_ty_void) emitStoreToAddr(e, slot, tv, ty);
        if (!e.terminated) { sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)mLbl); sbNl(e.bodyBuf); }
        emitLbl(e, fLbl);
        PirVal fv = emitExpr(e, g_nodes[nodeId].c, scopeId);
        if (ty != g_ty_void) emitStoreToAddr(e, slot, fv, ty);
        if (!e.terminated) { sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)mLbl); sbNl(e.bodyBuf); }
        emitLbl(e, mLbl);
        if (ty == g_ty_void) return res;
        return emitLoadFromAddr(e, slot, ty);
    }

    if (k == NodeKind.NK_CALL) {
        return emitCallExpr(e, nodeId, scopeId);
    }

    if (k == NodeKind.NK_ARRAY_LIT && g_nodes[nodeId].flags == 1) {
        int kl = g_nodes[nodeId].kidsLen;
        int ks = g_nodes[nodeId].kidsStart;
        int keyTy = (ty > 0 && g_types[ty].kind == TypeKind.TY_AARRAY) ? g_types[ty].keyType : g_ty_i64;
        int valTy = (ty > 0 && g_types[ty].kind == TypeKind.TY_AARRAY) ? g_types[ty].elem : g_ty_i64;
        if (kl > 0 && g_nodes[g_kids[ks]].kind == NodeKind.NK_KEY_VAL) {
            int kt = resolveExprType(g_nodes[g_kids[ks]].a, scopeId);
            int vt = resolveExprType(g_nodes[g_kids[ks]].b, scopeId);
            if (kt > 0 && kt != g_ty_err) keyTy = kt;
            if (vt > 0 && vt != g_ty_err) valTy = vt;
        }
        int kkind = (keyTy > 0 && g_types[keyTy].kind == TypeKind.TY_SLICE) ? 1 : 0;
        int hReg = 0; int eqReg = 0;
        emitAAKeyOps(e, keyTy, scopeId, hReg, eqReg);
        int aaSlot = emitAllocaScalar(e, g_ty_voidptr);
        int zptr = emitConstNull(e);
        sbStr(e.bodyBuf, "    store.ptr "); sbReg(e.bodyBuf, zptr); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, aaSlot); sbStr(e.bodyBuf, ", align 8\n");
        ensureRtExtern(e, "_d_aa_get_ex",
            "extern func @_d_aa_get_ex(%aa: ptr, %key: ptr, %ksz: i64, %vsz: i64, %kk: i32, %hfn: ptr, %efn: ptr) -> ptr cc \"c\"");
        int ksz = emitConstInt(e, g_ty_u64, g_types[keyTy].size);
        int vsz = emitConstInt(e, g_ty_u64, g_types[valTy].size);
        int kkr = emitConstInt(e, g_ty_i32, cast(long)kkind);
        for (int i = 0; i < kl; i++) {
            int item = g_kids[ks + i];
            if (g_nodes[item].kind != NodeKind.NK_KEY_VAL) continue;
            PirVal kv = emitExpr(e, g_nodes[item].a, scopeId);
            int kslot = isAggValueType(keyTy) ? kv.reg : emitAllocaScalar(e, keyTy);
            if (!isAggValueType(keyTy)) emitStoreToAddr(e, kslot, kv, keyTy);
            int vp = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, vp);
            sbStr(e.bodyBuf, " = call @_d_aa_get_ex(");
            sbReg(e.bodyBuf, aaSlot); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, kslot); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, ksz); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, vsz); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, kkr); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, hReg); sbStr(e.bodyBuf, ", ");
            sbReg(e.bodyBuf, eqReg); sbStr(e.bodyBuf, ")\n");
            PirVal vv = emitExpr(e, g_nodes[item].b, scopeId);
            emitStoreToAddr(e, vp, vv, valTy);
        }
        int r = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
        sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, aaSlot); sbStr(e.bodyBuf, ", align 8\n");
        res.reg = r;
        res.typeId = makeAArrayType(keyTy, valTy);
        return res;
    }

    if (k == NodeKind.NK_ARRAY_LIT) {
        int kl = g_nodes[nodeId].kidsLen;
        int ks = g_nodes[nodeId].kidsStart;
        int elemTy = (ty > 0 && g_types[ty].kind == TypeKind.TY_SLICE) ? g_types[ty].elem : g_ty_i64;
        long esz = (elemTy > 0 && g_types[elemTy].size > 0) ? g_types[elemTy].size : 8;
        ensureRtExtern(e, "__dmd_pir_alloc", "extern func @__dmd_pir_alloc(%sz: i64) -> ptr cc \"c\"");
        int bytes = emitConstInt(e, g_ty_u64, esz * cast(long)(kl > 0 ? kl : 1));
        int buf = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, buf);
        sbStr(e.bodyBuf, " = call @__dmd_pir_alloc("); sbReg(e.bodyBuf, bytes); sbStr(e.bodyBuf, ")\n");
        for (int i = 0; i < kl; i++) {
            PirVal ev = emitExpr(e, g_kids[ks + i], scopeId);
            int ep = emitPtrOffset(e, buf, cast(long)i * esz);
            emitStoreToAddr(e, ep, ev, elemTy);
        }
        int lr = emitConstInt(e, g_ty_u64, cast(long)kl);
        res.reg = emitMakeSliceSlot(e, lr, buf);
        res.typeId = makeSliceType(elemTy);
        res.isAddr = true;
        return res;
    }

    if (k == NodeKind.NK_COMMA_EXPR) {
        int ks = g_nodes[nodeId].kidsStart;
        int kl = g_nodes[nodeId].kidsLen;
        for (int i = 0; i < kl; i++) {
            res = emitExpr(e, g_kids[ks + i], scopeId);
        }
        return res;
    }

    if (k == NodeKind.NK_TYPEID_EXPR) {
        int tid = resolveTypeNode(g_nodes[nodeId].a, scopeId);
        if (tid > 0 && g_types[tid].kind == TypeKind.TY_CLASS && g_types[tid].sym > 0) {
            int r = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
            sbStr(e.bodyBuf, " = addr @__d_ci_"); sbInt(e.bodyBuf, cast(long)g_types[tid].sym); sbNl(e.bodyBuf);
            res.reg = r; res.typeId = g_ty_voidptr; return res;
        }
        res.reg = emitConstNull(e); res.typeId = g_ty_voidptr; return res;
    }

    if (k == NodeKind.NK_LAMBDA) {
        int lsym = hoistLambdaSym(nodeId, scopeId, g_ty_void, 0);
        int fp = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, fp);
        sbStr(e.bodyBuf, " = addr @"); sbStr(e.bodyBuf, spAt(g_syms[lsym].mangled)); sbNl(e.bodyBuf);
        if (g_nodes[nodeId].flags == 1) {
            res.reg = fp; res.typeId = g_syms[lsym].typeId; res.isAddr = false;
            return res;
        }
        int slot = emitAllocaBytes(e, 16, 8);
        int np = emitConstNull(e);
        sbStr(e.bodyBuf, "    store.ptr "); sbReg(e.bodyBuf, np); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, slot); sbStr(e.bodyBuf, ", align 8\n");
        int ps = emitPtrOffset(e, slot, 8);
        sbStr(e.bodyBuf, "    store.ptr "); sbReg(e.bodyBuf, fp); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, ps); sbStr(e.bodyBuf, ", align 8\n");
        int dt = newType(TypeKind.TY_DELEGATE, 16, 8);
        g_types[dt].elem = g_types[g_syms[lsym].typeId].elem;
        res.reg = slot; res.typeId = dt; res.isAddr = true;
        return res;
    }

    if (k == NodeKind.NK_TMPL_INST) {
        int base = g_nodes[nodeId].a;
        if (base > 0 && g_nodes[base].kind == NodeKind.NK_DOT && spEqStr(g_nodes[base].name, "toCStringThen") &&
            g_nodes[nodeId].kidsLen >= 1) {
            return emitToCStringThen(e, g_nodes[base].a, g_kids[g_nodes[nodeId].kidsStart], scopeId);
        }
        int sym = unwrapAliasSym(resolveSymInExpr(nodeId, scopeId));
        if (sym > 0 && g_syms[sym].kind == SymKind.SK_ENUM_MEM) {
            if (g_syms[sym].cstrOff > 0) {
                int sid = emitStrDataGlobal(e, spAt(g_syms[sym].cstrOff), cast(long)g_syms[sym].cstrLen);
                int pr = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, pr);
                sbStr(e.bodyBuf, " = addr @__d_str_"); sbInt(e.bodyBuf, cast(long)sid); sbNl(e.bodyBuf);
                int lr = emitConstInt(e, g_ty_u64, cast(long)g_syms[sym].cstrLen);
                res.reg = emitMakeSliceSlot(e, lr, pr);
                res.typeId = g_ty_string; res.isAddr = true; return res;
            }
            res.reg = emitConstInt(e, g_syms[sym].typeId, cast(long)g_syms[sym].cval);
            res.typeId = g_syms[sym].typeId; return res;
        }
        if (sym > 0 && g_syms[sym].kind == SymKind.SK_FUNC) {
            int callN = newNode(NodeKind.NK_CALL, g_nodes[nodeId].line);
            g_nodes[callN].a = nodeId;
            return emitCallExpr(e, callN, scopeId);
        }
        if (sym > 0 && g_syms[sym].kind == SymKind.SK_VAR && g_syms[sym].mangled != 0) {
            int r = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, r);
            sbStr(e.bodyBuf, " = addr @"); sbStr(e.bodyBuf, spAt(g_syms[sym].mangled)); sbNl(e.bodyBuf);
            return emitLoadFromAddr(e, r, g_syms[sym].typeId);
        }
    }

    if (k == NodeKind.NK_STRUCT_LIT) {
        int slot = emitAllocaBytes(e, 64, 8);
        emitZeroMem(e, slot, 64, 8);
        res.reg = slot; res.isAddr = true; return res;
    }

    if (k == NodeKind.NK_ASSERT_EXPR) {
        PirVal cv = emitExpr(e, g_nodes[nodeId].a, scopeId);
        int cb = emitCoerce(e, cv, g_ty_bool);
        int zero = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, zero);
        sbStr(e.bodyBuf, " = cmp_eq.i8 "); sbReg(e.bodyBuf, cb); sbStr(e.bodyBuf, ", 0\n");
        sbStr(e.bodyBuf, "    trap_if "); sbReg(e.bodyBuf, zero); sbNl(e.bodyBuf);
        return res;
    }

    // Fallback: always produce a valid SSA register if non-void so %v-1 is never emitted
    if (ty != g_ty_void) {
        if (isAggValueType(ty)) {
            int slot = emitAllocaBytes(e, g_types[ty].size > 0 ? g_types[ty].size : 8, 8);
            emitZeroMem(e, slot, g_types[ty].size > 0 ? g_types[ty].size : 8, 8);
            res.reg = slot; res.isAddr = true;
        } else if (isPointerLikeType(ty)) {
            res.reg = emitConstNull(e);
        } else if (isFloatType(ty)) {
            res.reg = emitConstFloat(e, ty, 0.0);
        } else {
            res.reg = emitConstInt(e, ty, 0);
        }
    }
    return res;
}

// =========================================================================
// Statement Emitter
// =========================================================================

void runDefersDownTo(ref EmitCtx e, int targetCount) {
    for (int i = e.nDefers - 1; i >= targetCount; i--) {
        if (e.terminated) break;
        emitStmt(e, e.defers[i].stmtNode, e.defers[i].scopeId);
    }
}

int getOrCreateGotoLabel(ref EmitCtx e, int name) {
    for (int i = 0; i < e.nLabels; i++) {
        if (e.labels[i].name == name) return e.labels[i].lblId;
    }
    int id = freshLbl(e);
    if (e.nLabels < 64) {
        e.labels[e.nLabels].name = name;
        e.labels[e.nLabels].lblId = id;
        e.nLabels += 1;
    }
    return id;
}

void emitLocalVarDecl(ref EmitCtx e, int varNode, int scopeId) {
    int name = g_nodes[varNode].name;
    // Detect `va_list` variable -> PIR `alloca va_list, align 8`!
    bool isVaList = false;
    if (g_nodes[varNode].a > 0 && g_nodes[g_nodes[varNode].a].kind == NodeKind.NK_TY_IDENT &&
        spEqStr(g_nodes[g_nodes[varNode].a].name, "va_list")) {
        isVaList = true;
    }
    int declTy = (g_nodes[varNode].a > 0) ? resolveTypeNode(g_nodes[varNode].a, scopeId) : g_ty_err;
    bool inferredTy = (declTy <= 0 || declTy == g_ty_err);
    int ty = declTy;
    if (inferredTy && g_nodes[varNode].b > 0) {
        ty = resolveExprType(g_nodes[varNode].b, scopeId);
    }
    if (ty <= 0 || ty == g_ty_err) ty = g_ty_i64;

    if (isVaList) {
        int sym = newSym(SymKind.SK_VAR, name, scopeId, varNode);
        g_syms[sym].typeId = g_ty_voidptr;
        g_syms[sym].flags = g_nodes[varNode].flags;
        g_syms[sym].state = 2;
        int r = freshReg(e);
        sbStr(e.entryBuf, "    "); sbReg(e.entryBuf, r);
        sbStr(e.entryBuf, " = alloca va_list, align 8\n");
        g_syms[sym].localSlot = r;
        registerCapturedLocal(e, sym, r);
        return;
    }

    if ((g_nodes[varNode].flags & (AttrFlags.AF_STATIC | AttrFlags.AF_GSHARED)) != 0) {
        int sym = newSym(SymKind.SK_VAR, name, scopeId, varNode);
        g_syms[sym].typeId = ty;
        g_syms[sym].flags = g_nodes[varNode].flags;
        g_syms[sym].localSlot = 0;
        StrBuf mnb; sbInit(mnb);
        sbStr(mnb, "__d_lstatic_"); sbInt(mnb, cast(long)sym);
        g_syms[sym].mangled = spInternN(mnb.data, mnb.len);
        free(mnb.data);
        emitGlobalVar(e, sym);
        bool hasSInit = (g_nodes[varNode].b > 0 && g_nodes[g_nodes[varNode].b].kind != NodeKind.NK_VOID_INIT);
        if (hasSInit && (isAggValueType(ty) || isPointerLikeType(ty) || isFloatType(ty))) {
            sbStr(e.dataBuf, "@__d_lstatic_done_"); sbInt(e.dataBuf, cast(long)sym);
            sbStr(e.dataBuf, " = global i8 = 0, align 1\n");
            int da = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, da);
            sbStr(e.bodyBuf, " = addr @__d_lstatic_done_"); sbInt(e.bodyBuf, cast(long)sym); sbNl(e.bodyBuf);
            int dv = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, dv);
            sbStr(e.bodyBuf, " = load.i8 "); sbReg(e.bodyBuf, da); sbStr(e.bodyBuf, ", align 1\n");
            int need = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, need);
            sbStr(e.bodyBuf, " = cmp_eq.i8 "); sbReg(e.bodyBuf, dv); sbStr(e.bodyBuf, ", 0\n");
            int lInit = freshLbl(e);
            int lDone = freshLbl(e);
            sbStr(e.bodyBuf, "    br "); sbReg(e.bodyBuf, need);
            sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)lInit);
            sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)lDone); sbNl(e.bodyBuf);
            sbStr(e.bodyBuf, ".L"); sbInt(e.bodyBuf, cast(long)lInit); sbStr(e.bodyBuf, ":\n");
            int one = emitConstInt(e, g_ty_u8, 1);
            sbStr(e.bodyBuf, "    store.i8 "); sbReg(e.bodyBuf, one); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, da); sbStr(e.bodyBuf, ", align 1\n");
            int ga = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, ga);
            sbStr(e.bodyBuf, " = addr @"); sbStr(e.bodyBuf, spAt(g_syms[sym].mangled)); sbNl(e.bodyBuf);
            emitInitToAddr(e, ga, g_nodes[varNode].b, ty, scopeId);
            sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)lDone); sbNl(e.bodyBuf);
            sbStr(e.bodyBuf, ".L"); sbInt(e.bodyBuf, cast(long)lDone); sbStr(e.bodyBuf, ":\n");
        }
        return;
    }

    bool hasInit = (g_nodes[varNode].b > 0 && g_nodes[g_nodes[varNode].b].kind != NodeKind.NK_VOID_INIT);
    bool complexInit = hasInit &&
                       ((g_types[ty].kind == TypeKind.TY_SARRAY) ||
                        (g_nodes[g_nodes[varNode].b].kind == NodeKind.NK_STRUCT_LIT));
    PirVal iv;
    iv.reg = -1; iv.typeId = ty; iv.isAddr = false;
    // Evaluate simple initializer BEFORE inserting `name` into scopeId (handles `const loc = loc;`!)
    if (hasInit && !complexInit) {
        iv = emitExpr(e, g_nodes[varNode].b, scopeId);
        if (inferredTy && iv.typeId > 0 && iv.typeId != g_ty_err && iv.typeId != g_ty_void) {
            ty = iv.typeId;
        }
    }

    int sym = newSym(SymKind.SK_VAR, name, scopeId, varNode);
    g_syms[sym].typeId = ty;
    g_syms[sym].flags = g_nodes[varNode].flags;
    g_syms[sym].state = 2;

    if (isAggValueType(ty)) {
        int slot = emitAllocaBytes(e, g_types[ty].size, g_types[ty].alignBytes);
        g_syms[sym].localSlot = slot;
        if (complexInit) {
            emitInitToAddr(e, slot, g_nodes[varNode].b, ty, scopeId);
        } else if (hasInit) {
            emitStoreToAddr(e, slot, iv, ty);
        } else if (g_nodes[varNode].b == 0) {
            emitZeroMem(e, slot, g_types[ty].size, g_types[ty].alignBytes);
            if (g_types[ty].kind == TypeKind.TY_STRUCT && g_types[ty].sym > 0) {
                emitInitStructDefaults(e, slot, g_types[ty].sym, scopeId, 0);
            }
        }
        registerCapturedLocal(e, sym, slot);
        // Schedule RAII struct destructor (`~this()`) at scope exit for state-restoring guards (e.g. `Ungag`)
        if (g_types[ty].kind == TypeKind.TY_STRUCT && g_types[ty].sym > 0 &&
            spEqStr(g_syms[g_types[ty].sym].name, "Ungag") && ty != e.curRetType && e.nDefers < 64) {
            int dtorSym = unwrapAliasSym(lookupMemberSym(ty, spIntern("__dtor"), scopeId));
            if (dtorSym > 0 && g_syms[dtorSym].kind == SymKind.SK_FUNC && name != 0) {
                int idN = newNode(NodeKind.NK_IDENT_EXPR, g_nodes[varNode].line);
                g_nodes[idN].name = name;
                int dotN = newNode(NodeKind.NK_DOT, g_nodes[varNode].line);
                g_nodes[dotN].a = idN;
                g_nodes[dotN].name = spIntern("__dtor");
                int callN = newNode(NodeKind.NK_CALL, g_nodes[varNode].line);
                g_nodes[callN].a = dotN;
                int esN = newNode(NodeKind.NK_EXPR_STMT, g_nodes[varNode].line);
                g_nodes[esN].a = callN;
                e.defers[e.nDefers].stmtNode = esN;
                e.defers[e.nDefers].scopeId = scopeId;
                e.defers[e.nDefers].blockDepth = e.blockDepth;
                e.nDefers += 1;
            }
        }
    } else {
        int slot = emitAllocaScalar(e, ty);
        g_syms[sym].localSlot = slot;
        if (hasInit) {
            emitStoreToAddr(e, slot, iv, ty);
        } else if (g_nodes[varNode].b == 0) {
            PirVal zv; zv.typeId = ty; zv.isAddr = false;
            if (isPointerLikeType(ty)) zv.reg = emitConstNull(e);
            else if (isFloatType(ty)) zv.reg = emitConstFloat(e, ty, 0.0);
            else zv.reg = emitConstInt(e, ty, 0);
            emitStoreToAddr(e, slot, zv, ty);
        }
        registerCapturedLocal(e, sym, slot);
    }
}

void flattenSwitchStmts(int nodeId, int scopeId, int* outStmts, ref int outLen, int maxLen) {
    if (nodeId <= 0 || outLen >= maxLen) return;
    int k = g_nodes[nodeId].kind;
    if (k == NodeKind.NK_VERSION_BLK) {
        bool take = (g_nodes[nodeId].flags == 0) ? hasVersion(g_nodes[nodeId].name) : false;
        int br = take ? g_nodes[nodeId].a : g_nodes[nodeId].b;
        if (br > 0 && g_nodes[br].kind == NodeKind.NK_BLOCK) {
            for (int i = 0; i < g_nodes[br].kidsLen; i++) {
                flattenSwitchStmts(g_kids[g_nodes[br].kidsStart + i], scopeId, outStmts, outLen, maxLen);
            }
        } else {
            flattenSwitchStmts(br, scopeId, outStmts, outLen, maxLen);
        }
        return;
    }
    if (k == NodeKind.NK_DEBUG_BLK) {
        int br = g_nodes[nodeId].b;
        if (br > 0 && g_nodes[br].kind == NodeKind.NK_BLOCK) {
            for (int i = 0; i < g_nodes[br].kidsLen; i++) {
                flattenSwitchStmts(g_kids[g_nodes[br].kidsStart + i], scopeId, outStmts, outLen, maxLen);
            }
        } else {
            flattenSwitchStmts(br, scopeId, outStmts, outLen, maxLen);
        }
        return;
    }
    if (k == NodeKind.NK_STATIC_IF) {
        CtEnv env; env.nVars = 0; env.returned = false; env.depth = 0;
        CtVal cv = evalCtfeExpr(g_nodes[nodeId].a, scopeId, env);
        int br = ctIsTrue(cv) ? g_nodes[nodeId].b : g_nodes[nodeId].c;
        if (br > 0 && g_nodes[br].kind == NodeKind.NK_BLOCK) {
            for (int i = 0; i < g_nodes[br].kidsLen; i++) {
                flattenSwitchStmts(g_kids[g_nodes[br].kidsStart + i], scopeId, outStmts, outLen, maxLen);
            }
        } else {
            flattenSwitchStmts(br, scopeId, outStmts, outLen, maxLen);
        }
        return;
    }
    if (k == NodeKind.NK_BLOCK) {
        for (int i = 0; i < g_nodes[nodeId].kidsLen; i++) {
            flattenSwitchStmts(g_kids[g_nodes[nodeId].kidsStart + i], scopeId, outStmts, outLen, maxLen);
        }
        return;
    }
    if (k == NodeKind.NK_MIXIN_DECL || k == NodeKind.NK_MIXIN_EXPR ||
        (k == NodeKind.NK_EXPR_STMT && g_nodes[nodeId].a > 0 && g_nodes[g_nodes[nodeId].a].kind == NodeKind.NK_MIXIN_EXPR)) {
        int mxExpr = (k == NodeKind.NK_EXPR_STMT) ? g_nodes[g_nodes[nodeId].a].a : g_nodes[nodeId].a;
        if (mxExpr > 0 && g_nodes[mxExpr].kind == NodeKind.NK_MIXIN_EXPR) mxExpr = g_nodes[mxExpr].a;
        CtEnv env; env.nVars = 0; env.returned = false; env.depth = 0;
        CtVal mv = evalCtfeExpr(mxExpr, scopeId, env);
        if (mv.kind == CtValKind.CV_STR && mv.strLen > 0) {
            int blk = parseMixinStmtsFromStr(spAt(mv.strOff), cast(long)mv.strLen);
            if (blk > 0) {
                flattenSwitchStmts(blk, scopeId, outStmts, outLen, maxLen);
            }
        }
        return;
    }
    if (k == NodeKind.NK_FOREACH || k == NodeKind.NK_STATIC_FOREACH) {
        CtEnv env; env.nVars = 0; env.returned = false; env.depth = 0;
        CtVal av = evalCtfeExpr(g_nodes[nodeId].a, scopeId, env);
        if (av.kind == CtValKind.CV_STRLIST) {
            int ks = g_nodes[nodeId].kidsStart;
            int kl = g_nodes[nodeId].kidsLen;
            int valNode = (kl >= 1) ? g_kids[ks + kl - 1] : 0;
            int idxNode = (kl >= 2) ? g_kids[ks] : 0;
            for (int si = 0; si < av.listLen; si++) {
                int mName = g_ct_strlist[av.listStart + si];
                int iterSc = newScope(scopeId, g_scopes[scopeId].ownerSym);
                if (idxNode > 0 && g_nodes[idxNode].name != 0) {
                    int isym = newSym(SymKind.SK_ENUM_MEM, g_nodes[idxNode].name, iterSc, idxNode);
                    g_syms[isym].cval = cast(ulong)si;
                    g_syms[isym].typeId = g_ty_u64;
                    g_syms[isym].state = 2;
                }
                if (valNode > 0 && g_nodes[valNode].name != 0) {
                    int vsym = newSym(SymKind.SK_ENUM_MEM, g_nodes[valNode].name, iterSc, valNode);
                    g_syms[vsym].typeId = g_ty_string;
                    g_syms[vsym].cstrOff = mName;
                    g_syms[vsym].cstrLen = cast(int)strlen(spAt(mName));
                    g_syms[vsym].state = 2;
                }
                int cloned = cloneNode(g_nodes[nodeId].b);
                flattenSwitchStmts(cloned, iterSc, outStmts, outLen, maxLen);
            }
            return;
        }
    }
    outStmts[outLen] = nodeId;
    outLen += 1;
}

void emitStmt(ref EmitCtx e, int nodeId, int scopeId) {
    if (nodeId <= 0) return;
    int k = g_nodes[nodeId].kind;
    if (k == NodeKind.NK_EMPTY || k == NodeKind.NK_STATIC_ASSERT || k == NodeKind.NK_ASM) return;

    if (k == NodeKind.NK_LABEL) {
        int lbl = getOrCreateGotoLabel(e, g_nodes[nodeId].name);
        if (!e.terminated) { sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)lbl); sbNl(e.bodyBuf); }
        emitLbl(e, lbl);
        e.pendingLabelName = g_nodes[nodeId].name;
        if (g_nodes[nodeId].a > 0) emitStmt(e, g_nodes[nodeId].a, scopeId);
        e.pendingLabelName = 0;
        return;
    }

    if (k == NodeKind.NK_VERSION_BLK) {
        bool take = (g_nodes[nodeId].flags == 0) ? hasVersion(g_nodes[nodeId].name) : false;
        int br = take ? g_nodes[nodeId].a : g_nodes[nodeId].b;
        if (br > 0 && g_nodes[br].kind == NodeKind.NK_BLOCK) {
            for (int i = 0; i < g_nodes[br].kidsLen; i++) emitStmt(e, g_kids[g_nodes[br].kidsStart + i], scopeId);
        } else {
            emitStmt(e, br, scopeId);
        }
        return;
    }
    if (k == NodeKind.NK_DEBUG_BLK) {
        int br = g_nodes[nodeId].b;
        if (br > 0 && g_nodes[br].kind == NodeKind.NK_BLOCK) {
            for (int i = 0; i < g_nodes[br].kidsLen; i++) emitStmt(e, g_kids[g_nodes[br].kidsStart + i], scopeId);
        } else {
            emitStmt(e, br, scopeId);
        }
        return;
    }
    if (k == NodeKind.NK_STATIC_IF) {
        CtEnv env; env.nVars = 0; env.returned = false; env.depth = 0;
        CtVal cv = evalCtfeExpr(g_nodes[nodeId].a, scopeId, env);
        int br = ctIsTrue(cv) ? g_nodes[nodeId].b : g_nodes[nodeId].c;
        if (br > 0 && g_nodes[br].kind == NodeKind.NK_BLOCK) {
            for (int i = 0; i < g_nodes[br].kidsLen; i++) emitStmt(e, g_kids[g_nodes[br].kidsStart + i], scopeId);
        } else {
            emitStmt(e, br, scopeId);
        }
        return;
    }

    ensureLive(e);

    if (k == NodeKind.NK_BLOCK) {
        int subSc = newScope(scopeId, g_scopes[scopeId].ownerSym);
        int savedDefers = e.nDefers;
        int savedCaps = e.nSavedCaps;
        e.blockDepth += 1;
        int ks = g_nodes[nodeId].kidsStart;
        int kl = g_nodes[nodeId].kidsLen;
        for (int i = 0; i < kl; i++) {
            emitStmt(e, g_kids[ks + i], subSc);
        }
        if (!e.terminated) {
            runDefersDownTo(e, savedDefers);
            if (!e.terminated) restoreSavedCapsDownTo(e, savedCaps);
        }
        e.nDefers = savedDefers;
        e.nSavedCaps = savedCaps;
        e.blockDepth -= 1;
        return;
    }

    if (k == NodeKind.NK_SCOPE_GUARD) {
        if (g_nodes[nodeId].flags == 0 && e.nDefers < 64) {
            e.defers[e.nDefers].stmtNode = g_nodes[nodeId].a;
            e.defers[e.nDefers].scopeId = scopeId;
            e.defers[e.nDefers].blockDepth = e.blockDepth;
            e.nDefers += 1;
        }
        return;
    }

    if (k == NodeKind.NK_DECL_STMT) {
        int d = g_nodes[nodeId].a;
        if (d <= 0) return;
        int dk = g_nodes[d].kind;
        int modSym = findEnclosingModSym(scopeId);
        if (dk == NodeKind.NK_VAR) {
            if ((g_nodes[d].flags & AttrFlags.AF_ENUM) != 0) {
                collectOneDecl(d, scopeId, g_scopes[scopeId].ownerSym, modSym);
                if (g_nodes[d].semaSym > 0) resolveSymbolDecl(g_nodes[d].semaSym);
            } else {
                emitLocalVarDecl(e, d, scopeId);
            }
        } else if (dk == NodeKind.NK_MIXIN_DECL && g_nodes[d].op == 2) {
            expandTemplateMixin(d, scopeId, 0, modSym);
            int targetSc = scopeId;
            if (g_nodes[d].name != 0) {
                int ms = scopeLookupLocal(scopeId, g_nodes[d].name);
                if (ms > 0 && g_syms[ms].ownScope > 0) targetSc = g_syms[ms].ownScope;
            }
            int cur = g_scopes[targetSc].firstSym;
            while (cur > 0) {
                if (g_syms[cur].state < 2) resolveSymbolDecl(cur);
                cur = g_syms[cur].nextInScope;
            }
        } else if (dk == NodeKind.NK_ATTR_BLK) {
            for (int i = 0; i < g_nodes[d].kidsLen; i++) {
                int item = g_kids[g_nodes[d].kidsStart + i];
                if (g_nodes[item].kind == NodeKind.NK_VAR) emitLocalVarDecl(e, item, scopeId);
                else {
                    collectOneDecl(item, scopeId, g_scopes[scopeId].ownerSym, modSym);
                    if (g_nodes[item].semaSym > 0) resolveSymbolDecl(g_nodes[item].semaSym);
                }
            }
        } else {
            collectOneDecl(d, scopeId, g_scopes[scopeId].ownerSym, modSym);
            if (dk == NodeKind.NK_IMPORT) {
                resolveNewlyLoadedModules();
            } else if (g_nodes[d].semaSym > 0) {
                resolveSymbolDecl(g_nodes[d].semaSym);
            }
        }
        return;
    }

    if (k == NodeKind.NK_EXPR_STMT) {
        emitExpr(e, g_nodes[nodeId].a, scopeId);
        return;
    }

    if (k == NodeKind.NK_RETURN) {
        if (e.curIsOpApply) {
            if (g_nodes[nodeId].a > 0 && e.curOpApplyRetSym > 0) {
                PirVal rv = emitExpr(e, g_nodes[nodeId].a, scopeId);
                ensureCapGlobal(e, e.curOpApplyRetSym);
                int capAddr = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, capAddr);
                sbStr(e.bodyBuf, " = addr @__d_cap_"); sbInt(e.bodyBuf, cast(long)e.curOpApplyRetSym); sbNl(e.bodyBuf);
                int dstPtr = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, dstPtr);
                sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, capAddr); sbStr(e.bodyBuf, ", align 8\n");
                emitStoreToAddr(e, dstPtr, rv, e.curOpApplyRetTy);
            }
            runDefersDownTo(e, 0);
            if (!e.terminated) {
                restoreSavedCaps(e);
                int twoR = emitConstInt(e, g_ty_i32, 2);
                sbStr(e.bodyBuf, "    ret "); sbReg(e.bodyBuf, twoR); sbNl(e.bodyBuf);
                e.terminated = true;
            }
            return;
        }
        int valReg = -1;
        if (g_nodes[nodeId].a > 0) {
            if (e.curRetByRef) {
                int lt = 0;
                valReg = emitLValue(e, g_nodes[nodeId].a, scopeId, lt);
            } else {
                PirVal rv = emitExpr(e, g_nodes[nodeId].a, scopeId);
                if (e.curRetByPtr && e.curRetPtrReg > 0) {
                    emitStoreToAddr(e, e.curRetPtrReg, rv, e.curRetType);
                } else if (e.curRetType != g_ty_void) {
                    valReg = emitCoerce(e, rv, e.curRetType);
                }
            }
        }
        runDefersDownTo(e, 0);
        if (!e.terminated) {
            restoreSavedCaps(e);
            if (e.curRetByRef) {
                if (valReg <= 0) valReg = emitConstNull(e);
                sbStr(e.bodyBuf, "    ret "); sbReg(e.bodyBuf, valReg); sbNl(e.bodyBuf);
            } else if (e.curRetByPtr || e.curRetType == g_ty_void) {
                sbStr(e.bodyBuf, "    ret\n");
            } else {
                if (valReg <= 0) valReg = emitConstInt(e, e.curRetType, 0);
                sbStr(e.bodyBuf, "    ret "); sbReg(e.bodyBuf, valReg); sbNl(e.bodyBuf);
            }
            e.terminated = true;
        }
        return;
    }

    if (k == NodeKind.NK_IF) {
        int ifSc = newScope(scopeId, g_scopes[scopeId].ownerSym);
        int condNode = g_nodes[nodeId].a;
        int cb = 0;
        if (condNode > 0 && g_nodes[condNode].kind == NodeKind.NK_VAR) {
            emitLocalVarDecl(e, condNode, ifSc);
            int vsym = scopeLookupLocal(ifSc, g_nodes[condNode].name);
            if (vsym > 0 && g_syms[vsym].localSlot > 0) {
                PirVal vv = emitLoadFromAddr(e, g_syms[vsym].localSlot, g_syms[vsym].typeId);
                cb = emitCoerce(e, vv, g_ty_bool);
            } else {
                cb = emitConstInt(e, g_ty_bool, 0);
            }
        } else {
            cb = emitCoerce(e, emitExpr(e, condNode, ifSc), g_ty_bool);
        }
        int tLbl = freshLbl(e);
        int eLbl = freshLbl(e);
        int mLbl = freshLbl(e);
        sbStr(e.bodyBuf, "    br "); sbReg(e.bodyBuf, cb);
        sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)tLbl);
        sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)(g_nodes[nodeId].c > 0 ? eLbl : mLbl)); sbNl(e.bodyBuf);
        emitLbl(e, tLbl);
        emitStmt(e, g_nodes[nodeId].b, ifSc);
        if (!e.terminated) { sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)mLbl); sbNl(e.bodyBuf); }
        if (g_nodes[nodeId].c > 0) {
            emitLbl(e, eLbl);
            emitStmt(e, g_nodes[nodeId].c, ifSc);
            if (!e.terminated) { sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)mLbl); sbNl(e.bodyBuf); }
        }
        emitLbl(e, mLbl);
        return;
    }

    if (k == NodeKind.NK_WHILE) {
        int myLblName = e.pendingLabelName; e.pendingLabelName = 0;
        int wSc = newScope(scopeId, g_scopes[scopeId].ownerSym);
        int hdrLbl = freshLbl(e);
        int bodyLbl = freshLbl(e);
        int endLbl = freshLbl(e);
        sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)hdrLbl); sbNl(e.bodyBuf);
        emitLbl(e, hdrLbl);
        int cb = emitCoerce(e, emitExpr(e, g_nodes[nodeId].a, wSc), g_ty_bool);
        sbStr(e.bodyBuf, "    br "); sbReg(e.bodyBuf, cb);
        sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)bodyLbl);
        sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)endLbl); sbNl(e.bodyBuf);
        emitLbl(e, bodyLbl);
        e.loops[e.nLoops].breakLbl = endLbl;
        e.loops[e.nLoops].contLbl = hdrLbl;
        e.loops[e.nLoops].labelName = myLblName;
        e.loops[e.nLoops].deferBase = e.nDefers;
        e.loops[e.nLoops].isSwitch = false;
        e.nLoops += 1;
        emitStmt(e, g_nodes[nodeId].b, wSc);
        e.nLoops -= 1;
        if (!e.terminated) { sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)hdrLbl); sbNl(e.bodyBuf); }
        emitLbl(e, endLbl);
        return;
    }

    if (k == NodeKind.NK_DO_WHILE) {
        int myLblName = e.pendingLabelName; e.pendingLabelName = 0;
        int bodyLbl = freshLbl(e);
        int condLbl = freshLbl(e);
        int endLbl = freshLbl(e);
        sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)bodyLbl); sbNl(e.bodyBuf);
        emitLbl(e, bodyLbl);
        e.loops[e.nLoops].breakLbl = endLbl;
        e.loops[e.nLoops].contLbl = condLbl;
        e.loops[e.nLoops].labelName = myLblName;
        e.loops[e.nLoops].deferBase = e.nDefers;
        e.loops[e.nLoops].isSwitch = false;
        e.nLoops += 1;
        emitStmt(e, g_nodes[nodeId].b, scopeId);
        e.nLoops -= 1;
        if (!e.terminated) { sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)condLbl); sbNl(e.bodyBuf); }
        emitLbl(e, condLbl);
        int cb = emitCoerce(e, emitExpr(e, g_nodes[nodeId].a, scopeId), g_ty_bool);
        sbStr(e.bodyBuf, "    br "); sbReg(e.bodyBuf, cb);
        sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)bodyLbl);
        sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)endLbl); sbNl(e.bodyBuf);
        emitLbl(e, endLbl);
        return;
    }

    if (k == NodeKind.NK_FOR) {
        int myLblName = e.pendingLabelName; e.pendingLabelName = 0;
        int fSc = newScope(scopeId, g_scopes[scopeId].ownerSym);
        if (g_nodes[nodeId].a > 0) emitStmt(e, g_nodes[nodeId].a, fSc);
        int hdrLbl = freshLbl(e);
        int bodyLbl = freshLbl(e);
        int stepLbl = freshLbl(e);
        int endLbl = freshLbl(e);
        sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)hdrLbl); sbNl(e.bodyBuf);
        emitLbl(e, hdrLbl);
        if (g_nodes[nodeId].b > 0) {
            int cb = emitCoerce(e, emitExpr(e, g_nodes[nodeId].b, fSc), g_ty_bool);
            sbStr(e.bodyBuf, "    br "); sbReg(e.bodyBuf, cb);
            sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)bodyLbl);
            sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)endLbl); sbNl(e.bodyBuf);
        } else {
            sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)bodyLbl); sbNl(e.bodyBuf);
        }
        emitLbl(e, bodyLbl);
        e.loops[e.nLoops].breakLbl = endLbl;
        e.loops[e.nLoops].contLbl = stepLbl;
        e.loops[e.nLoops].labelName = myLblName;
        e.loops[e.nLoops].deferBase = e.nDefers;
        e.loops[e.nLoops].isSwitch = false;
        e.nLoops += 1;
        emitStmt(e, g_nodes[nodeId].d, fSc);
        e.nLoops -= 1;
        if (!e.terminated) { sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)stepLbl); sbNl(e.bodyBuf); }
        emitLbl(e, stepLbl);
        if (g_nodes[nodeId].c > 0) emitExpr(e, g_nodes[nodeId].c, fSc);
        if (!e.terminated) { sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)hdrLbl); sbNl(e.bodyBuf); }
        emitLbl(e, endLbl);
        return;
    }

    if (k == NodeKind.NK_FOREACH) {
        int myLblName = e.pendingLabelName; e.pendingLabelName = 0;
        int feSc = newScope(scopeId, g_scopes[scopeId].ownerSym);
        int ks = g_nodes[nodeId].kidsStart;
        int kl = g_nodes[nodeId].kidsLen;
        bool isRev = (g_nodes[nodeId].flags & AttrFlags.AF_FOREACH_REV) != 0;

        if (g_nodes[nodeId].op == 1) {
            // Range foreach: `foreach (i; lo .. hi)`
            int vNode = (kl >= 1) ? g_kids[ks] : 0;
            int vTy = (vNode > 0 && g_nodes[vNode].a > 0 && g_nodes[g_nodes[vNode].a].kind != NodeKind.NK_TY_AUTO)
                      ? resolveTypeNode(g_nodes[vNode].a, feSc) : g_ty_i64;
            PirVal loV = emitExpr(e, g_nodes[nodeId].a, scopeId);
            PirVal hiV = emitExpr(e, g_nodes[nodeId].c, scopeId);
            int loR = emitCoerce(e, loV, vTy);
            int hiR = emitCoerce(e, hiV, vTy);
            int curSlot = emitAllocaScalar(e, vTy);
            int hiSlot = emitAllocaScalar(e, vTy);
            PirVal lv2; lv2.reg = isRev ? hiR : loR; lv2.typeId = vTy; lv2.isAddr = false;
            PirVal hv2; hv2.reg = isRev ? loR : hiR; hv2.typeId = vTy; hv2.isAddr = false;
            emitStoreToAddr(e, curSlot, lv2, vTy);
            emitStoreToAddr(e, hiSlot, hv2, vTy);
            if (vNode > 0 && g_nodes[vNode].name != 0) {
                int vs = newSym(SymKind.SK_VAR, g_nodes[vNode].name, feSc, vNode);
                g_syms[vs].typeId = vTy;
                g_syms[vs].state = 2;
                g_syms[vs].localSlot = curSlot;
                registerCapturedLocal(e, vs, curSlot);
            }
            int hdrLbl = freshLbl(e);
            int bodyLbl = freshLbl(e);
            int stepLbl = freshLbl(e);
            int endLbl = freshLbl(e);
            sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)hdrLbl); sbNl(e.bodyBuf);
            emitLbl(e, hdrLbl);
            PirVal cv = emitLoadFromAddr(e, curSlot, vTy);
            PirVal hv = emitLoadFromAddr(e, hiSlot, vTy);
            int cmp = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, cmp);
            if (isRev) sbStr(e.bodyBuf, isUnsignedType(vTy) ? " = cmp_gt_u." : " = cmp_gt_s.");
            else       sbStr(e.bodyBuf, isUnsignedType(vTy) ? " = cmp_lt_u." : " = cmp_lt_s.");
            sbStr(e.bodyBuf, pirScalarTy(vTy)); sbChar(e.bodyBuf, ' ');
            sbReg(e.bodyBuf, cv.reg); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, hv.reg); sbNl(e.bodyBuf);
            sbStr(e.bodyBuf, "    br "); sbReg(e.bodyBuf, cmp);
            sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)bodyLbl);
            sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)endLbl); sbNl(e.bodyBuf);
            emitLbl(e, bodyLbl);
            if (isRev) {
                int dec = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, dec);
                sbStr(e.bodyBuf, " = sub."); sbStr(e.bodyBuf, pirScalarTy(vTy)); sbChar(e.bodyBuf, ' ');
                sbReg(e.bodyBuf, cv.reg); sbStr(e.bodyBuf, ", 1 [wrap]\n");
                PirVal dv; dv.reg = dec; dv.typeId = vTy; dv.isAddr = false;
                emitStoreToAddr(e, curSlot, dv, vTy);
            }
            e.loops[e.nLoops].breakLbl = endLbl;
            e.loops[e.nLoops].contLbl = stepLbl;
            e.loops[e.nLoops].labelName = myLblName;
            e.loops[e.nLoops].deferBase = e.nDefers;
            e.loops[e.nLoops].isSwitch = false;
            e.nLoops += 1;
            emitStmt(e, g_nodes[nodeId].b, feSc);
            e.nLoops -= 1;
            if (!e.terminated) { sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)stepLbl); sbNl(e.bodyBuf); }
            emitLbl(e, stepLbl);
            if (!isRev) {
                PirVal cv2 = emitLoadFromAddr(e, curSlot, vTy);
                int inc = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, inc);
                sbStr(e.bodyBuf, " = add."); sbStr(e.bodyBuf, pirScalarTy(vTy)); sbChar(e.bodyBuf, ' ');
                sbReg(e.bodyBuf, cv2.reg); sbStr(e.bodyBuf, ", 1 [wrap]\n");
                PirVal iv; iv.reg = inc; iv.typeId = vTy; iv.isAddr = false;
                emitStoreToAddr(e, curSlot, iv, vTy);
            }
            sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)hdrLbl); sbNl(e.bodyBuf);
            emitLbl(e, endLbl);
            return;
        }

        // Slice / Static Array / Struct(opSlice) foreach: `foreach ([idx,] elem; arr)`
        int aggNode = g_nodes[nodeId].a;
        // Compile-time tuple `foreach` over an AliasSeq alias (`alias TyTypePairs = AliasSeq!(...);`)
        int alSym = resolveSymInExpr(aggNode, scopeId);
        if (alSym > 0 && g_syms[alSym].kind == SymKind.SK_ALIAS && g_syms[alSym].nodeId > 0) {
            int alRhs = g_nodes[g_syms[alSym].nodeId].a;
            if (alRhs > 0 && g_nodes[alRhs].kind == NodeKind.NK_TMPL_INST && g_nodes[alRhs].kidsLen > 0) {
                int alBase = g_nodes[alRhs].a;
                bool isSeq = (alBase > 0 &&
                              (g_nodes[alBase].kind == NodeKind.NK_IDENT_EXPR || g_nodes[alBase].kind == NodeKind.NK_TY_IDENT) &&
                              (spEqStr(g_nodes[alBase].name, "AliasSeq") || spEqStr(g_nodes[alBase].name, "TypeTuple")));
                if (isSeq) {
                    int valNode = (kl >= 1) ? g_kids[ks + kl - 1] : 0;
                    int idxNode = (kl >= 2) ? g_kids[ks] : 0;
                    int tks = g_nodes[alRhs].kidsStart;
                    int tkl = g_nodes[alRhs].kidsLen;
                    int alSc = g_syms[alSym].scopeId;
                    for (int ti = 0; ti < tkl; ti++) {
                        int elemN = g_kids[tks + ti];
                        int elemSym = resolveSymInExpr(elemN, alSc);
                        int iterSc = newScope(scopeId, g_scopes[scopeId].ownerSym);
                        if (idxNode > 0 && g_nodes[idxNode].name != 0) {
                            int isym = newSym(SymKind.SK_ENUM_MEM, g_nodes[idxNode].name, iterSc, idxNode);
                            g_syms[isym].cval = cast(ulong)ti;
                            g_syms[isym].typeId = g_ty_u64;
                            g_syms[isym].state = 2;
                        }
                        if (valNode > 0 && g_nodes[valNode].name != 0) {
                            int vsym = newSym(SymKind.SK_ALIAS, g_nodes[valNode].name, iterSc, elemN);
                            g_syms[vsym].targetSym = elemSym;
                            if (elemSym > 0) {
                                g_syms[vsym].ownScope = g_syms[elemSym].ownScope;
                                g_syms[vsym].typeId = g_syms[elemSym].typeId;
                            } else {
                                g_syms[vsym].typeId = resolveTypeNode(elemN, alSc);
                            }
                            g_syms[vsym].state = 2;
                        }
                        int clonedBody = cloneNode(g_nodes[nodeId].b);
                        emitStmt(e, clonedBody, iterSc);
                    }
                    return;
                }
            }
        }
        int aggTy = resolveExprType(aggNode, scopeId);
        // Check for opApply / opApplyReverse on struct/class/ptr-to-struct!
        if (aggTy > 0 && (g_types[aggTy].kind == TypeKind.TY_STRUCT ||
                          g_types[aggTy].kind == TypeKind.TY_CLASS ||
                          (g_types[aggTy].kind == TypeKind.TY_PTR && g_types[aggTy].elem > 0 &&
                           g_types[g_types[aggTy].elem].kind == TypeKind.TY_STRUCT))) {
            int oaName = spIntern(isRev ? "opApplyReverse" : "opApply");
            int oaHead = unwrapAliasSym(lookupMemberSym(aggTy, oaName, scopeId));
            int nLoopVars = g_nodes[nodeId].kidsLen;
            int chosenOa = 0;
            int chosenDgTy = 0;
            int curOa = oaHead;
            int oaGuard = 0;
            while (curOa > 0 && oaGuard < 32) {
                oaGuard += 1;
                int osym = unwrapAliasSym(curOa);
                if (osym > 0 && g_syms[osym].kind == SymKind.SK_FUNC) {
                    if (g_syms[osym].state < 2) resolveSymbolDecl(osym);
                    int oft = g_syms[osym].typeId;
                    if (oft > 0 && g_types[oft].pLen == 1) {
                        int dgt = g_type_params[g_types[oft].pStart].typeId;
                        if (dgt > 0 && (g_types[dgt].kind == TypeKind.TY_DELEGATE || g_types[dgt].kind == TypeKind.TY_FUNC) &&
                            g_types[dgt].pLen == nLoopVars) {
                            chosenOa = osym;
                            chosenDgTy = dgt;
                            break;
                        }
                    }
                }
                curOa = g_syms[curOa].nextOverload;
            }
            if (chosenOa > 0) {
                int retSym = 0;
                int retSlot = 0;
                if (e.curRetType != g_ty_void && !e.curRetByRef) {
                    retSym = newSym(SymKind.SK_VAR, 0, scopeId, 0);
                    g_syms[retSym].typeId = e.curRetType;
                    g_syms[retSym].state = 2;
                    if (isAggValueType(e.curRetType)) {
                        long rsz = g_types[e.curRetType].size > 0 ? g_types[e.curRetType].size : 8;
                        int ral = g_types[e.curRetType].alignBytes > 0 ? g_types[e.curRetType].alignBytes : 8;
                        retSlot = emitAllocaBytes(e, rsz, ral);
                        emitZeroMem(e, retSlot, rsz, ral);
                    } else {
                        retSlot = emitAllocaScalar(e, e.curRetType);
                    }
                    g_syms[retSym].localSlot = retSlot;
                    registerCapturedLocal(e, retSym, retSlot);
                }
                int lamN = newNode(NodeKind.NK_LAMBDA, g_nodes[nodeId].line);
                g_nodes[lamN].kidsStart = g_nodes[nodeId].kidsStart;
                g_nodes[lamN].kidsLen = g_nodes[nodeId].kidsLen;
                int lamBody = g_nodes[nodeId].b;
                if (lamBody > 0 && g_nodes[lamBody].kind != NodeKind.NK_BLOCK) {
                    int wrapBlk = newNode(NodeKind.NK_BLOCK, g_nodes[nodeId].line);
                    KidBuf wkb; kbInit(wkb);
                    kbPush(wkb, lamBody);
                    kbCommit(wkb, wrapBlk);
                    lamBody = wrapBlk;
                }
                g_nodes[lamN].b = lamBody;
                int lamSym = hoistLambdaSym(lamN, scopeId, g_ty_i32, chosenDgTy);
                g_syms[lamSym].flags |= 0x10000000;
                g_syms[lamSym].targetSym = retSym;
                int infoIdx = -1;
                if (g_n_opapply_infos < 512) {
                    infoIdx = g_n_opapply_infos;
                    g_n_opapply_infos += 1;
                    g_opapply_infos[infoIdx].lamSym = lamSym;
                    g_opapply_infos[infoIdx].nGotos = 0;
                    astCollectOuterGotos(g_nodes[nodeId].b, g_nodes[nodeId].b, infoIdx, 0);
                }
                ensureFuncExternDecl(e, lamSym);
                ensureFuncExternDecl(e, chosenOa);

                // Receiver pointer for opApply
                int recvReg = 0;
                if (g_types[aggTy].kind == TypeKind.TY_STRUCT) {
                    int lt = 0;
                    recvReg = emitLValue(e, aggNode, scopeId, lt);
                } else {
                    PirVal av = emitExpr(e, aggNode, scopeId);
                    recvReg = emitCoerce(e, av, g_ty_voidptr);
                }
                // Build delegate { null, @lamSym } in stack slot
                int dgSlot = emitAllocaBytes(e, 16, 8);
                int nullR = emitConstNull(e);
                sbStr(e.bodyBuf, "    store.ptr "); sbReg(e.bodyBuf, nullR); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, dgSlot); sbStr(e.bodyBuf, ", align 8\n");
                int fpR = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, fpR);
                sbStr(e.bodyBuf, " = addr @"); sbStr(e.bodyBuf, spAt(g_syms[lamSym].mangled)); sbNl(e.bodyBuf);
                int fpSlot = emitPtrOffset(e, dgSlot, 8);
                sbStr(e.bodyBuf, "    store.ptr "); sbReg(e.bodyBuf, fpR); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, fpSlot); sbStr(e.bodyBuf, ", align 8\n");

                int resReg = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, resReg);
                sbStr(e.bodyBuf, " = call @"); sbStr(e.bodyBuf, spAt(g_syms[chosenOa].mangled));
                sbStr(e.bodyBuf, "("); sbReg(e.bodyBuf, recvReg); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, dgSlot); sbStr(e.bodyBuf, ")\n");

                int twoR = emitConstInt(e, g_ty_i32, 2);
                int isRet = freshReg(e);
                sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, isRet);
                sbStr(e.bodyBuf, " = cmp_eq.i32 "); sbReg(e.bodyBuf, resReg); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, twoR); sbNl(e.bodyBuf);
                int retLbl = freshLbl(e);
                int contLbl = freshLbl(e);
                sbStr(e.bodyBuf, "    br "); sbReg(e.bodyBuf, isRet); sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)retLbl);
                sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)contLbl); sbNl(e.bodyBuf);
                emitLbl(e, retLbl);
                if (retSlot > 0) {
                    PirVal loaded = emitLoadFromAddr(e, retSlot, e.curRetType);
                    if (e.curRetByPtr && e.curRetPtrReg > 0) {
                        emitStoreToAddr(e, e.curRetPtrReg, loaded, e.curRetType);
                        runDefersDownTo(e, 0);
                        if (!e.terminated) { restoreSavedCaps(e); sbStr(e.bodyBuf, "    ret\n"); e.terminated = true; }
                    } else {
                        int rv = emitCoerce(e, loaded, e.curRetType);
                        runDefersDownTo(e, 0);
                        if (!e.terminated) { restoreSavedCaps(e); sbStr(e.bodyBuf, "    ret "); sbReg(e.bodyBuf, rv); sbNl(e.bodyBuf); e.terminated = true; }
                    }
                } else {
                    runDefersDownTo(e, 0);
                    if (!e.terminated) { restoreSavedCaps(e); sbStr(e.bodyBuf, "    ret\n"); e.terminated = true; }
                }
                emitLbl(e, contLbl);
                if (infoIdx >= 0 && g_opapply_infos[infoIdx].nGotos > 0) {
                    for (int gi = 0; gi < g_opapply_infos[infoIdx].nGotos; gi++) {
                        int gcode = emitConstInt(e, g_ty_i32, cast(long)(3 + gi));
                        int isG = freshReg(e);
                        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, isG);
                        sbStr(e.bodyBuf, " = cmp_eq.i32 "); sbReg(e.bodyBuf, resReg); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, gcode); sbNl(e.bodyBuf);
                        int nxtL = freshLbl(e);
                        int tgtL = getOrCreateGotoLabel(e, g_opapply_infos[infoIdx].gotoNames[gi]);
                        sbStr(e.bodyBuf, "    br "); sbReg(e.bodyBuf, isG); sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)tgtL);
                        sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)nxtL); sbNl(e.bodyBuf);
                        emitLbl(e, nxtL);
                    }
                }
                return;
            }
        }
        // Unwrap struct with `opSlice()` (e.g. Array!T, OutBuffer) or `alias this` (e.g. SmallBuffer!T)
        if (aggTy > 0 && g_types[aggTy].kind == TypeKind.TY_STRUCT && g_types[aggTy].sym > 0) {
            int os = unwrapAliasSym(lookupMemberSym(aggTy, spIntern("opSlice"), scopeId));
            if (os > 0 && g_syms[os].kind == SymKind.SK_FUNC) {
                int dotN = newNode(NodeKind.NK_DOT, g_nodes[nodeId].line);
                g_nodes[dotN].a = aggNode;
                g_nodes[dotN].name = spIntern("opSlice");
                int callN = newNode(NodeKind.NK_CALL, g_nodes[nodeId].line);
                g_nodes[callN].a = dotN;
                aggNode = callN;
                aggTy = resolveExprType(aggNode, scopeId);
            } else if (g_syms[g_types[aggTy].sym].aliasThis != 0) {
                int dotN = newNode(NodeKind.NK_DOT, g_nodes[nodeId].line);
                g_nodes[dotN].a = aggNode;
                g_nodes[dotN].name = g_syms[g_types[aggTy].sym].aliasThis;
                aggNode = dotN;
                aggTy = resolveExprType(aggNode, scopeId);
            }
        }
        int basePtr = 0;
        int lenReg = 0;
        int elemTy = g_ty_u8;
        if (aggTy > 0 && g_types[aggTy].kind == TypeKind.TY_SARRAY) {
            int lt = 0;
            basePtr = emitLValue(e, aggNode, scopeId, lt);
            lenReg = emitConstInt(e, g_ty_u64, g_types[aggTy].arrLen);
            elemTy = g_types[aggTy].elem;
        } else if (aggTy > 0 && g_types[aggTy].kind == TypeKind.TY_SLICE) {
            PirVal sv = emitExpr(e, aggNode, scopeId);
            int saddr = ensureSliceAddr(e, sv);
            lenReg = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, lenReg);
            sbStr(e.bodyBuf, " = load.i64 "); sbReg(e.bodyBuf, saddr); sbStr(e.bodyBuf, ", align 8\n");
            int ps = emitPtrOffset(e, saddr, 8);
            basePtr = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, basePtr);
            sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, ps); sbStr(e.bodyBuf, ", align 8\n");
            elemTy = g_types[aggTy].elem;
        } else {
            return;
        }

        int idxSlot = emitAllocaScalar(e, g_ty_u64);
        PirVal initIdx; initIdx.reg = isRev ? lenReg : emitConstInt(e, g_ty_u64, 0); initIdx.typeId = g_ty_u64; initIdx.isAddr = false;
        emitStoreToAddr(e, idxSlot, initIdx, g_ty_u64);

        int valNode = (kl >= 1) ? g_kids[ks + kl - 1] : 0;
        int idxNode = (kl >= 2) ? g_kids[ks] : 0;
        bool valByRef = (valNode > 0 && (g_nodes[valNode].flags & AttrFlags.AF_REF) != 0);
        int valSlot = valByRef ? emitAllocaScalar(e, g_ty_voidptr)
                               : (isAggValueType(elemTy) ? emitAllocaBytes(e, g_types[elemTy].size, g_types[elemTy].alignBytes)
                                                         : emitAllocaScalar(e, elemTy));
        if (idxNode > 0 && g_nodes[idxNode].name != 0) {
            int isym = newSym(SymKind.SK_VAR, g_nodes[idxNode].name, feSc, idxNode);
            g_syms[isym].typeId = g_ty_u64;
            g_syms[isym].state = 2;
            g_syms[isym].localSlot = idxSlot;
            registerCapturedLocal(e, isym, idxSlot);
        }
        if (valNode > 0 && g_nodes[valNode].name != 0) {
            int vsym = newSym(SymKind.SK_VAR, g_nodes[valNode].name, feSc, valNode);
            g_syms[vsym].typeId = elemTy;
            g_syms[vsym].flags = g_nodes[valNode].flags;
            g_syms[vsym].state = 2;
            g_syms[vsym].localSlot = valSlot;
            registerCapturedLocal(e, vsym, valSlot);
        }

        int hdrLbl = freshLbl(e);
        int bodyLbl = freshLbl(e);
        int stepLbl = freshLbl(e);
        int endLbl = freshLbl(e);
        sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)hdrLbl); sbNl(e.bodyBuf);
        emitLbl(e, hdrLbl);
        PirVal curI = emitLoadFromAddr(e, idxSlot, g_ty_u64);
        int cmp = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, cmp);
        if (isRev) {
            sbStr(e.bodyBuf, " = cmp_gt_u.i64 "); sbReg(e.bodyBuf, curI.reg); sbStr(e.bodyBuf, ", 0\n");
        } else {
            sbStr(e.bodyBuf, " = cmp_lt_u.i64 "); sbReg(e.bodyBuf, curI.reg); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, lenReg); sbNl(e.bodyBuf);
        }
        sbStr(e.bodyBuf, "    br "); sbReg(e.bodyBuf, cmp);
        sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)bodyLbl);
        sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)endLbl); sbNl(e.bodyBuf);
        emitLbl(e, bodyLbl);
        int useI = curI.reg;
        if (isRev) {
            useI = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, useI);
            sbStr(e.bodyBuf, " = sub.i64 "); sbReg(e.bodyBuf, curI.reg); sbStr(e.bodyBuf, ", 1 [wrap]\n");
            PirVal dv; dv.reg = useI; dv.typeId = g_ty_u64; dv.isAddr = false;
            emitStoreToAddr(e, idxSlot, dv, g_ty_u64);
        }
        long esz = (elemTy > 0 && g_types[elemTy].size > 0) ? g_types[elemTy].size : 1;
        int elemPtr = emitPtrOffsetReg(e, basePtr, useI, esz);
        if (valByRef) {
            sbStr(e.bodyBuf, "    store.ptr "); sbReg(e.bodyBuf, elemPtr);
            sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, valSlot); sbStr(e.bodyBuf, ", align 8\n");
        } else {
            PirVal ev = emitLoadFromAddr(e, elemPtr, elemTy);
            emitStoreToAddr(e, valSlot, ev, elemTy);
        }
        e.loops[e.nLoops].breakLbl = endLbl;
        e.loops[e.nLoops].contLbl = stepLbl;
        e.loops[e.nLoops].labelName = myLblName;
        e.loops[e.nLoops].deferBase = e.nDefers;
        e.loops[e.nLoops].isSwitch = false;
        e.nLoops += 1;
        emitStmt(e, g_nodes[nodeId].b, feSc);
        e.nLoops -= 1;
        if (!e.terminated) { sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)stepLbl); sbNl(e.bodyBuf); }
        emitLbl(e, stepLbl);
        if (!isRev) {
            PirVal ci2 = emitLoadFromAddr(e, idxSlot, g_ty_u64);
            int inc = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, inc);
            sbStr(e.bodyBuf, " = add.i64 "); sbReg(e.bodyBuf, ci2.reg); sbStr(e.bodyBuf, ", 1 [wrap]\n");
            PirVal iv; iv.reg = inc; iv.typeId = g_ty_u64; iv.isAddr = false;
            emitStoreToAddr(e, idxSlot, iv, g_ty_u64);
        }
        sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)hdrLbl); sbNl(e.bodyBuf);
        emitLbl(e, endLbl);
        return;
    }

    if (k == NodeKind.NK_SWITCH) {
        int myLblName = e.pendingLabelName; e.pendingLabelName = 0;
        PirVal scrut = emitExpr(e, g_nodes[nodeId].a, scopeId);
        int endLbl = freshLbl(e);
        int bodyNode = g_nodes[nodeId].b;
        int swOuterSc = scopeId;
        while (bodyNode > 0 && g_nodes[bodyNode].kind == NodeKind.NK_WITH) {
            int withSc = newScope(swOuterSc, g_scopes[swOuterSc].ownerSym);
            int wsym = unwrapAliasSym(resolveSymInExpr(g_nodes[bodyNode].a, swOuterSc));
            if (wsym > 0 && g_syms[wsym].ownScope > 0) {
                scopeAddImport(withSc, g_syms[wsym].ownScope);
            } else {
                int tt = resolveTypeNode(g_nodes[bodyNode].a, swOuterSc);
                if (tt > 0 && tt != g_ty_err && g_types[tt].sym > 0 && g_syms[g_types[tt].sym].ownScope > 0) {
                    scopeAddImport(withSc, g_syms[g_types[tt].sym].ownScope);
                }
            }
            swOuterSc = withSc;
            bodyNode = g_nodes[bodyNode].b;
        }
        if (bodyNode <= 0 || g_nodes[bodyNode].kind != NodeKind.NK_BLOCK) return;
        int ks = g_nodes[bodyNode].kidsStart;
        int kl = g_nodes[bodyNode].kidsLen;

        // Flatten conditional blocks (`version (Posix) { case '/': ... }`, `static if`) inside switch
        int[2048] flatStmts;
        int nFlat = 0;
        for (int i = 0; i < kl; i++) {
            flattenSwitchStmts(g_kids[ks + i], swOuterSc, &flatStmts[0], nFlat, 2048);
        }

        // First scan cases/default inside switch block and assign labels
        int[1024] caseStmts;
        int[1024] caseLbls;
        int nCases = 0;
        int defLbl = endLbl;
        int defIdx = -1;
        for (int i = 0; i < nFlat && nCases < 1024; i++) {
            int s = flatStmts[i];
            int sk = g_nodes[s].kind;
            if (sk == NodeKind.NK_CASE || sk == NodeKind.NK_CASE_RANGE) {
                caseStmts[nCases] = i;
                caseLbls[nCases] = freshLbl(e);
                nCases += 1;
            } else if (sk == NodeKind.NK_DEFAULT) {
                defIdx = i;
                defLbl = freshLbl(e);
            }
        }

        // Dispatch chain (handles int/enum switches, string switches, AND `goto case expr;`)
        bool isStrSw = (scrut.typeId > 0 && g_types[scrut.typeId].kind == TypeKind.TY_SLICE);
        int scrutSlot = isStrSw ? emitAllocaBytes(e, 16, 8) : emitAllocaScalar(e, g_ty_i64);
        if (isStrSw) {
            int saddr = ensureSliceAddr(e, scrut);
            emitCopyMem(e, scrutSlot, saddr, 16, 8);
        } else {
            int s64 = emitCoerce(e, scrut, g_ty_i64);
            sbStr(e.bodyBuf, "    store.i64 "); sbReg(e.bodyBuf, s64);
            sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, scrutSlot); sbStr(e.bodyBuf, ", align 8\n");
        }
        int dispatchLbl = freshLbl(e);
        sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)dispatchLbl); sbNl(e.bodyBuf);
        emitLbl(e, dispatchLbl);
        int scrut64 = 0;
        if (!isStrSw) {
            scrut64 = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, scrut64);
            sbStr(e.bodyBuf, " = load.i64 "); sbReg(e.bodyBuf, scrutSlot); sbStr(e.bodyBuf, ", align 8\n");
        }
        for (int ci = 0; ci < nCases; ci++) {
            int cs = flatStmts[caseStmts[ci]];
            int targetLbl = caseLbls[ci];
            if (g_nodes[cs].kind == NodeKind.NK_CASE_RANGE) {
                PirVal lo = emitExpr(e, g_nodes[cs].a, swOuterSc);
                PirVal hi = emitExpr(e, g_nodes[cs].b, swOuterSc);
                int lo64 = emitCoerce(e, lo, g_ty_i64);
                int hi64 = emitCoerce(e, hi, g_ty_i64);
                int c1 = freshReg(e); sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, c1); sbStr(e.bodyBuf, " = cmp_ge_s.i64 "); sbReg(e.bodyBuf, scrut64); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, lo64); sbNl(e.bodyBuf);
                int c2 = freshReg(e); sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, c2); sbStr(e.bodyBuf, " = cmp_le_s.i64 "); sbReg(e.bodyBuf, scrut64); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, hi64); sbNl(e.bodyBuf);
                int ok = freshReg(e); sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, ok); sbStr(e.bodyBuf, " = and.i8 "); sbReg(e.bodyBuf, c1); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, c2); sbNl(e.bodyBuf);
                int nxt = freshLbl(e);
                sbStr(e.bodyBuf, "    br "); sbReg(e.bodyBuf, ok); sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)targetLbl); sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)nxt); sbNl(e.bodyBuf);
                emitLbl(e, nxt);
            } else {
                for (int vi = 0; vi < g_nodes[cs].kidsLen; vi++) {
                    int vn = g_kids[g_nodes[cs].kidsStart + vi];
                    int eq = 0;
                    if (isStrSw) {
                        PirVal vv = emitExpr(e, vn, swOuterSc);
                        int raddr = ensureSliceAddr(e, vv);
                        ensureRtExtern(e, "_d_arrayeq",
                            "extern func @_d_arrayeq(%esz: i64, %a: ptr, %al: i64, %b: ptr, %bl: i64) -> i32 cc \"c\"");
                        int er = emitConstInt(e, g_ty_u64, 1);
                        int al = freshReg(e); sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, al); sbStr(e.bodyBuf, " = load.i64 "); sbReg(e.bodyBuf, scrutSlot); sbStr(e.bodyBuf, ", align 8\n");
                        int aps = emitPtrOffset(e, scrutSlot, 8);
                        int ap = freshReg(e); sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, ap); sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, aps); sbStr(e.bodyBuf, ", align 8\n");
                        int bl = freshReg(e); sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, bl); sbStr(e.bodyBuf, " = load.i64 "); sbReg(e.bodyBuf, raddr); sbStr(e.bodyBuf, ", align 8\n");
                        int bps = emitPtrOffset(e, raddr, 8);
                        int bp = freshReg(e); sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, bp); sbStr(e.bodyBuf, " = load.ptr "); sbReg(e.bodyBuf, bps); sbStr(e.bodyBuf, ", align 8\n");
                        int eq32 = freshReg(e);
                        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, eq32);
                        sbStr(e.bodyBuf, " = call @_d_arrayeq("); sbReg(e.bodyBuf, er); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, ap); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, al); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, bp); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, bl); sbStr(e.bodyBuf, ")\n");
                        eq = freshReg(e);
                        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, eq); sbStr(e.bodyBuf, " = cmp_ne.i32 "); sbReg(e.bodyBuf, eq32); sbStr(e.bodyBuf, ", 0\n");
                    } else {
                        PirVal vv = emitExpr(e, vn, swOuterSc);
                        int v64 = emitCoerce(e, vv, g_ty_i64);
                        eq = freshReg(e);
                        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, eq);
                        sbStr(e.bodyBuf, " = cmp_eq.i64 "); sbReg(e.bodyBuf, scrut64); sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, v64); sbNl(e.bodyBuf);
                    }
                    int nxt = freshLbl(e);
                    sbStr(e.bodyBuf, "    br "); sbReg(e.bodyBuf, eq); sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)targetLbl); sbStr(e.bodyBuf, ", .L"); sbInt(e.bodyBuf, cast(long)nxt); sbNl(e.bodyBuf);
                    emitLbl(e, nxt);
                }
            }
        }
        sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)defLbl); sbNl(e.bodyBuf);
        e.terminated = true;

        // Emit switch body statements sequentially (preserving D fallthrough + case labels + goto case/default!)
        int swIdx = e.nLoops;
        e.loops[swIdx].breakLbl = endLbl;
        e.loops[swIdx].contLbl = 0;
        e.loops[swIdx].labelName = myLblName;
        e.loops[swIdx].deferBase = e.nDefers;
        e.loops[swIdx].isSwitch = true;
        e.loops[swIdx].defLbl = defLbl;
        e.loops[swIdx].nextCaseLbl = defLbl;
        e.loops[swIdx].dispatchLbl = dispatchLbl;
        e.loops[swIdx].scrutSlot = scrutSlot;
        e.loops[swIdx].isStrSw = isStrSw;
        e.nLoops += 1;

        int swSc = newScope(swOuterSc, g_scopes[swOuterSc].ownerSym);
        int curSc = swSc;
        int curCase = 0;
        for (int i = 0; i < nFlat; i++) {
            int s = flatStmts[i];
            if (curCase < nCases && caseStmts[curCase] == i) {
                if (!e.terminated) { sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)caseLbls[curCase]); sbNl(e.bodyBuf); }
                emitLbl(e, caseLbls[curCase]);
                curCase += 1;
                e.loops[swIdx].nextCaseLbl = (curCase < nCases) ? caseLbls[curCase] : defLbl;
                curSc = newScope(swSc, g_scopes[scopeId].ownerSym);
                if (g_nodes[s].a > 0) emitStmt(e, g_nodes[s].a, curSc);
            } else if (i == defIdx) {
                if (!e.terminated) { sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)defLbl); sbNl(e.bodyBuf); }
                emitLbl(e, defLbl);
                e.loops[swIdx].nextCaseLbl = (curCase < nCases) ? caseLbls[curCase] : endLbl;
                curSc = newScope(swSc, g_scopes[scopeId].ownerSym);
                if (g_nodes[s].a > 0) emitStmt(e, g_nodes[s].a, curSc);
            } else {
                emitStmt(e, s, curSc);
            }
        }
        e.nLoops -= 1;
        if (!e.terminated) { sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)endLbl); sbNl(e.bodyBuf); }
        emitLbl(e, endLbl);
        return;
    }

    if (k == NodeKind.NK_BREAK) {
        if (e.nLoops > 0) {
            int targetName = g_nodes[nodeId].name;
            int idx = e.nLoops - 1;
            if (targetName != 0) {
                for (int i = e.nLoops - 1; i >= 0; i--) {
                    if (e.loops[i].labelName == targetName) { idx = i; break; }
                }
            }
            runDefersDownTo(e, e.loops[idx].deferBase);
            if (!e.terminated) {
                sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)e.loops[idx].breakLbl); sbNl(e.bodyBuf);
                e.terminated = true;
            }
        } else if (e.curIsOpApply) {
            runDefersDownTo(e, 0);
            if (!e.terminated) {
                restoreSavedCaps(e);
                int oneR = emitConstInt(e, g_ty_i32, 1);
                sbStr(e.bodyBuf, "    ret "); sbReg(e.bodyBuf, oneR); sbNl(e.bodyBuf);
                e.terminated = true;
            }
        }
        return;
    }

    if (k == NodeKind.NK_CONTINUE) {
        int targetName = g_nodes[nodeId].name;
        bool jumped = false;
        for (int i = e.nLoops - 1; i >= 0; i--) {
            if (!e.loops[i].isSwitch && e.loops[i].contLbl > 0 &&
                (targetName == 0 || e.loops[i].labelName == targetName)) {
                runDefersDownTo(e, e.loops[i].deferBase);
                if (!e.terminated) {
                    sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)e.loops[i].contLbl); sbNl(e.bodyBuf);
                    e.terminated = true;
                }
                jumped = true;
                break;
            }
        }
        if (!jumped && e.curIsOpApply) {
            runDefersDownTo(e, 0);
            if (!e.terminated) {
                restoreSavedCaps(e);
                int zeroR = emitConstInt(e, g_ty_i32, 0);
                sbStr(e.bodyBuf, "    ret "); sbReg(e.bodyBuf, zeroR); sbNl(e.bodyBuf);
                e.terminated = true;
            }
        }
        return;
    }

    if (k == NodeKind.NK_GOTO) {
        int gop = g_nodes[nodeId].op;
        if (gop == 0 && g_nodes[nodeId].name != 0) {
            if (e.curIsOpApply && e.curOpApplyInfoIdx >= 0) {
                int ii = e.curOpApplyInfoIdx;
                for (int gi = 0; gi < g_opapply_infos[ii].nGotos; gi++) {
                    if (g_opapply_infos[ii].gotoNames[gi] == g_nodes[nodeId].name) {
                        runDefersDownTo(e, 0);
                        if (!e.terminated) {
                            restoreSavedCaps(e);
                            int gcR = emitConstInt(e, g_ty_i32, cast(long)(3 + gi));
                            sbStr(e.bodyBuf, "    ret "); sbReg(e.bodyBuf, gcR); sbNl(e.bodyBuf);
                            e.terminated = true;
                        }
                        return;
                    }
                }
            }
            int lbl = getOrCreateGotoLabel(e, g_nodes[nodeId].name);
            sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)lbl); sbNl(e.bodyBuf);
            e.terminated = true;
        } else if (gop == 1 || gop == 2) {
            // Find innermost enclosing switch
            int swIdx = -1;
            for (int i = e.nLoops - 1; i >= 0; i--) {
                if (e.loops[i].isSwitch) { swIdx = i; break; }
            }
            if (swIdx >= 0) {
                if (gop == 1) {
                    // `goto default;`
                    sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)e.loops[swIdx].defLbl); sbNl(e.bodyBuf);
                    e.terminated = true;
                } else if (g_nodes[nodeId].a == 0) {
                    // `goto case;` -> fall through to next case
                    sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)e.loops[swIdx].nextCaseLbl); sbNl(e.bodyBuf);
                    e.terminated = true;
                } else {
                    // `goto case expr;` -> store expr into scrutSlot and jump to switch dispatch!
                    PirVal gv = emitExpr(e, g_nodes[nodeId].a, scopeId);
                    if (e.loops[swIdx].isStrSw) {
                        int gaddr = ensureSliceAddr(e, gv);
                        emitCopyMem(e, e.loops[swIdx].scrutSlot, gaddr, 16, 8);
                    } else {
                        int g64 = emitCoerce(e, gv, g_ty_i64);
                        sbStr(e.bodyBuf, "    store.i64 "); sbReg(e.bodyBuf, g64);
                        sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, e.loops[swIdx].scrutSlot); sbStr(e.bodyBuf, ", align 8\n");
                    }
                    sbStr(e.bodyBuf, "    jmp .L"); sbInt(e.bodyBuf, cast(long)e.loops[swIdx].dispatchLbl); sbNl(e.bodyBuf);
                    e.terminated = true;
                }
            }
        }
        return;
    }

    if (k == NodeKind.NK_WITH) {
        int withSc = newScope(scopeId, g_scopes[scopeId].ownerSym);
        int wt = 0;
        bool isTypeWith = false;
        int wsym = unwrapAliasSym(resolveSymInExpr(g_nodes[nodeId].a, scopeId));
        if (wsym > 0 && (g_syms[wsym].kind == SymKind.SK_STRUCT || g_syms[wsym].kind == SymKind.SK_UNION ||
                         g_syms[wsym].kind == SymKind.SK_CLASS || g_syms[wsym].kind == SymKind.SK_INTERFACE ||
                         g_syms[wsym].kind == SymKind.SK_ENUM || g_syms[wsym].kind == SymKind.SK_MODULE)) {
            isTypeWith = true;
            wt = g_syms[wsym].typeId;
            if (g_syms[wsym].ownScope > 0) scopeAddImport(withSc, g_syms[wsym].ownScope);
        } else {
            wt = resolveExprType(g_nodes[nodeId].a, scopeId);
            if (wt <= 0 || wt == g_ty_err) {
                int tt = resolveTypeNode(g_nodes[nodeId].a, scopeId);
                if (tt > 0 && tt != g_ty_err && g_types[tt].sym > 0) {
                    wt = tt;
                    isTypeWith = true;
                }
            }
        }
        int wr = 0;
        if (!isTypeWith) {
            if (wt > 0 && (g_types[wt].kind == TypeKind.TY_PTR || g_types[wt].kind == TypeKind.TY_CLASS)) {
                PirVal wv = emitExpr(e, g_nodes[nodeId].a, scopeId);
                wr = emitCoerce(e, wv, g_ty_voidptr);
                if (g_types[wt].kind == TypeKind.TY_PTR) wt = g_types[wt].elem;
            } else {
                int lwt = 0;
                wr = emitLValue(e, g_nodes[nodeId].a, scopeId, lwt);
                if (lwt > 0 && lwt != g_ty_i64) wt = lwt;
            }
        }
        if (wt > 0 && g_types[wt].sym > 0 && g_syms[g_types[wt].sym].ownScope > 0) {
            scopeAddImport(withSc, g_syms[g_types[wt].sym].ownScope);
        }
        if (!isTypeWith && e.nWiths < 32) {
            e.withExprRegs[e.nWiths] = wr;
            e.withExprTypes[e.nWiths] = wt;
            e.nWiths += 1;
            emitStmt(e, g_nodes[nodeId].b, withSc);
            e.nWiths -= 1;
        } else {
            emitStmt(e, g_nodes[nodeId].b, withSc);
        }
        return;
    }

    if (k == NodeKind.NK_THROW) {
        PirVal ev = emitExpr(e, g_nodes[nodeId].a, scopeId);
        ensureRtExtern(e, "_d_throw", "extern func @_d_throw(%obj: ptr) -> void cc \"c\"");
        sbStr(e.bodyBuf, "    call @_d_throw("); sbReg(e.bodyBuf, ev.reg); sbStr(e.bodyBuf, ")\n");
        sbStr(e.bodyBuf, "    unreachable\n");
        e.terminated = true;
        return;
    }

    if (k == NodeKind.NK_TRY) {
        // Basic try/finally execution in Stage-0
        emitStmt(e, g_nodes[nodeId].a, scopeId);
        if (g_nodes[nodeId].b > 0) emitStmt(e, g_nodes[nodeId].b, scopeId);
        return;
    }

    if (k == NodeKind.NK_MIXIN_DECL && g_nodes[nodeId].op == 1) {
        int mxExpr = g_nodes[nodeId].a;
        int inner = (mxExpr > 0 && g_nodes[mxExpr].kind == NodeKind.NK_MIXIN_EXPR) ? g_nodes[mxExpr].a : mxExpr;
        CtEnv env; env.nVars = 0; env.returned = false; env.depth = 0;
        CtVal mv = evalCtfeExpr(inner, scopeId, env);
        if (mv.kind == CtValKind.CV_STR && mv.strLen > 0) {
            int blk = parseMixinStmtsFromStr(spAt(mv.strOff), cast(long)mv.strLen);
            if (blk > 0) emitStmt(e, blk, scopeId);
        }
        return;
    }
    if (k == NodeKind.NK_MIXIN_DECL && g_nodes[nodeId].op == 2) {
        int modSym = findEnclosingModSym(scopeId);
        expandTemplateMixin(nodeId, scopeId, 0, modSym);
        int targetSc = scopeId;
        if (g_nodes[nodeId].name != 0) {
            int ms = scopeLookupLocal(scopeId, g_nodes[nodeId].name);
            if (ms > 0 && g_syms[ms].ownScope > 0) targetSc = g_syms[ms].ownScope;
        }
        int cur = g_scopes[targetSc].firstSym;
        while (cur > 0) {
            if (g_syms[cur].state < 2) resolveSymbolDecl(cur);
            cur = g_syms[cur].nextInScope;
        }
        return;
    }
}

// =========================================================================
// Function, Class, Global, and Module Emission
// =========================================================================

void emitFunction(ref EmitCtx e, int fnSym) {
    if (fnSym <= 0) return;
    int fnNode = g_syms[fnSym].nodeId;
    if (fnNode <= 0 || g_nodes[fnNode].b == 0) return;
    if (g_syms[fnSym].state == 3) return;
    if (g_syms[fnSym].state < 2) resolveSymbolDecl(fnSym);
    if (hasEmittedFuncName(g_syms[fnSym].mangled)) { g_syms[fnSym].state = 3; return; }
    markEmittedFuncName(g_syms[fnSym].mangled);
    markEmittedExtern(g_syms[fnSym].mangled);
    g_syms[fnSym].state = 3;

    int ft = g_syms[fnSym].typeId;
    int retTy = (ft > 0) ? g_types[ft].elem : g_ty_void;
    bool isExternC = (g_syms[fnSym].flags & AttrFlags.AF_EXTERN_C) != 0;
    bool isVariadic = (g_syms[fnSym].flags & AttrFlags.AF_VARIADIC) != 0;
    bool isMain = spEqStr(g_syms[fnSym].mangled, "main") || spEqStr(g_syms[fnSym].mangled, "_Dmain");
    bool isMethod = funcHasThisParam(fnSym);
    bool retByRef = funcReturnsByRef(fnSym);
    bool retByPtr = (!isExternC && !retByRef && isAggValueType(retTy));

    sbReset(e.entryBuf);
    sbReset(e.bodyBuf);
    e.curFuncSym = fnSym;
    e.curRetType = retTy;
    e.curRetByPtr = retByPtr;
    e.curRetByRef = retByRef;
    e.curFnHasNested = astHasNestedFuncOrLambda(g_nodes[fnNode].b, 0);
    e.curIsOpApply = (g_syms[fnSym].flags & 0x10000000) != 0;
    e.curOpApplyRetSym = e.curIsOpApply ? g_syms[fnSym].targetSym : 0;
    e.curOpApplyRetTy = (e.curOpApplyRetSym > 0) ? g_syms[e.curOpApplyRetSym].typeId : g_ty_void;
    e.curOpApplyInfoIdx = e.curIsOpApply ? findOpApplyInfo(fnSym) : -1;
    e.nSavedCaps = 0;
    e.curThisReg = 0;
    e.curRetPtrReg = 0;
    e.regCnt = 0;
    e.lblCnt = 0;
    e.terminated = false;
    e.nLoops = 0;
    e.nDefers = 0;
    e.nLabels = 0;
    e.nWiths = 0;

    int fnScope = newScope(g_syms[fnSym].scopeId, fnSym);
    g_scopes[fnScope].isFuncScope = true;
    e.curScope = fnScope;

    // Function header
    sbStr(e.funcsBuf, isMain || isExternC ? "export func @" : "func @");
    sbStr(e.funcsBuf, spAt(g_syms[fnSym].mangled));
    sbChar(e.funcsBuf, '(');

    int argIdx = 0;
    if (retByPtr) {
        sbStr(e.funcsBuf, "%__ret: ptr");
        argIdx += 1;
    }
    if (isMethod) {
        if (argIdx > 0) sbStr(e.funcsBuf, ", ");
        sbStr(e.funcsBuf, "%this: ptr");
        argIdx += 1;
    }
    int plen = (ft > 0) ? g_types[ft].pLen : 0;
    for (int i = 0; i < plen; i++) {
        if (argIdx > 0) sbStr(e.funcsBuf, ", ");
        int pty = g_type_params[g_types[ft].pStart + i].typeId;
        int pfl = g_type_params[g_types[ft].pStart + i].flags;
        sbStr(e.funcsBuf, "%arg_"); sbInt(e.funcsBuf, cast(long)i); sbStr(e.funcsBuf, ": ");
        if ((pfl & (AttrFlags.AF_REF | AttrFlags.AF_OUT)) != 0 || (!isExternC && isAggValueType(pty))) {
            sbStr(e.funcsBuf, "ptr");
        } else if (isExternC && pty > 0 && g_types[pty].kind == TypeKind.TY_SLICE) {
            sbStr(e.funcsBuf, "byval(@__d_slice)");
        } else {
            sbStr(e.funcsBuf, pirScalarTy(pty));
        }
        argIdx += 1;
    }
    if (isVariadic) {
        if (argIdx > 0) sbStr(e.funcsBuf, ", ");
        sbStr(e.funcsBuf, "...");
    }
    sbStr(e.funcsBuf, ") -> ");
    sbStr(e.funcsBuf, retByRef ? "ptr" : (retByPtr ? "void" : pirScalarTy(retTy)));
    sbStr(e.funcsBuf, (isExternC || isMain || isVariadic) ? " cc \"c\" {\n.entry:\n" : " cc \"internal\" {\n.entry:\n");

    if (spEqStr(g_syms[fnSym].mangled, "main")) {
        sbStr(e.bodyBuf, "    call @__d_module_init()\n");
    }

    if (retByPtr) {
        int rr = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, rr); sbStr(e.bodyBuf, " = ptr_add.i64 %__ret, 0\n");
        e.curRetPtrReg = rr;
    }
    if (isMethod) {
        int tr = freshReg(e);
        sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, tr); sbStr(e.bodyBuf, " = ptr_add.i64 %this, 0\n");
        e.curThisReg = tr;
        int tsym = newSym(SymKind.SK_PARAM, spIntern("this"), fnScope, 0);
        int ot = g_syms[g_syms[fnSym].ownerSym].typeId;
        g_syms[tsym].typeId = (g_syms[g_syms[fnSym].ownerSym].kind == SymKind.SK_CLASS) ? ot : makePtrType(ot);
        int tslot = emitAllocaScalar(e, g_ty_voidptr);
        sbStr(e.bodyBuf, "    store.ptr %this, "); sbReg(e.bodyBuf, tslot); sbStr(e.bodyBuf, ", align 8\n");
        g_syms[tsym].localSlot = tslot;
        registerCapturedLocal(e, tsym, tslot);
    }

    // Spill parameters into local slots
    for (int i = 0; i < plen; i++) {
        int prm = g_kids[g_nodes[fnNode].kidsStart + i];
        int pty = g_type_params[g_types[ft].pStart + i].typeId;
        int pfl = g_type_params[g_types[ft].pStart + i].flags;
        int psym = newSym(SymKind.SK_PARAM, g_nodes[prm].name, fnScope, prm);
        g_syms[psym].typeId = pty;
        g_syms[psym].flags = pfl;
        if ((pfl & (AttrFlags.AF_REF | AttrFlags.AF_OUT)) != 0) {
            int slot = emitAllocaScalar(e, g_ty_voidptr);
            sbStr(e.bodyBuf, "    store.ptr %arg_"); sbInt(e.bodyBuf, cast(long)i);
            sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, slot); sbStr(e.bodyBuf, ", align 8\n");
            g_syms[psym].localSlot = slot;
            registerCapturedLocal(e, psym, slot);
        } else if (isAggValueType(pty)) {
            int slot = emitAllocaBytes(e, g_types[pty].size, g_types[pty].alignBytes);
            int pcopy = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, pcopy);
            sbStr(e.bodyBuf, " = ptr_add.i64 %arg_"); sbInt(e.bodyBuf, cast(long)i); sbStr(e.bodyBuf, ", 0\n");
            emitCopyMem(e, slot, pcopy, g_types[pty].size, g_types[pty].alignBytes);
            g_syms[psym].localSlot = slot;
            registerCapturedLocal(e, psym, slot);
        } else {
            int slot = emitAllocaScalar(e, pty);
            int al = (g_types[pty].alignBytes > 0) ? g_types[pty].alignBytes : 8;
            sbStr(e.bodyBuf, "    store."); sbStr(e.bodyBuf, pirScalarTy(pty));
            sbStr(e.bodyBuf, " %arg_"); sbInt(e.bodyBuf, cast(long)i);
            sbStr(e.bodyBuf, ", "); sbReg(e.bodyBuf, slot);
            sbStr(e.bodyBuf, ", align "); sbInt(e.bodyBuf, cast(long)al); sbNl(e.bodyBuf);
            g_syms[psym].localSlot = slot;
            registerCapturedLocal(e, psym, slot);
        }
    }

    // Emit function body
    emitStmt(e, g_nodes[fnNode].b, fnScope);

    // Ensure function terminates
    if (!e.terminated) {
        restoreSavedCaps(e);
        if (retByRef) {
            int nr = emitConstNull(e);
            sbStr(e.bodyBuf, "    ret "); sbReg(e.bodyBuf, nr); sbNl(e.bodyBuf);
        } else if (retByPtr || retTy == g_ty_void) {
            sbStr(e.bodyBuf, "    ret\n");
        } else {
            int zr = isPointerLikeType(retTy) ? emitConstNull(e)
                   : (isFloatType(retTy) ? emitConstFloat(e, retTy, 0.0)
                                         : emitConstInt(e, retTy, 0));
            sbStr(e.bodyBuf, "    ret "); sbReg(e.bodyBuf, zr); sbNl(e.bodyBuf);
        }
    }

    sbStrN(e.funcsBuf, e.entryBuf.data, e.entryBuf.len);
    sbStrN(e.funcsBuf, e.bodyBuf.data, e.bodyBuf.len);
    sbStr(e.funcsBuf, "}\n\n");
}

void emitClassMetadata(ref EmitCtx e, int cs) {
    if (cs <= 0 || (g_syms[cs].kind != SymKind.SK_CLASS && g_syms[cs].kind != SymKind.SK_INTERFACE)) return;
    layoutClassAndVtable(cs);
    long sz = g_syms[cs].offset;
    if (sz < 16) sz = 16;

    // Class name string
    const(char)* cname = spAt(g_syms[cs].name);
    long clen = cast(long)strlen(cname);
    sbStr(e.dataBuf, "@__d_cname_"); sbInt(e.dataBuf, cast(long)cs);
    sbStr(e.dataBuf, " = data align 1 { ");
    if (clen > 0) { sbPirEscapedBytes(e.dataBuf, cname, clen); sbStr(e.dataBuf, ", "); }
    sbStr(e.dataBuf, "i8 0 }\n");

    // Vtable: slot 0 = @__d_ci_<cs>, slot 1.. = virtual methods
    sbStr(e.dataBuf, "@__d_vtbl_"); sbInt(e.dataBuf, cast(long)cs);
    sbStr(e.dataBuf, " = data align 8 { ptr @__d_ci_"); sbInt(e.dataBuf, cast(long)cs);
    int vStart = g_syms[cs].vtblStart;
    int vLen = g_syms[cs].vtblLen;
    for (int i = 1; i < vLen; i++) {
        int mfn = g_vtbl_entries[vStart + i];
        sbStr(e.dataBuf, ", ptr ");
        if (mfn > 0 && g_syms[mfn].nodeId > 0 && g_nodes[g_syms[mfn].nodeId].b > 0) {
            sbChar(e.dataBuf, '@'); sbStr(e.dataBuf, spAt(g_syms[mfn].mangled));
        } else {
            sbStr(e.dataBuf, "null");
        }
    }
    sbStr(e.dataBuf, " }\n");

    // Instance initializer blob: vptr at offset 0, zeroes for remainder
    sbStr(e.dataBuf, "@__d_init_"); sbInt(e.dataBuf, cast(long)cs);
    sbStr(e.dataBuf, " = data align 8 { ptr @__d_vtbl_"); sbInt(e.dataBuf, cast(long)cs);
    if (sz > 8) {
        sbStr(e.dataBuf, ", zeroinit "); sbInt(e.dataBuf, sz - 8);
    }
    sbStr(e.dataBuf, " }\n");

    // ClassInfo matching PirClassInfo in dmd_pir_rt.c
    sbStr(e.dataBuf, "@__d_ci_"); sbInt(e.dataBuf, cast(long)cs);
    sbStr(e.dataBuf, " = data align 8 { ptr null, ptr null, i64 ");
    sbInt(e.dataBuf, sz);
    sbStr(e.dataBuf, ", ptr @__d_init_"); sbInt(e.dataBuf, cast(long)cs);
    sbStr(e.dataBuf, ", i64 "); sbInt(e.dataBuf, clen);
    sbStr(e.dataBuf, ", ptr @__d_cname_"); sbInt(e.dataBuf, cast(long)cs);
    sbStr(e.dataBuf, ", i64 "); sbInt(e.dataBuf, cast(long)vLen);
    sbStr(e.dataBuf, ", ptr @__d_vtbl_"); sbInt(e.dataBuf, cast(long)cs);
    sbStr(e.dataBuf, ", i64 0, ptr null, ptr ");
    if (g_syms[cs].baseSym > 0) {
        sbStr(e.dataBuf, "@__d_ci_"); sbInt(e.dataBuf, cast(long)g_syms[cs].baseSym);
    } else {
        sbStr(e.dataBuf, "null");
    }
    sbStr(e.dataBuf, " }\n");
}

void emitGlobalVar(ref EmitCtx e, int vs) {
    if (vs <= 0 || g_syms[vs].kind != SymKind.SK_VAR || g_syms[vs].mangled == 0) return;
    if (g_syms[vs].state == 3) return;
    if (hasEmittedFuncName(g_syms[vs].mangled)) { g_syms[vs].state = 3; return; }
    markEmittedFuncName(g_syms[vs].mangled);
    g_syms[vs].state = 3;
    int ty = g_syms[vs].typeId;
    if (ty <= 0) ty = g_ty_i64;
    long sz = (g_types[ty].size > 0) ? g_types[ty].size : 8;
    int al = (g_types[ty].alignBytes > 0) ? g_types[ty].alignBytes : 8;

    sbStr(e.dataBuf, "@"); sbStr(e.dataBuf, spAt(g_syms[vs].mangled));
    sbStr(e.dataBuf, " = global ");
    if (isAggValueType(ty)) {
        sbChar(e.dataBuf, '['); sbInt(e.dataBuf, sz); sbStr(e.dataBuf, " x i8] = zeroinit, align ");
    } else {
        sbStr(e.dataBuf, pirScalarTy(ty));
        if (isPointerLikeType(ty)) sbStr(e.dataBuf, " = null, align ");
        else if (isFloatType(ty)) sbStr(e.dataBuf, " = 0.0, align ");
        else {
            long iv = 0;
            int gnode = g_syms[vs].nodeId;
            if (gnode > 0 && g_nodes[gnode].b > 0 && g_nodes[g_nodes[gnode].b].kind != NodeKind.NK_VOID_INIT) {
                CtEnv cenv; cenv.nVars = 0; cenv.returned = false; cenv.depth = 0;
                CtVal cv = evalCtfeExpr(g_nodes[gnode].b, g_syms[vs].scopeId, cenv);
                if (cv.kind == CtValKind.CV_INT || cv.kind == CtValKind.CV_BOOL) {
                    iv = cv.ival;
                    int bits = pirIntBits(ty);
                    if (bits == 8) iv = iv & 0xFFL;
                    else if (bits == 16) iv = iv & 0xFFFFL;
                    else if (bits == 32) iv = cast(long)(cast(int)iv);
                }
            }
            sbStr(e.dataBuf, " = "); sbInt(e.dataBuf, iv); sbStr(e.dataBuf, ", align ");
        }
    }
    sbInt(e.dataBuf, cast(long)al);
    sbNl(e.dataBuf);
}

void emitWholeProgram(const(char)* outPath) {
    EmitCtx e;
    emitInit(e);

    sbStr(e.typesBuf, "type @__d_slice = { i64, ptr }\n");
    sbStr(e.typesBuf, "type @__d_delegate = { ptr, ptr }\n");

    // 0. Pre-register all defined function & global mangled names so we never emit a conflicting extern decl
    for (int i = 0; i < g_n_emit_funcs; i++) {
        int fs = g_emit_funcs[i];
        if (fs > 0 && g_syms[fs].nodeId > 0 && g_nodes[g_syms[fs].nodeId].b > 0) {
            markEmittedExtern(g_syms[fs].mangled);
        }
    }
    for (int i = 0; i < g_n_emit_globals; i++) {
        int gs = g_emit_globals[i];
        if (gs > 0 && g_syms[gs].mangled != 0) markEmittedExtern(g_syms[gs].mangled);
    }

    // 1-3. Emit classes, globals, and functions in a fixpoint loop (local classes/funcs & templates grow queues!)
    int dmainSym = 0;
    int cmainSym = 0;
    int ci = 0;
    int gi = 0;
    int fi = 0;
    while (ci < g_n_emit_classes || gi < g_n_emit_globals || fi < g_n_emit_funcs) {
        while (ci < g_n_emit_classes) {
            emitClassMetadata(e, g_emit_classes[ci]);
            ci += 1;
        }
        while (gi < g_n_emit_globals) {
            emitGlobalVar(e, g_emit_globals[gi]);
            gi += 1;
        }
        while (fi < g_n_emit_funcs) {
            int fs = g_emit_funcs[fi];
            fi += 1;
            if (g_verbose) {
                fprintf(g_stderr, "emit fn %d/%d: %s\n", fi, g_n_emit_funcs, spAt(g_syms[fs].mangled));
                fflush(g_stderr);
            }
            if (spEqStr(g_syms[fs].mangled, "_Dmain")) dmainSym = fs;
            if (spEqStr(g_syms[fs].mangled, "main"))   cmainSym = fs;
            emitFunction(e, fs);
        }
    }

    // 3.5. Emit per-global init helpers + @__d_module_init() (keeps stack frames small!)
    StrBuf modInitCalls;
    sbInit(modInitCalls);
    int nInitFns = 0;
    int origGlobals = g_n_emit_globals;
    for (int i = 0; i < origGlobals; i++) {
        int gs = g_emit_globals[i];
        if (gs <= 0 || g_syms[gs].kind != SymKind.SK_VAR || g_syms[gs].mangled == 0) continue;
        int gnode = g_syms[gs].nodeId;
        int gty = g_syms[gs].typeId;
        if (gty <= 0) gty = g_ty_i64;
        bool hasInit = (gnode > 0 && g_nodes[gnode].b > 0 && g_nodes[g_nodes[gnode].b].kind != NodeKind.NK_VOID_INIT);
        bool isStructDef = (!hasInit && g_types[gty].kind == TypeKind.TY_STRUCT && g_types[gty].sym > 0);
        if (hasInit || isStructDef) {
            sbReset(e.entryBuf);
            sbReset(e.bodyBuf);
            e.curFuncSym = 0;
            e.curRetType = g_ty_void;
            e.curRetByPtr = false;
            e.curRetByRef = false;
            e.curFnHasNested = false;
            e.nSavedCaps = 0;
            e.curThisReg = 0;
            e.curRetPtrReg = 0;
            e.regCnt = 0;
            e.lblCnt = 0;
            e.terminated = false;
            e.nLoops = 0;
            e.nDefers = 0;
            e.nLabels = 0;
            e.nWiths = 0;
            int gaddr = freshReg(e);
            sbStr(e.bodyBuf, "    "); sbReg(e.bodyBuf, gaddr);
            sbStr(e.bodyBuf, " = addr @"); sbStr(e.bodyBuf, spAt(g_syms[gs].mangled)); sbNl(e.bodyBuf);
            if (hasInit) {
                emitInitToAddr(e, gaddr, g_nodes[gnode].b, gty, g_syms[gs].scopeId);
            } else {
                emitInitStructDefaults(e, gaddr, g_types[gty].sym, g_syms[gs].scopeId, 0);
            }
            if (e.bodyBuf.len > 0) {
                nInitFns += 1;
                sbStr(e.funcsBuf, "func @__d_ginit_"); sbInt(e.funcsBuf, cast(long)nInitFns);
                sbStr(e.funcsBuf, "() -> void cc \"internal\" {\n.entry:\n");
                sbStrN(e.funcsBuf, e.entryBuf.data, e.entryBuf.len);
                sbStrN(e.funcsBuf, e.bodyBuf.data, e.bodyBuf.len);
                sbStr(e.funcsBuf, "    ret\n}\n\n");
                sbStr(modInitCalls, "    call @__d_ginit_"); sbInt(modInitCalls, cast(long)nInitFns); sbStr(modInitCalls, "()\n");
            }
        }
    }
    sbStr(e.funcsBuf, "func @__d_module_init() -> void cc \"internal\" {\n.entry:\n");
    sbStrN(e.funcsBuf, modInitCalls.data, modInitCalls.len);
    // Call module-level `static this()` / `shared static this()` constructors (e.g. dmd.tokens!)
    for (int i = 0; i < g_n_emit_funcs; i++) {
        int fs = g_emit_funcs[i];
        if (fs > 0 && spEqStr(g_syms[fs].name, "__ctor") &&
            (g_syms[fs].flags & AttrFlags.AF_STATIC) != 0 &&
            (g_syms[fs].ownerSym <= 0 || g_syms[g_syms[fs].ownerSym].kind == SymKind.SK_MODULE) &&
            g_syms[fs].nodeId > 0 && g_nodes[g_syms[fs].nodeId].b > 0) {
            sbStr(e.funcsBuf, "    call @"); sbStr(e.funcsBuf, spAt(g_syms[fs].mangled)); sbStr(e.funcsBuf, "()\n");
        }
    }
    sbStr(e.funcsBuf, "    ret\n}\n\n");
    free(modInitCalls.data);

    // Emit any functions/classes instantiated during @__d_module_init (e.g. IIFE lambdas!)
    while (ci < g_n_emit_classes || gi < g_n_emit_globals || fi < g_n_emit_funcs) {
        while (ci < g_n_emit_classes) { emitClassMetadata(e, g_emit_classes[ci]); ci += 1; }
        while (gi < g_n_emit_globals) { emitGlobalVar(e, g_emit_globals[gi]); gi += 1; }
        while (fi < g_n_emit_funcs) { emitFunction(e, g_emit_funcs[fi]); fi += 1; }
    }

    // 4. Emit C main wrapper if user defined D `main` (and no `extern(C) main`)
    if (dmainSym > 0 && cmainSym == 0) {
        int ft = g_syms[dmainSym].typeId;
        int retTy = (ft > 0) ? g_types[ft].elem : g_ty_void;
        int plen = (ft > 0) ? g_types[ft].pLen : 0;
        sbStr(e.funcsBuf, "export func @main(%argc: i32, %argv: ptr) -> i32 cc \"c\" {\n.entry:\n");
        sbStr(e.funcsBuf, "    call @__d_module_init()\n");
        if (plen == 1) {
            ensureRtExtern(e, "_d_run_main_args",
                "extern func @_d_run_main_args(%argc: i32, %argv: ptr, %fn: ptr) -> i32 cc \"c\"");
            sbStr(e.funcsBuf, "    %fn = addr @_Dmain\n");
            sbStr(e.funcsBuf, "    %rc = call @_d_run_main_args(%argc, %argv, %fn)\n");
            sbStr(e.funcsBuf, "    ret %rc\n}\n\n");
        } else {
            if (retTy == g_ty_void) {
                sbStr(e.funcsBuf, "    call @_Dmain()\n    ret 0\n}\n\n");
            } else {
                sbStr(e.funcsBuf, "    %rc = call @_Dmain()\n    ret %rc\n}\n\n");
            }
        }
    }

    // Write final PIR file
    void* fp = (outPath != null) ? fopen(outPath, "wb") : g_stdout;
    if (fp == null) fatalFileLine(outPath, 0, "cannot open output PIR file");

    fprintf(fp, "// Generated by d_s0 (D Stage-0 bootstrap compiler) -> PIR v1.0.0 HIR\n");
    if (g_target_triple != 0) {
        fprintf(fp, "target \"%s\"\n\n", spAt(g_target_triple));
    }
    if (e.typesBuf.len > 0)   fprintf(fp, "%s\n", e.typesBuf.data);
    if (e.sigsBuf.len > 0)    fprintf(fp, "%s\n", e.sigsBuf.data);
    if (e.externsBuf.len > 0) fprintf(fp, "%s\n", e.externsBuf.data);
    if (e.dataBuf.len > 0)    fprintf(fp, "%s\n", e.dataBuf.data);
    if (e.funcsBuf.len > 0)   fprintf(fp, "%s", e.funcsBuf.data);
    if (e.initBuf.len > 0)    fprintf(fp, "%s\n", e.initBuf.data);

    if (outPath != null) fclose(fp);
    else fflush(fp);
}
